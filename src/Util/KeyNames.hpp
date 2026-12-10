#pragma once
// Key and gamepad-button names for ME3LECoop.ini (v0.6.0, roadmap stage 1 item 15). Engine-free and
// Windows-header-free so ProtocolTests cover parsing both ways.
//
// A keyboard/mouse binding packs a virtual-key code with modifiers: bits 0-7 VK, bit 8 Alt, bit 9
// Ctrl, bit 10 Shift. Text form: "Alt+1", "F11", "G", "Enter", "MouseMiddle", "Mouse4", "None".
// A gamepad binding is an XInput button mask; text form "A", "DPadUp", "LB", "None".

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>

namespace ME3Coop {

constexpr uint32_t kKeyAlt = 1u << 8, kKeyCtrl = 1u << 9, kKeyShift = 1u << 10;
// v0.11.1 (user request): "Game" = whatever key the game binds to its action command (PC_Action), read
// from the game's live bindings at runtime. Only meaningful for the Use key; KeyVk() of it is 0.
constexpr uint32_t kKeyFollowGame = 1u << 16;
inline uint8_t KeyVk(uint32_t binding) { return static_cast<uint8_t>(binding & 0xFF); }

namespace KeyNamesDetail {
struct NamedKey { const char* name; uint8_t vk; };
// Win32 VK codes, spelled out so this header needs no <windows.h>.
inline const NamedKey* Table(size_t& n) {
    static const NamedKey k[] = {
        { "None", 0x00 }, { "MouseLeft", 0x01 }, { "MouseRight", 0x02 }, { "MouseMiddle", 0x04 }, { "Mouse4", 0x05 }, { "Mouse5", 0x06 },
        { "Backspace", 0x08 }, { "Tab", 0x09 }, { "Enter", 0x0D }, { "Pause", 0x13 }, { "CapsLock", 0x14 }, { "Escape", 0x1B },
        { "Space", 0x20 }, { "PageUp", 0x21 }, { "PageDown", 0x22 }, { "End", 0x23 }, { "Home", 0x24 },
        { "Left", 0x25 }, { "Up", 0x26 }, { "Right", 0x27 }, { "Down", 0x28 }, { "Insert", 0x2D }, { "Delete", 0x2E },
        { "Num0", 0x60 }, { "Num1", 0x61 }, { "Num2", 0x62 }, { "Num3", 0x63 }, { "Num4", 0x64 }, { "Num5", 0x65 },
        { "Num6", 0x66 }, { "Num7", 0x67 }, { "Num8", 0x68 }, { "Num9", 0x69 }, { "NumMultiply", 0x6A }, { "NumAdd", 0x6B },
        { "NumSubtract", 0x6D }, { "NumDecimal", 0x6E }, { "NumDivide", 0x6F },
        { "F1", 0x70 }, { "F2", 0x71 }, { "F3", 0x72 }, { "F4", 0x73 }, { "F5", 0x74 }, { "F6", 0x75 }, { "F7", 0x76 },
        { "F8", 0x77 }, { "F9", 0x78 }, { "F10", 0x79 }, { "F11", 0x7A }, { "F12", 0x7B },
        { "Semicolon", 0xBA }, { "Equals", 0xBB }, { "Comma", 0xBC }, { "Minus", 0xBD }, { "Period", 0xBE }, { "Slash", 0xBF },
        { "Tilde", 0xC0 }, { "LeftBracket", 0xDB }, { "Backslash", 0xDC }, { "RightBracket", 0xDD }, { "Quote", 0xDE },
        { "LeftShift", 0xA0 }, { "RightShift", 0xA1 }, { "LeftCtrl", 0xA2 }, { "RightCtrl", 0xA3 }, { "LeftAlt", 0xA4 }, { "RightAlt", 0xA5 },
    };
    n = sizeof(k) / sizeof(k[0]);
    return k;
}
inline bool SameNoCase(const std::string& a, const char* b) {
    size_t i = 0;
    for (; i < a.size() && b[i]; ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return i == a.size() && !b[i];
}
inline std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}
} // namespace KeyNamesDetail

// "Alt+1" -> binding; false if a part isn't a known key or modifier.
inline bool ParseKey(const std::string& text, uint32_t& out) {
    using namespace KeyNamesDetail;
    uint32_t mods = 0;
    std::string rest = Trim(text);
    for (;;) {
        const size_t plus = rest.find('+');
        if (plus == std::string::npos || plus + 1 >= rest.size()) break;   // "+" alone or trailing: not a modifier
        const std::string m = Trim(rest.substr(0, plus));
        if (SameNoCase(m, "Alt")) mods |= kKeyAlt;
        else if (SameNoCase(m, "Ctrl") || SameNoCase(m, "Control")) mods |= kKeyCtrl;
        else if (SameNoCase(m, "Shift")) mods |= kKeyShift;
        else return false;
        rest = Trim(rest.substr(plus + 1));
    }
    if (mods == 0 && SameNoCase(rest, "Game")) { out = kKeyFollowGame; return true; }
    if (rest.size() == 1 && std::isalnum(static_cast<unsigned char>(rest[0]))) {
        out = static_cast<uint32_t>(std::toupper(static_cast<unsigned char>(rest[0]))) | mods;   // VK 'A'-'Z', '0'-'9'
        return true;
    }
    size_t n = 0;
    const NamedKey* t = Table(n);
    for (size_t i = 0; i < n; ++i)
        if (SameNoCase(rest, t[i].name)) { out = t[i].vk ? (t[i].vk | mods) : 0; return true; }
    return false;
}

inline std::string KeyName(uint32_t binding) {
    using namespace KeyNamesDetail;
    if (binding == kKeyFollowGame) return "Game";
    const uint8_t vk = KeyVk(binding);
    std::string s;
    if (binding & kKeyCtrl) s += "Ctrl+";
    if (binding & kKeyAlt) s += "Alt+";
    if (binding & kKeyShift) s += "Shift+";
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return s + static_cast<char>(vk);
    size_t n = 0;
    const NamedKey* t = Table(n);
    for (size_t i = 0; i < n; ++i) if (t[i].vk == vk) return s + t[i].name;
    char b[16];
    snprintf(b, sizeof(b), "VK%02X", vk);
    return s + b;
}

// v0.11.1: an Unreal key name from the game's bindings (BioInput: "SpaceBar", "LeftShift", "E", "Five",
// "NumPadOne", "LeftMouseButton") -> Win32 VK. False for gamepad ("XboxTypeS_*") and unknown names.
inline bool Ue3KeyToVk(const std::string& name, uint8_t& vk) {
    using namespace KeyNamesDetail;
    const std::string n = Trim(name);
    if (n.size() == 1 && std::isalpha(static_cast<unsigned char>(n[0]))) { vk = static_cast<uint8_t>(std::toupper(static_cast<unsigned char>(n[0]))); return true; }
    static const char* digits[] = { "Zero", "One", "Two", "Three", "Four", "Five", "Six", "Seven", "Eight", "Nine" };
    for (int i = 0; i < 10; ++i) {
        if (SameNoCase(n, digits[i])) { vk = static_cast<uint8_t>('0' + i); return true; }
        if (SameNoCase(n, (std::string("NumPad") + digits[i]).c_str())) { vk = static_cast<uint8_t>(0x60 + i); return true; }
    }
    if (n.size() >= 2 && (n[0] == 'F' || n[0] == 'f')) {
        int f = 0;
        for (size_t i = 1; i < n.size(); ++i) { if (!std::isdigit(static_cast<unsigned char>(n[i]))) { f = -1; break; } f = f * 10 + (n[i] - '0'); }
        if (f >= 1 && f <= 12) { vk = static_cast<uint8_t>(0x6F + f); return true; }
    }
    static const NamedKey ue3[] = {
        { "SpaceBar", 0x20 }, { "Enter", 0x0D }, { "Escape", 0x1B }, { "Tab", 0x09 }, { "BackSpace", 0x08 }, { "CapsLock", 0x14 },
        { "LeftShift", 0xA0 }, { "RightShift", 0xA1 }, { "LeftControl", 0xA2 }, { "RightControl", 0xA3 }, { "LeftAlt", 0xA4 }, { "RightAlt", 0xA5 },
        { "LeftMouseButton", 0x01 }, { "RightMouseButton", 0x02 }, { "MiddleMouseButton", 0x04 }, { "ThumbMouseButton", 0x05 }, { "ThumbMouseButton2", 0x06 },
        { "Insert", 0x2D }, { "Delete", 0x2E }, { "Home", 0x24 }, { "End", 0x23 }, { "PageUp", 0x21 }, { "PageDown", 0x22 },
        { "Up", 0x26 }, { "Down", 0x28 }, { "Left", 0x25 }, { "Right", 0x27 }, { "Pause", 0x13 },
        { "Multiply", 0x6A }, { "Add", 0x6B }, { "Subtract", 0x6D }, { "Decimal", 0x6E }, { "Divide", 0x6F },
        { "Semicolon", 0xBA }, { "Equals", 0xBB }, { "Comma", 0xBC }, { "Underscore", 0xBD }, { "Period", 0xBE }, { "Slash", 0xBF },
        { "Tilde", 0xC0 }, { "LeftBracket", 0xDB }, { "Backslash", 0xDC }, { "RightBracket", 0xDD }, { "Quote", 0xDE },
    };
    for (const NamedKey& k : ue3) if (SameNoCase(n, k.name)) { vk = k.vk; return true; }
    return false;
}

// XInput button masks (XINPUT_GAMEPAD_*), spelled out for the same reason.
namespace PadDetail {
struct NamedPad { const char* name; uint16_t mask; };
inline const NamedPad* Table(size_t& n) {
    static const NamedPad k[] = {
        { "None", 0 }, { "DPadUp", 0x0001 }, { "DPadDown", 0x0002 }, { "DPadLeft", 0x0004 }, { "DPadRight", 0x0008 },
        { "Start", 0x0010 }, { "Back", 0x0020 }, { "LS", 0x0040 }, { "RS", 0x0080 }, { "LB", 0x0100 }, { "RB", 0x0200 },
        { "A", 0x1000 }, { "B", 0x2000 }, { "X", 0x4000 }, { "Y", 0x8000 },
    };
    n = sizeof(k) / sizeof(k[0]);
    return k;
}
} // namespace PadDetail

inline bool ParsePadButton(const std::string& text, uint16_t& out) {
    size_t n = 0;
    const PadDetail::NamedPad* t = PadDetail::Table(n);
    const std::string s = KeyNamesDetail::Trim(text);
    for (size_t i = 0; i < n; ++i) if (KeyNamesDetail::SameNoCase(s, t[i].name)) { out = t[i].mask; return true; }
    return false;
}

inline std::string PadButtonName(uint16_t mask) {
    size_t n = 0;
    const PadDetail::NamedPad* t = PadDetail::Table(n);
    for (size_t i = 0; i < n; ++i) if (t[i].mask == mask) return t[i].name;
    return "None";
}

} // namespace ME3Coop
