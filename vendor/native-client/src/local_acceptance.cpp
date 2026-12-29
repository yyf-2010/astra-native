#include "tcp_session.hpp"
#include "local_scope.hpp"
#include "local_registry_bounds.hpp"
#include "local_registry_state.hpp"
#include "local_play.hpp"
#include <fstream>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/resource.h>
struct Clock final:mc::IoClock,mc::SessionClock {
    mc::SteadyIoClock clock;uint64_t now_ms() const override{return clock.now_ms();}
};
// Auditable bounded raw persistence, not a semantic registry database or default cache.
using Archive=mc::LocalRegistryStore;
struct Trace final:mc::SessionPacketTrace {
    std::ofstream out;std::string prefix;size_t count=0,saved_bytes=0;bool ok=true;Clock& clock;
    uint64_t play_join_ms=0,play_ka_rx=0,play_ka_tx=0,play_ka_matched=0;
    std::array<uint8_t,8> pending_echo{};bool pending=false;
    Trace(const std::string& path,Clock& c):out(path+".packets.jsonl"),prefix(path),clock(c){}
    void packet(bool outbound,mc::LoginState phase,const uint8_t* p,size_t n,bool accepted) noexcept override {
        if(++count>8192){ok=false;return;}mc::VarInt id;size_t offset=0;
        while(offset<n && !id.done && !id.bad)id.push(p[offset++]);
        const bool keep=phase==mc::LoginState::simulated_play && n-offset==8 && ((outbound&&id.value()==0x1b)||(!outbound&&id.value()==0x2b));
        if(accepted && !outbound && phase==mc::LoginState::simulated_play && id.value()==0x30)play_join_ms=clock.now_ms();
        if(accepted && keep){
            if(outbound){++play_ka_tx;std::copy(p+offset,p+n,pending_echo.begin());pending=true;}
            else{++play_ka_rx;if(pending&&std::equal(p+offset,p+n,pending_echo.begin()))++play_ka_matched;pending=false;}
        }
        out<<"{\"ms\":"<<clock.now_ms()<<",\"outbound\":"<<outbound<<",\"phase\":"<<int(phase)<<",\"id\":"<<id.value()<<",\"bytes\":"<<n<<",\"accepted\":"<<accepted<<",\"crc32\":"<<crc32(0,p,static_cast<uInt>(n));
        if(keep){out<<",\"keep_alive_hex\":\"";for(size_t i=offset;i<n;++i)out<<"0123456789abcdef"[p[i]>>4]<<"0123456789abcdef"[p[i]&15];out<<"\"";}out<<"}\n";
        if(!outbound && phase==mc::LoginState::simulated_play && accepted) {
            if(n>33554432-saved_bytes){ok=false;return;}
            std::ofstream packet(prefix+".play-"+std::to_string(count)+"-"+std::to_string(id.value())+".bin",std::ios::binary);packet.write(reinterpret_cast<const char*>(p),n);saved_bytes+=n;if(!packet)ok=false;
        }
        if(!accepted && !outbound) {std::ofstream rejected(prefix+".rejected-"+std::to_string(int(phase))+"-"+std::to_string(id.value())+".bin",std::ios::binary);rejected.write(reinterpret_cast<const char*>(p),n);}
        out.flush();if(!out)ok=false;
    }
};
int main(int argc,char** argv) {
    if(argc!=13){std::fprintf(stderr,"usage: local_acceptance --host 127.0.0.1 --port PORT --name NAME --uuid OFFLINE_V3_UUID --seconds 120..180 --evidence FILE_PREFIX\n");return 2;}
    const char* keys[]={"--host","--port","--name","--uuid","--seconds","--evidence"};
    for(int i=0;i<6;++i)if(std::strcmp(argv[i*2+1],keys[i]))return 2;
    auto number=[](const char* p,uint32_t& v){if(!*p)return false;v=0;for(;*p;++p){if(*p<'0'||*p>'9'||v>65535)return false;v=v*10+(*p-'0');}return true;};
    uint32_t port=0,seconds=0;
    if(!number(argv[4],port)||!number(argv[10],seconds)||!mc::valid_local_scope(argv[2],port,seconds,argv[6],argv[8]))return 2;
    Clock clock;Archive archive(argv[12]);Trace trace(argv[12],clock);if(!trace.out)return 3;
    mc::HeapReceiveAllocator allocator;mc::ReceiveBudget budget(allocator,65536);
    mc::LocalPlay play;
    mc::CompressedOfflineSession session(&clock,&archive,&budget,{32768,32768},&trace,&play);
    mc::PosixTcpSystem system;mc::TcpClientTransport tcp(system,clock);mc::LocalOfflineAuth auth(argv[6],argv[8]);
    const auto start=clock.now_ms();const auto result=mc::run_tcp_session(tcp,session,auth,{argv[2],static_cast<uint16_t>(port)},{3000,25000,3000,seconds*1000});
    const auto elapsed=clock.now_ms()-start;const auto& metrics=session.metrics();rusage usage{};getrusage(RUSAGE_SELF,&usage);
    // This is CLIENT evidence only. Launcher must also match vanilla server logs/version/listener.
    const auto play_ms=trace.play_join_ms?clock.now_ms()-trace.play_join_ms:0;
    const bool client_goal=result.code==mc::TcpRunCode::budget_exhausted && metrics.play_login_received && play_ms>=120000 && trace.play_ka_matched>=3 && play.loaded() && trace.ok;
    std::ofstream index(std::string(argv[12])+".registry-index.json");index<<"[";
    for(size_t i=0;i<archive.registry_count;++i){if(i)index<<",";index<<"{\"registry\":\""<<archive.registries[i].name<<"\",\"entries\":"<<archive.registries[i].entries<<"}";}index<<"]\n";
    std::ofstream out(std::string(argv[12])+".result.json");
    out<<"{\"client_goal\":"<<(client_goal?"true":"false")<<",\"real_server_acceptance\":false,\"elapsed_ms\":"<<elapsed<<",\"play_login_received\":"<<metrics.play_login_received<<",\"play_duration_ms\":"<<play_ms<<",\"play_ka_rx\":"<<trace.play_ka_rx<<",\"play_ka_tx\":"<<trace.play_ka_tx<<",\"play_ka_matched\":"<<trace.play_ka_matched<<",\"chunks_validated\":"<<play.chunks<<",\"teleport_replies\":"<<play.teleport_replies<<",\"batch_replies\":"<<play.batch_replies<<",\"player_loaded\":"<<play.loaded()<<",\"registry_count\":"<<archive.registry_count<<",\"tag_ids_validated\":"<<archive.tag_ids<<",\"entity_id\":"<<metrics.play_entity_id<<",\"keep_alive_rx\":"<<metrics.keep_alive_received<<",\"keep_alive_tx\":"<<metrics.keep_alive_replied<<",\"rx_bytes\":"<<result.received<<",\"tx_bytes\":"<<result.sent<<",\"run_code\":"<<int(result.code)<<",\"protocol_error\":"<<int(result.protocol)<<",\"login_error\":"<<int(result.login)<<",\"framing_error\":"<<int(result.framing)<<",\"native_error\":"<<result.native_error<<",\"rss_highwater_bytes\":"<<usage.ru_maxrss<<",\"user_cpu_seconds\":"<<usage.ru_utime.tv_sec+usage.ru_utime.tv_usec/1000000.0<<",\"system_cpu_seconds\":"<<usage.ru_stime.tv_sec+usage.ru_stime.tv_usec/1000000.0<<",\"lease_peak\":"<<budget.peak<<",\"lease_live\":"<<budget.live<<"}\n";
    std::printf("client_goal=%d PlayLogin=%d KeepAlive=%llu duration_ms=%llu result=%d; requires separate server-side acceptance\n",client_goal,metrics.play_login_received,static_cast<unsigned long long>(metrics.keep_alive_replied),static_cast<unsigned long long>(elapsed),int(result.code));
    return client_goal && out?0:4;
}
