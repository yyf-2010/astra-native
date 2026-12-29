#pragma once
#include "live_wire.hpp"
#include "native_memory.hpp"

namespace mc::live {
struct Events;

// Inline dialogs only. The board owns the controls, button actions and the
// original NBT. The host may return an index plus the user's numeric choices.
// It never receives a protocol blob or supplies an action ID or command.
class Dialog {
  public:
    static constexpr unsigned max_fields = 4, max_buttons = 8;
    static constexpr size_t max_input = 224;
    struct Input {
        char line[max_input]{};
    };
    enum class Result { rejected, handled, send_error };
    // Receives an anonymous compound, with holder ID already removed.
    bool show(In, bool play, Events&, bool controls_only = false);
    void close(Events&);
    Result choose(const Input&, PlayReply, Events&);
    bool active() const { return serial_ != 0; }
    struct Tag {
        uint8_t type = 0;
        In body{};
    };

  private:
    using Name = std::string_view;
    struct Slider {
        Name key;
        Tag label;
        float start, end, initial, step;
    } fields_[max_fields]{};
    enum class Kind { disabled, close, custom, command };
    struct Button {
        Tag label, payload;
        Name value;
        Kind kind = Kind::disabled;
        bool dynamic = false;
    } buttons_[max_buttons]{};
    unsigned nfields_ = 0, nbuttons_ = 0, serial_ = 0;
    bool play_ = false;
    bool controls_only_ = false;
    Buffer bytes_;
    bool load(Tag root);
    bool retain_entry_action();
    bool field(Tag item);
    bool button(Tag item);
    void present(Tag root, Events&);
    bool encode(const Button&, const float*, Out<3072>&) const;
};
} // namespace mc::live
