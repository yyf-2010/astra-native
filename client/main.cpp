#include "discovery.hpp"
#include "endpoint_policy.hpp"
#include <vector>
#include "live_client.hpp"
#include "scene.hpp"
#include "skyblock.hpp"
#include "lobby_watch.hpp"
#include "prison_route.hpp"
#include "status_panel.hpp"
#include "player_roster.hpp"
#include "merchant_panel.hpp"
#include "menu_labels.hpp"
#include "hotbar.hpp"
#include "preview_cache.hpp"
#include "item_preview.hpp"
#include "preview_skins.hpp"
#include "spatial_frame.hpp"
#include "patch_frame.hpp"

#include <atomic>
#include <chrono>
#include <charconv>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <string>
#include <thread>
#include <sys/socket.h>
#include <memory>
#include <algorithm>
#include <unistd.h>

namespace {
using mc::live::Actions;
using mc::live::Dialog;
using mc::live::Runtime;
using mc::live::Statistics;
using astra::FrameOptions;

constexpr bool patch_frames=ASTRA_FRAME_WIDTH==240 && ASTRA_FRAME_HEIGHT==180;

std::atomic_bool interrupted{false};

void signal_handler(int) {
    interrupted.store(true, std::memory_order_relaxed);
}

using astra::json_string;

class HeadlessRuntime final : public Runtime {
  public:
    explicit HeadlessRuntime(const char* nick) : panel_(nick) {}
    bool profiles = false;
    void player_info(const mc::live::PlayerInfo& info) override {
        if (profiles) roster_.update(info);
    }
    void player_removed(const uint8_t* uuid) override { roster_.remove(uuid); }
    void player_list_reset() override { roster_.clear(); }
    void display_packet(int id, mc::live::In r) override {
        if (profiles) panel_.receive(id,r,frame_time_us()/1000);
    }
    void web_view(unsigned id) {
        if (id!=hud_id_.load()) {
            motion_.store(false);
            attachments_.store({});
        }
        hud_id_.store(id);
    }
    void web_frame(bool moving,mc::Entities::AttachmentCounts counts) {
        motion_.store(moving);
        attachments_.store(counts);
    }
    bool web_hud() const override { return hud_id_.load()!=0; }
    astra::MenuLabels labels;
    astra::Hotbar hotbar;
    bool accept_preview(const mc::Inventory* inv,int hover,bool animated) override {
        if (animated) hotbar.invalidate();
        return labels.accepts(inv,hover,animated,menu_serial_.load());
    }
    bool capture_hotbar(const mc::Inventory& inv,const mc::live::View& v,bool survival) override {
        return hotbar.capture(inv,v,survival);
    }
    bool menu_labels(const mc::Inventory& inv,int hover) override {
        return labels.capture(inv,hover);
    }
    void display_tick(const mc::Inventory& inventory, const mc::live::View& view, bool map, bool menu) override {
        const unsigned id=hud_id_.load();
        const auto now=frame_time_us()/1000;
        if (!id || (id==previous_id_ && now<next_sample_)) return;
        next_sample_=now+200;
        if (auto roster=roster_.sample(id,now); !roster.empty()) emit(std::move(roster));
        if (auto trades=merchant_.sample(id,inventory,menu && !map); !trades.empty())
            emit(std::move(trades));
        auto data=panel_.sample(now,inventory,view,map);
        // Use exactly the same rectangles as slot_at(), including the
        // crafting, equipment and mount layouts. No item or window text.
        if (menu && !map && inventory.slot_count()>0 && inventory.slot_count()<=90) {
            data.pop_back();
            data+=",\"cells\":[";
            for (int i=0;i<inventory.slot_count();++i) {
                const auto c=mc::PreviewSlots::bounds(inventory,i);
                if (c.x<0 || c.y<0 || c.w<=0 || c.h<=0 ||
                    c.x+c.w>ASTRA_FRAME_WIDTH || c.y+c.h>ASTRA_FRAME_HEIGHT) continue;
                if (data.back()!='[') data+=',';
                data+="["+std::to_string(c.x)+","+std::to_string(c.y)+","+
                      std::to_string(c.w)+","+std::to_string(c.h)+"]";
            }
            data+="]}";
        }
        const bool moving=motion_.load();
        if (id==previous_id_ && moving==previous_motion_ && data==previous_panel_) return;
        previous_motion_=moving;
        previous_panel_=std::move(data);
        previous_id_=id;
        emit("{\"type\":\"hud\",\"view\":"+std::to_string(id)+
             (moving ? ",\"moving\":true" : "")+",\"data\":"+previous_panel_+"}");
    }
    void skin_profile(uint64_t key, unsigned fallback, std::string_view encoded) override {
        if (!profiles) return;
        emit("{\"type\":\"profile\",\"key\":"+std::to_string(key)+
             ",\"fallback\":"+std::to_string(fallback)+",\"texture\":"+json_string(encoded)+"}");
    }

    void print(const char* what, const char* message) override {
        const std::string_view key(what);
        if (key=="MENU") {
            previous_panel_.clear();
            ++menu_serial_;
        }
        if (key=="STAGE" || key=="LOGIN" || key=="RESPAWN") {
            std::lock_guard<std::mutex> lock(input_mutex_);
            panel_.clear(key=="RESPAWN");
            // A dimension respawn keeps the connection's player info. A new
            // login or configuration starts a different roster.
            if (key!="RESPAWN") roster_.clear();
            previous_panel_.clear();
            ++epoch_;
            lobby_.reset();
            clear_chooser();
            talk_ = {};
            clear_input();
            route_.world_changed();
        }
        emit("{\"type\":\"notice\",\"name\":" + json_string(what) +
             ",\"message\":" + json_string(message) + "}");
    }

    void pending_look(int& dx, int& dy) const override {
        std::lock_guard<std::mutex> lock(input_mutex_);
        if (frame_time_us() >= input_until_ || pending_.menu || pending_.map) return;
        dx = pending_.controls.dx;
        dy = pending_.controls.dy;
    }

    void input(Actions& actions) override {
        std::lock_guard<std::mutex> lock(input_mutex_);
        if (frame_time_us() < input_until_) {
            actions = pending_;
            if (actions.click>=2 &&
                (quick_view_!=hud_id_.load() || quick_menu_!=menu_serial_.load() ||
                 actions.menu || actions.map || actions.trade_index>=0)) {
                // Never retarget a queued quick move onto a replacement window.
                actions.mouse_x=actions.mouse_y=actions.click=-1;
            }
            actions.controls.keys |= edges_;
            edges_ = 0;
            pending_ = {};
            pending_.controls.keys = held_;
        } else {
            clear_input();
        }
        if (!command_.empty()) {
            std::memcpy(actions.command, command_.data(), command_.size());
            actions.command[command_.size()] = 0;
            std::fill(command_.begin(), command_.end(), 0);
            command_.clear();
        }
    }

    void assist(Actions& a, const mc::Inventory& inventory, const mc::World& world,
                const mc::live::View& view, bool can_look) override {
        std::lock_guard<std::mutex> lock(input_mutex_);
        const auto teleports=scene_stats ? scene_stats->teleports : 0;
        const bool free=can_look && !trace_.token() && !a.menu && !a.map;
        lobby_.observe(inventory,view,free);
        if (trace_.token()) {
            trace_.before(a,inventory,view,epoch_,teleports,frame_time_us()/1000,can_look);
            return;
        }
        if (dismiss_chooser_) {
            dismiss_chooser(a,inventory);
            return;
        }
        if (auto_chooser_) {
            if (chooser_id_<0 && inventory.menu_open()) chooser_id_=inventory.menu_id();
            // The final click can leave the chooser in place while waiting
            // for a transfer. A close or a replacement ends ownership.
            if (final_click_ && (!inventory.menu_open() || inventory.menu_id()!=chooser_id_))
                clear_chooser();
        }
        // Recheck the live selector on the simulation thread, including the
        // tick of use. A transfer or hotbar replacement invalidates the proof.
        if (pending_return_!=Return::none || aiming_return_) {
            if (!lobby_.eligible(inventory,view,free) ||
                (pending_return_==Return::prison && !prison_.start())) {
                cancel_routes();
                print("ROUTE","blocked");
                return;
            }
            if (pending_return_!=Return::none) {
                route_.restart(true);
                pending_return_=Return::none;
                aiming_return_=true;
            }
        }
        const char* state=prison_.active()
            ? prison_.tick(a,inventory,world,view,can_look,epoch_,teleports)
            : route_.tick(a,inventory,world,view,can_look);
        if (prison_.selecting() && a.controls.only_air && !prison_.accepts(a.controls.only_air)) {
            a.controls={};
            cancel_routes();
            state="blocked";
        }
        if (a.controls.only_air==1029 || a.controls.only_air==1034) {
            // Stage the position only. A blocked ray or a selector that
            // never opened an expected page cannot teach a new lobby.
            proposed_lobby_=lobby_;
            proposed_lobby_.remember(inventory,view);
        }
        if (a.click>=0 && auto_chooser_) {
            const int slot=inventory.slot_at(a.mouse_x,a.mouse_y,false);
            // The validated next page may have opened several ticks after
            // the preceding click. Bind the proof to this actual page.
            chooser_id_=inventory.menu_id();
            if (!astra::prison_menu(inventory,slot,a.click,clicked_menu_)) {
                a.click=-1;
                a.mouse_x=a.mouse_y=-1;
                cancel_routes();
                state="blocked";
            }
        }
        if (state) {
            if (std::string_view(state)=="blocked" || std::string_view(state)=="book_obstructed") {
                if (auto_chooser_) dismiss_chooser(a,inventory);
                cancel_routes();
            }
            if (std::string_view(state)=="arrived" || std::string_view(state)=="prison_spawn_water") {
                clear_chooser();
                // A periodic sample can still describe the neighbouring dry
                // cell. Publish the exact pose that passed all six checks.
                char xyz[128];
                std::snprintf(xyz, sizeof(xyz), "%.2f %.2f %.2f %.1f %.1f",
                              view.x,view.y,view.z,view.yaw,view.pitch);
                print("POSITION",xyz);
            }
            print("ROUTE",state);
        }
    }

    void air_result(int id, bool sent) override {
        std::lock_guard<std::mutex> lock(input_mutex_);
        if (const char* state=route_.used(id,sent)) {
            if (sent && std::string_view(state)=="compass") {
                aiming_return_=false;
                auto_chooser_=true;
            }
            if (prison_.selecting() && std::string_view(state)=="compass") {
                route_.cancel();
                prison_.opened();
                state="prison_menu";
            }
            print("ROUTE",state);
        }
    }

    void action_result(const Actions& a) override {
        std::lock_guard<std::mutex> lock(input_mutex_);
        trace_.after(a,[this](const char* message){ print("PATH",message); });
        const char* state=prison_.active() ? prison_.result(a) : route_.result(a);
        if (auto_chooser_ && a.click>=0) {
            const std::string_view result=state ? state : "";
            if (a.click_sent && result!="blocked") {
                lobby_=proposed_lobby_;
                lobby_.reset();
            }
            if (result=="blocked") dismiss_chooser_=true;
            else if (result=="transfer" || result=="prison_transfer") final_click_=true;
            else {
                // A legitimate intermediate selection can replace the
                // server window or redraw another page in the same window.
                chooser_id_=-1;
                clicked_menu_={};
            }
        }
        if (state) print("ROUTE",state);
    }

    void prison_plan(int fd) { prison_.load(fd); }
    void lobby_slot(int fd) { lobby_fd_=fd; }

    bool chat_input(mc::live::ChatRequest& item) override {
        std::lock_guard<std::mutex> lock(input_mutex_);
        if (!talk_.id) return false;
        item = std::move(talk_);
        talk_ = {};
        return true;
    }

    bool dialog_input(Dialog::Input& input) override {
        std::lock_guard<std::mutex> lock(input_mutex_);
        if (!dialog_ready_) return false;
        input = dialog_;
        dialog_ = {};
        dialog_ready_ = false;
        return true;
    }

    bool stop() override {
        return stopped_.load(std::memory_order_relaxed) ||
               interrupted.load(std::memory_order_relaxed);
    }

    uint64_t frame_time_us() const override {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
    }

    const mc::live::SceneStats* scene_stats = nullptr;  // Simulation thread only.
    void stats(const Statistics& stats, size_t received, size_t expected) override {
        std::lock_guard<std::mutex> lock(input_mutex_);
        std::string attachments;
        if (web_hud()) {
            const auto n=attachments_.load();
            attachments=",\"attachment_models\":{\"stands\":"+std::to_string(n.stands)+
                        ",\"wearers\":"+std::to_string(n.wearers)+",\"displays\":"+std::to_string(n.displays)+
                        ",\"mounted\":"+std::to_string(n.mounted)+"}";
        }
        emit("{\"type\":\"stats\",\"phase\":" + std::to_string(int(stats.phase)) +
             ",\"lobby_zone\":" + std::to_string(lobby_.state()) +
             ",\"lobby_epoch\":" + std::to_string(epoch_) +
             ",\"columns\":" + std::to_string(scene_stats->columns) +
             ",\"world_bytes\":" + std::to_string(scene_stats->world_bytes) +
             ",\"cache_drops\":" + std::to_string(scene_stats->cache_drops) +
             ",\"inventory_errors\":" + std::to_string(scene_stats->inventory_errors) +
             route_.progress() +
             ",\"entities\":" + std::to_string(scene_stats->entities) + attachments +
             ",\"water\":" + (scene_stats->view.water ? "true" : "false") +
             ",\"dead\":" + (scene_stats->view.health<=0 ? "true" : "false") +
             ",\"heartbeats\":" + std::to_string(stats.heartbeats) +
             ",\"pings\":" + std::to_string(stats.pings) +
             ",\"packets\":" + std::to_string(stats.packets) +
             ",\"tx_packets\":" + std::to_string(stats.tx_packets) +
             ",\"received\":" + std::to_string(stats.received) +
             ",\"sent\":" + std::to_string(stats.sent) +
             ",\"pack_received\":" + std::to_string(received) +
             ",\"pack_expected\":" + std::to_string(expected) + "}");
    }

    void command(std::string_view line) {
        if (line == "STOP") {
            stopped_.store(true, std::memory_order_relaxed);
            return;
        }
        std::lock_guard<std::mutex> lock(input_mutex_);
        if (line.starts_with("TRACE ") || line.starts_with("TRACE_STOP ")) {
            const char* end=line.data()+line.size();
            const bool start=line.starts_with("TRACE ");
            const char* p=line.data()+(start ? 6 : 11);
            uint64_t epoch=0;
            if (start) {
                auto arg=std::from_chars(p,end,epoch);
                if (arg.ec!=std::errc{} || arg.ptr==end || *arg.ptr!=' ') return;
                p=arg.ptr+1;
            }
            uint32_t token=0;
            auto arg=std::from_chars(p,end,token);
            if (arg.ec!=std::errc{} || arg.ptr!=end || !token) return;
            if (start && epoch==epoch_) {
                cancel_routes();
                trace_.start(token);
            } else if (start) {
                print("PATH",(std::to_string(token)+" stale").c_str());
            } else if (trace_.token()==token) trace_.stop();
            return;
        }
        if (line.starts_with("ROUTE ")) {
            const char* end=line.data()+line.size();
            uint64_t epoch=0;
            auto arg=std::from_chars(line.data()+6,end,epoch);
            if (arg.ec!=std::errc{} || arg.ptr==end || *arg.ptr!=' ' || epoch>epoch_) return;
            const std::string_view mode(arg.ptr+1,end);
            // The controller writes one ordered pipe per child. A cancel
            // issued while the next world's notice is in flight must still
            // stop the same route. Only cancellations can cross epochs.
            if (mode=="cancel") { cancel_routes(); return; }
            if (epoch!=epoch_) return;
            if (!trace_.token() && (mode=="return_skyblock" || mode=="return_prison")) {
                cancel_routes();
                if (mode=="return_skyblock") pending_return_=Return::island;
                else if (lobby_fd_>=0 && prison_.load(lobby_fd_)) pending_return_=Return::prison;
                else print("ROUTE","blocked");
            }
            else if (!trace_.token() && !prison_.active()) {
                if (mode=="prison") {
                    if (prison_.start()) route_.start(true);
                    else { cancel_routes(); print("ROUTE","blocked"); }
                } else if (mode=="lobby" || mode=="entry") {
                    prison_.cancel();
                    route_.start(mode=="lobby");
                } else if (mode=="confirmed" && !prison_.selecting()) route_.confirm();
            }
            return;
        }
        if (line.starts_with("TALK ")) {
            const char *end = line.data()+line.size();
            uint64_t id = 0, epoch = 0;
            auto first = std::from_chars(line.data()+5, end, id);
            if (first.ec != std::errc{} || !id || first.ptr == end || *first.ptr != ' ') return;
            auto next = std::from_chars(first.ptr+1, end, epoch);
            if (next.ec != std::errc{} || next.ptr == end || *next.ptr != ' ' ||
                epoch != epoch_ || talk_.id || end-next.ptr > 1025) {
                print("TALK_ERROR", std::to_string(id).c_str());
                return;
            }
            talk_ = {id, std::string(next.ptr+1,end)};
            cancel_routes();
            return;
        }
        if (line == "RELEASE") {
            clear_input();
            return;
        }
        if (line.starts_with("TRADE ")) {
            unsigned view, revision;
            int window, index;
            char tail;
            if (std::sscanf(line.data()+6,"%u %d %u %d%c",&view,&window,&revision,&index,&tail)!=4 ||
                !view || view!=hud_id_.load() || !revision || window<=0 ||
                index<0 || index>=mc::Inventory::max_offers) return;
            if (frame_time_us() >= input_until_) clear_input();
            if (pending_.click>=0 || pending_.menu || pending_.trade_index>=0) return;
            cancel_routes();
            pending_.trade_window=window;
            pending_.trade_index=index;
            pending_.trade_revision=revision;
            input_until_=frame_time_us()+350000;
            return;
        }
        if (line.starts_with("QUICK ")) {
            unsigned view,serial,revision,receipt;
            int x,y,click,window;
            char tail;
            if (std::sscanf(line.data()+6,"%u %u %d %d %d %d %u %u%c",
                            &view,&serial,&x,&y,&click,&window,&revision,&receipt,&tail)!=8 ||
                !view || !receipt || view!=hud_id_.load() || serial!=menu_serial_.load() ||
                x<0 || x>=240 || y<0 || y>=180 || (click!=2 && click!=3) ||
                window<0 || (!window && revision)) return;
            if (frame_time_us()>=input_until_) clear_input();
            if (pending_.click>=0 || pending_.menu || pending_.map || pending_.trade_index>=0 ||
                pending_.receipt) return;
            cancel_routes();
            quick_view_=view;
            quick_menu_=serial;
            pending_.mouse_x=x;
            pending_.mouse_y=y;
            pending_.click=click;
            pending_.trade_window=window;
            pending_.trade_revision=revision;
            pending_.receipt=receipt;
            input_until_=frame_time_us()+350000;
            return;
        }
        if (line.starts_with("INPUT ")) {
            int keys, dx, dy, slot, action, x, y, click;
            unsigned receipt=0;
            if (std::sscanf(line.data()+6, "%d %d %d %d %d %d %d %d %u",
                            &keys, &dx, &dy, &slot, &action, &x, &y, &click, &receipt) < 8) return;
            if ((keys & ~0x9fff) || action<0 || action>3 || click< -1 || click>1) return;
            if (frame_time_us() >= input_until_) clear_input();
            if (receipt) pending_.receipt=receipt;
            // A pure camera change doesn't take the player off the automatic route.
            if (action!=2 || keys || dx || dy || slot!=-1 || x!=-1 || y!=-1 || click!=-1)
                cancel_routes();
            // As on P4, preserve a tap shorter than a simulation tick without
            // prolonging a key that was released before the next tick.
            edges_ |= uint16_t(keys & ~held_);
            held_ = uint16_t(keys);
            pending_.controls.keys = held_;
            pending_.controls.dx = std::clamp(pending_.controls.dx + std::clamp(dx,-2400,2400), -4800, 4800);
            pending_.controls.dy = std::clamp(pending_.controls.dy + std::clamp(dy,-1200,1200), -2400, 2400);
            if (slot >= 0) pending_.controls.slot = slot;
            pending_.menu |= action == 1;
            pending_.camera |= action == 2;
            pending_.map |= action == 3;
            if (x >= 0 && pending_.click < 0) {
                pending_.mouse_x = x;
                pending_.mouse_y = y;
                pending_.click = click;
            }
            input_until_ = frame_time_us() + 350000;
            return;
        }
        if (line.substr(0, 7) == "DIALOG ") {
            const auto value = line.substr(7);
            if (value.empty() || value.size() >= Dialog::max_input || dialog_ready_ ||
                value.find_first_not_of("0123456789+-.eE ") != std::string_view::npos) {
                emit_error("dialog-command");
                return;
            }
            std::memcpy(dialog_.line, value.data(), value.size());
            dialog_.line[value.size()] = 0;
            dialog_ready_ = true;
            return;
        }
        if (line.substr(0, 8) == "COMMAND ") {
            const auto value = line.substr(8);
            if (value.size() < 2 || value.size() > 256 || value.front() != '/' ||
                value.find_first_of("\r\n") != std::string_view::npos || !command_.empty()) {
                emit_error("game-command");
                return;
            }
            command_.assign(value);
            return;
        }
        emit_error("unknown-command");
    }

    void emit(std::string value) {
        std::lock_guard<std::mutex> lock(output_mutex_);
        std::cout << value << '\n' << std::flush;
    }

  private:
    void emit_error(const char* reason) {
        emit("{\"type\":\"control_error\",\"reason\":" + json_string(reason) + "}");
    }

    void clear_input() {
        pending_ = {};
        held_ = edges_ = 0;
        input_until_ = 0;
    }
    enum class Return { none, island, prison };
    Return pending_return_=Return::none;
    int lobby_fd_=-1;
    bool aiming_return_=false, auto_chooser_=false, dismiss_chooser_=false;
    bool final_click_=false;
    int chooser_id_=-1;
    astra::PrisonMenu clicked_menu_;
    astra::LobbyWatch lobby_, proposed_lobby_;
    void clear_chooser() {
        pending_return_=Return::none;
        aiming_return_=auto_chooser_=dismiss_chooser_=final_click_=false;
        chooser_id_=-1;
        clicked_menu_={};
    }
    void dismiss_chooser(Actions& a, const mc::Inventory& inv) {
        // Only close a chest opened by this route, with no intervening
        // manual action, world switch or carried stack. Never guess a slot.
        astra::PrisonMenu still;
        const bool unchanged=!clicked_menu_.size ||
            (astra::prison_menu(inv,clicked_menu_.slot,clicked_menu_.button,still) &&
             still.tag==clicked_menu_.tag && still.item==clicked_menu_.item &&
             still.size==clicked_menu_.size && still.occupied==clicked_menu_.occupied);
        if (auto_chooser_ && unchanged && chooser_id_==inv.menu_id() && inv.menu_open() &&
            inv.menu_type()>=0 && inv.menu_type()<=5 && inv.cursor().empty() &&
            a.click<0 && !a.map) a.menu=true;
        clear_chooser();
    }
    void cancel_routes() { clear_chooser(); route_.cancel(); prison_.cancel(); }
    mutable std::mutex input_mutex_;
    std::mutex output_mutex_;
    astra::Skyblock route_;
    astra::PrisonTrace trace_;
    astra::PrisonRoute prison_;
    astra::hud::Panel panel_;
    astra::PlayerRoster roster_;
    astra::MerchantPanel merchant_;
    std::atomic_uint hud_id_{0}, menu_serial_{0};
    unsigned quick_menu_=0,quick_view_=0;
    std::atomic_bool motion_{false};
    std::atomic<mc::Entities::AttachmentCounts> attachments_{};
    bool previous_motion_=false;
    unsigned previous_id_=0;
    uint64_t next_sample_=0;
    std::string previous_panel_;
    Actions pending_;
    uint16_t held_ = 0, edges_ = 0;
    uint64_t input_until_ = 0;
    Dialog::Input dialog_{};
    bool dialog_ready_ = false;
    std::string command_;
    mc::live::ChatRequest talk_;
    uint64_t epoch_ = 0;
    std::atomic_bool stopped_{false};
};

// The input thread services one requested frame at a time. Never wait for
// the browser or its socket on the protocol thread.
void control_loop(HeadlessRuntime& runtime, std::atomic_bool& finished,
                  mc::live::Scene& scene, int video, int bank_fd, unsigned cache_mib) {
    mc::preview_cache_mib=cache_mib;
    constexpr size_t count_pixels = mc::Renderer::width * mc::Renderer::height;
    mc::Buffer frame;
    astra::PreviewSkins skins;
    astra::SpatialFrame spatial;
    astra::PatchFrame patch;
    std::string bank;
    uint64_t expires = 0;
    auto release = [&] {
        runtime.labels.invalidate();
        runtime.hotbar={};
        runtime.web_view(0);
        runtime.command("RELEASE");
        scene.release_preview();
        skins.release();
        spatial.release();
        patch.release();
        frame.reset();
    };
    if (video >= 0) {
        timeval limit{0, 150000};
        setsockopt(video, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
        setsockopt(video, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    }
    unsigned display_id=0;
    bool report_bank=false;
    auto select_bank = [&](const uint8_t (&key)[32]) {
        constexpr char digits[]="0123456789abcdef";
        std::string next;
        bool base=true;
        for (uint8_t value:key) {
            base &= value==0;
            next+=digits[value>>4];
            next+=digits[value&15];
        }
        if (base) next="base";
        report_bank=true;
        if (next!=bank) {
            runtime.labels.invalidate();
            runtime.hotbar.invalidate();
            bank=std::move(next);
            if (frame.data) {
                // Render and compression have finished on this thread.
                // Keep live player skins, poses and network state.
                // Surface classification depends on the active resource pack.
                scene.release_preview();
                skins.switch_bank(bank);
            }
        }
    };
    std::string pending;
    char bytes[512];
    while (!finished.load(std::memory_order_relaxed)) {
        if (frame.data && runtime.frame_time_us() >= expires) release();
        pollfd descriptors[] = {{STDIN_FILENO, POLLIN, 0}, {video, POLLIN, 0}, {bank_fd, POLLIN, 0}};
        const int ready = ::poll(descriptors, 3, 200);
        if (ready < 0) {
            if (errno == EINTR) continue;
            runtime.command("STOP");
            return;
        }
        if (!ready) continue;
        // Optional local supervisor. A separate datagram socket keeps bank
        // changes atomic without interleaving bytes with the viewer's input.
        if (descriptors[2].revents) {
            uint8_t message[34]{};
            const auto n=recv(bank_fd,message,sizeof message,MSG_DONTWAIT);
            if (n==33 && message[0]=='B') {
                uint8_t key[32];
                std::memcpy(key,message+1,sizeof key);
                select_bank(key);
            } else if (n<=0 && !(n<0 && (errno==EINTR || errno==EAGAIN))) {
                bank_fd=-1;
            }
        }
        if (descriptors[1].revents) {
            uint8_t request=0;
            auto got=read(video,&request,1);
            // Z + options + one ordinary frame opcode. No sticky viewer
            // settings across frames, account switches or older clients.
            uint8_t options=0;
            uint32_t menu_serial=0;
            if (got==1 && request=='Z') {
                uint8_t pair[2]{};
                if (recv(video,pair,2,MSG_WAITALL)!=2 ||
                    !FrameOptions::valid(char(pair[1]&0x7f),pair[0]) ||
                    (!patch_frames && (pair[0]&FrameOptions::patches)) ||
                    ((pair[0]&FrameOptions::local) && (!display_id ||
                     recv(video,&menu_serial,sizeof menu_serial,MSG_WAITALL)!=sizeof menu_serial))) {
                    got=-1;
                } else {
                    options=pair[0];
                    request=pair[1];
                }
            }
            // A frame request may set the high bit to draw collision boxes.
            // It is deliberately not sticky across requests or viewers.
            const char op=char(request&0x7f);
            if (got!=1) {
                release();
                close(video);
                video = -1;
            } else if (request == 'X') {
                display_id=0;
                release();
            } else if (request == 'V') {
                runtime.labels.invalidate();
                runtime.hotbar.invalidate();
                uint8_t bytes[4];
                if (recv(video,bytes,sizeof(bytes),MSG_WAITALL)!=ssize_t(sizeof(bytes))) {
                    release();
                    close(video);
                    video=-1;
                } else display_id=unsigned(bytes[0])|(unsigned(bytes[1])<<8)|
                                   (unsigned(bytes[2])<<16)|(unsigned(bytes[3])<<24);
            } else if (request == 'B') {
                // A fixed-size cache identifier, never a path, URL or ZIP.
                uint8_t key[32];
                if (recv(video,key,sizeof(key),MSG_WAITALL)!=ssize_t(sizeof(key))) {
                    release();
                    close(video);
                    video=-1;
                    continue;
                }
                select_bank(key);
            } else if (request == 'S') {
                uint8_t bytes[astra::PreviewSkins::player_bytes];
                if (recv(video,bytes,sizeof(bytes),MSG_WAITALL)!=ssize_t(sizeof(bytes))) {
                    release();
                    close(video);
                    video=-1;
                } else if (frame.data) skins.player(bytes,sizeof(bytes));
            } else if (FrameOptions::frame(op)) {
                if (!(options&FrameOptions::patches)) patch.release();
                if (!frame.data && frame.alloc_preview(count_pixels*sizeof(uint16_t))) {
                    skins.load(bank);
                    report_bank=!bank.empty();
                }
                auto* pixels=reinterpret_cast<uint16_t*>(frame.data);
                expires = runtime.frame_time_us() + 2000000;
                const int scale=(op=='U' || op=='P') ? 4 : (op=='H' || op=='h') ? 2 : 1;
                const int w=ASTRA_FRAME_WIDTH*scale, h=ASTRA_FRAME_HEIGHT*scale;
                if (pixels) runtime.web_view(display_id);
                if (mc::set_preview_water_static(options&FrameOptions::water)) scene.materials_changed();
                mc::set_preview_swim_static(options&FrameOptions::swim);
                const bool local=options&FrameOptions::local;
                runtime.hotbar.begin(options&FrameOptions::hotbar);
                runtime.labels.begin(pixels && display_id && (options&FrameOptions::menu),
                                     local,menu_serial,request,options&FrameOptions::continuation);
                const unsigned stride=request&0x80 ? mc::Renderer::scale/scale : 0;
                const bool valid = pixels && scale<=mc::Renderer::scale && scene.render(pixels,nullptr,stride)
                    && (!local || !(options&FrameOptions::menu) || !runtime.labels.data().empty());
                if (!valid) patch.release();
                if (valid && report_bank && !bank.empty()) {
                    report_bank=false;
                    runtime.emit("{\"type\":\"materials\",\"view\":"+std::to_string(display_id)+
                                 ",\"key\":"+json_string(bank.c_str())+
                                 ",\"groups\":"+std::to_string(skins.from_pack())+"}");
                }
                runtime.web_frame(valid && scene.frame_motion(),
                                  valid ? scene.frame_attachments() : mc::Entities::AttachmentCounts{});
                size_t size = count_pixels;
                // Existing controllers and already-open browser tabs use F.
                if (valid && scale<mc::Renderer::scale) {
                    const int factor=mc::Renderer::scale/scale;
                    size=w*h;
                    for (int y=0;y<h;++y)
                        for (int x=0;x<w;++x)
                            pixels[y*w+x]=pixels[(y*mc::Renderer::width+x)*factor];
                }
                using Result=astra::MenuLabels::Result;
                const uint8_t status = valid ? request : runtime.labels.result==Result::repeat ? '=' :
                                       runtime.labels.result==Result::sync ? '~' : '-';
                bool ok = write(video, &status, 1) == 1;
                if (ok && valid && (options&FrameOptions::menu)) {
                    const auto& labels=runtime.labels.data();
                    const uint8_t length[]={uint8_t(labels.size()),uint8_t(labels.size()>>8)};
                    ok=write(video,length,sizeof length)==ssize_t(sizeof length);
                    if (ok && !labels.empty())
                        ok=write(video,labels.data(),labels.size())==ssize_t(labels.size());
                }
                if (ok && valid && (options&FrameOptions::hotbar)) {
                    const uint16_t n=runtime.hotbar.size();
                    ok=write(video,&n,sizeof n)==sizeof n && (!n || write(video,runtime.hotbar.data(),n)==n);
                }
                runtime.labels.finish();
                const auto* data = reinterpret_cast<const char*>(pixels);
                size_t remaining = valid ? size * 2 : 0;
                if (ok && valid && FrameOptions::packed(op)) {
                    // Start each burst with a key even if the previous one
                    // used the same resolution. Only continuations may patch.
                    uint32_t n=0;
                    if ((options&FrameOptions::patches) && (options&FrameOptions::continuation))
                        n=uint32_t(patch.sparse(pixels,size,data));
                    if (!n) {
                        n=uint32_t(spatial.encode(pixels,w,h,data));
                        if (options&FrameOptions::patches) patch.seed(pixels,size,n);
                    }
                    ok=write(video,&n,sizeof(n))==ssize_t(sizeof(n));
                    remaining=n;
                }
                while (ok && remaining) {
                    const auto written = write(video, data, remaining);
                    if (written <= 0) ok = false;
                    else {
                        data += written;
                        remaining -= size_t(written);
                    }
                }
                if (!ok) {
                    release();
                    close(video);
                    video = -1;
                }
            }
        }
        if (!descriptors[0].revents) continue;
        const ssize_t count = ::read(STDIN_FILENO, bytes, sizeof(bytes));
        if (count <= 0) {
            runtime.command("STOP");
            return;
        }
        pending.append(bytes, size_t(count));
        if (pending.size() > 4096) {
            runtime.command("STOP");
            return;
        }
        size_t newline;
        while ((newline = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, newline);
            pending.erase(0, newline + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            runtime.command(line);
        }
    }
}

bool unsigned_value(const char* text, unsigned& value) {
    const char* end=text+std::strlen(text);
    const auto result=std::from_chars(text,end,value);
    return result.ec==std::errc{} && result.ptr==end;
}
constexpr const char* usage=R"(Astra Native | Minecraft Java 1.21.11 | protocol 774
Usage: astra-idle --host HOST --nick NAME [options]
  --port PORT              Override the discovered port
  --world-memory-mib N     Terrain cache in MiB (2..20, default 6)
  --adaptive-chunks        Adapt chunk batch requests (1..4 per tick, default fixed 2)
  --preview-cache-mib N    Extra terrain reuse while viewing (0..16, default 0)
  --world-radius N         Chunk radius (1..12, default 4)
  --p4-disk-window         File-backed cache in a private ASTRA_PACK_DIR
  --allow-transfer IP:PORT Allow one handoff to a named IPv4 endpoint
                           (repeat for up to eight pins, default none)
  --allow-http-pack HOST:PORT
                           Pin one HTTP pack origin (default disabled)
  --private-dialogs        Suppress dialog text output
  --video-fd N             Inherited bidirectional preview socket
  --bank-fd N              Local datagram socket supplied by tools.pack_client
  --prison-fd N            Inherited route descriptor
  --help                   Show this help without contacting a server

Use only on a server that permits offline-mode clients. Keep stdin open.
Type STOP on its own line to end a session. Events use JSON Lines on stdout.
)";
} // namespace

int main(int argc, char** argv) {
    const char* host = nullptr;
    const char* nick = nullptr;
    unsigned world_memory_mib = 6, cache_mib = 0;
    unsigned world_radius = 4;
    unsigned port = 0;
    unsigned video = 0, bank_fd = 0;
    unsigned prison_fd = 0;
    bool private_dialogs = false;
    std::vector<mc::TcpEndpoint> allowed;
    mc::TcpEndpoint pack_origin{};
    bool p4_disk_window = false, adaptive_chunks = false;
    for (int i = 1; i < argc; ++i) {
        auto value = [&](const char* option) -> const char* {
            if (std::strcmp(argv[i], option) || i + 1 == argc) return nullptr;
            return argv[++i];
        };
        if (!std::strcmp(argv[i], "--help")) {
            std::fputs(usage,stdout);
            return 0;
        } else if (const char* v = value("--allow-transfer")) {
            mc::TcpEndpoint next{};
            if (allowed.size()>=8 || !mc::parse_pin(v,mc::Pin::transfer,next)) {
                std::fputs("invalid transfer pin\n",stderr);
                return 2;
            }
            allowed.push_back(next);
        } else if (const char* v = value("--allow-http-pack")) {
            if (pack_origin.port || !mc::parse_pin(v,mc::Pin::http_pack,pack_origin)) {
                std::fputs("invalid HTTP pack origin\n",stderr);
                return 2;
            }
        } else if (!std::strcmp(argv[i], "--private-dialogs"))
            private_dialogs = true;
        else if (!std::strcmp(argv[i], "--adaptive-chunks"))
            adaptive_chunks = true;
        else if (!std::strcmp(argv[i], "--p4-disk-window"))
            p4_disk_window = true;
        else if (const char* v = value("--host"))
            host = v;
        else if (const char* v = value("--nick"))
            nick = v;
        else if (const char* v = value("--video-fd")) {
            if (!unsigned_value(v, video) || video < 3 || video > 1048576) return 2;
        } else if (const char* v = value("--bank-fd")) {
            if (bank_fd || !unsigned_value(v, bank_fd) || bank_fd < 3 || bank_fd > 1048576) return 2;
        } else if (const char* v = value("--prison-fd")) {
            if (!unsigned_value(v, prison_fd) || prison_fd<3 || prison_fd>1048576) return 2;
        } else if (const char* v = value("--port")) {
            if (!unsigned_value(v, port) || port==0 || port > 65535) return 2;
        }
        else if (const char* v = value("--preview-cache-mib")) {
            if (!unsigned_value(v, cache_mib) || cache_mib > 16) return 2;
        } else if (const char* v = value("--world-memory-mib")) {
            if (!unsigned_value(v, world_memory_mib)) return 2;
        } else if (const char* v = value("--world-radius")) {
            if (!unsigned_value(v, world_radius)) return 2;
        } else {
            std::fprintf(stderr, "unknown or incomplete option: %s\n", argv[i]);
            return 2;
        }
    }
    if (!host || !nick || !mc::live::valid_nick(nick) || world_memory_mib < 2 ||
        world_memory_mib > 20 || world_radius < 1 || world_radius > 12) {
        std::fputs(usage,stderr);
        return 2;
    }

    if (bank_fd) {
        int type=0;
        socklen_t length=sizeof type;
        if (bank_fd==video || bank_fd==prison_fd ||
            getsockopt(int(bank_fd),SOL_SOCKET,SO_TYPE,&type,&length) || type!=SOCK_DGRAM) return 2;
    }
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
    std::signal(SIGPIPE, SIG_IGN);

    HeadlessRuntime runtime(nick);
    if (const char* slot=std::getenv("ASTRA_LOBBY_FD")) {
        unsigned fd=0;
        if (unsigned_value(slot,fd) && fd>=3 && fd<=1048576 && fd!=video && fd!=prison_fd && fd!=bank_fd)
            runtime.lobby_slot(int(fd));
    }
    if (prison_fd) {
        if (prison_fd==video) return 2;
        runtime.prison_plan(int(prison_fd));
        close(int(prison_fd));
    }
    runtime.profiles=video!=0;
    runtime.emit("{\"type\":\"starting\",\"protocol\":774,\"host\":" +
                 json_string(host) + ",\"nick\":" + json_string(nick) + "}");
    mc::Discovery resolved;
    const char* error = nullptr;
    if (!mc::discover(host, resolved, &error)) {
        runtime.emit("{\"type\":\"end\",\"reason\":\"dns\",\"detail\":" +
                     json_string(error ? error : "unknown") + "}");
        return 1;
    }
    if (port) resolved.endpoint.port = uint16_t(port);
    runtime.emit("{\"type\":\"resolved\",\"address\":" +
                 json_string(resolved.endpoint.address) + ",\"port\":" +
                 std::to_string(resolved.endpoint.port) + ",\"srv\":" +
                 (resolved.via_srv ? "true}" : "false}"));

    mc::live::Scene scene(runtime);
    scene.set_adaptive_chunks(adaptive_chunks);
    runtime.scene_stats = &scene.metrics();
    if (!scene.init_headless(size_t(world_memory_mib) * 1024 * 1024, int(world_radius), p4_disk_window)) {
        runtime.emit("{\"type\":\"end\",\"reason\":\"headless-init\"}");
        return 1;
    }
    if constexpr (mc::Renderer::scale>=2) runtime.print("VIEW_SIZE","480 360");
    if constexpr (mc::Renderer::scale==4) runtime.print("VIEW_MAX","960 720");
    if constexpr (mc::Renderer::scale==4) runtime.print("PREFILTER","rgb565-v2");
    runtime.print("PREFILTER_SMALL","rgb565-v2");
    runtime.print("CONTROLS","p4-v1");
    runtime.print("QUICK_MOVE","v1");
    runtime.print("PREVIEW_OPTIONS","v1");
    runtime.print("LOCAL_MENU","v1");
    runtime.print("MENU_REPEAT","v1");
    if constexpr (mc::Renderer::scale>1) runtime.print("LOCAL_HOTBAR","v1");
    if constexpr (patch_frames) runtime.print("PATCH_FRAMES","v1");
    runtime.print("HITBOXES","aabb-v1");
    if (runtime.profiles) runtime.print("PRISON","trace-v1");
    if (runtime.profiles) runtime.print("HUD","overlay-v1");
    if (runtime.profiles) runtime.print("ROSTER","listed-v1");
    if (runtime.profiles) runtime.print("SKINS","p4-v1");
    if (runtime.profiles) runtime.print("MATERIALS","bank-v1");
    mc::ServerPack pack;
    mc::SteadyIoClock clock;
    mc::PosixTcpSystem system;
    mc::live::Handoff handoff;
    auto connect_once = [&](const mc::TcpEndpoint& endpoint, const char* name, bool transferred) {
        mc::TcpClientTransport transport(system, clock);
        mc::live::Client client(scene, pack, transport, clock);
        client.handoff = &handoff;
        client.private_dialogs = private_dialogs;
        client.pack_origin = pack_origin;
        return client.run(endpoint, name, nick, 0, transferred);
    };

    std::atomic_bool finished{false};
    std::thread controls(control_loop, std::ref(runtime), std::ref(finished),
                         std::ref(scene), video ? int(video) : -1, bank_fd ? int(bank_fd) : -1, cache_mib);
    auto report = connect_once(resolved.endpoint, host, false);
    // Only an operator-provided, exact numeric match can receive transfer cookies.
    // Do not resolve a server-provided name or follow a second transfer.
    if (!runtime.stop() && !handoff.cookies.empty()) {
        for (const auto& next : allowed) {
            if (!mc::matches_transfer(next,handoff.target)) continue;
            handoff.target.clear();
            report = connect_once(next,next.address.c_str(),true);
            break;
        }
    }
    finished.store(true, std::memory_order_relaxed);
    controls.join();
    runtime.emit("{\"type\":\"end\",\"reason\":" + json_string(report.end) +
                 ",\"phase\":" + std::to_string(int(report.phase)) +
                 ",\"heartbeats\":" + std::to_string(report.heartbeats) +
                 ",\"packets\":" + std::to_string(report.packets) +
                 ",\"elapsed_ms\":" + std::to_string(report.elapsed_ms) + "}");
    return std::string_view(report.end)=="user" ? 0 : 1;
}
