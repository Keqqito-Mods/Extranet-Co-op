// NameScan.hpp - v0.21.196 (me3-qa 004257: 40 to 60 ms in a client's frame for each host event whose originator was looked up): a search
// through GObjects for one object name ("SFXStuntActor_5") built a string for every object. The answer depends only on the object's FName,
// so the number is compared first, and each name's text only once (as ClassScan does with classes; same rules: one scan, on the stack,
// objects just read from GObjects).
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include "Game/Common/EngineBridge.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {

class NameScan {
public:
    // leaf: as EngineBridge::NameWithNumber writes it (an FName with Number n > 0 reads "<text>_<n - 1>")
    explicit NameScan(const std::string& leaf) : m_full(leaf) {
        const size_t us = leaf.find_last_of('_');
        if (us == std::string::npos || us == 0 || us + 1 >= leaf.size() || leaf.size() - us > 9) return;
        int32_t n = 0;
        for (size_t i = us + 1; i < leaf.size(); ++i) {
            if (leaf[i] < '0' || leaf[i] > '9') return;
            n = n * 10 + (leaf[i] - '0');
        }
        if (leaf[us + 1] == '0' && leaf.size() > us + 2) return;   // "_05" is text, never a number
        m_base = leaf.substr(0, us);
        m_number = n + 1;
    }

    // the path's last name
    static std::string LeafOf(const std::string& path) {
        const size_t dot = path.find_last_of('.');
        return dot == std::string::npos ? path : path.substr(dot + 1);
    }

    bool Is(const UObject* o) {
        const Sdk::FNameRaw n = Field<Sdk::FNameRaw>(o, Sdk::Object_Name);
        const bool numbered = n.Number > 0;
        if (numbered && n.Number != m_number) return false;   // m_number is 0 when the leaf has none
        const uint64_t key = (static_cast<uint64_t>(n.Index) << 2) | (numbered ? 3u : 1u);   // never 0
        Slot& s = m_slots[(n.Index ^ (n.Index >> 11)) & (kSlots - 1)];
        if (s.key != key) {
            s.same = strcmp(EngineBridge::Get().Name(o), (numbered ? m_base : m_full).c_str()) == 0;
            s.key = key;
        }
        return s.same;
    }

private:
    static constexpr size_t kSlots = 2048;
    struct Slot { uint64_t key = 0; bool same = false; };
    std::string m_full, m_base;
    int32_t m_number = 0;
    Slot m_slots[kSlots];
};

}  // namespace ME3Coop
