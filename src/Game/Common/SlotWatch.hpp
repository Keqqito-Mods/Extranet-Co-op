// SlotWatch.hpp - v0.21.189 (me3-qa 004235: CutsceneWatch and KismetSync took 1.3 to 1.6 ms of every frame): both walk 30,000 GObjects slots a
// frame looking for new objects, and nearly every slot holds what it held at the last look. This remembers each slot's pointer, so an
// unchanged slot costs one compare and its object isn't read.
//
// An address alone never proves an object is the same one (a new object can sit in the old one's slot at the old address), so
// every 16th block of slots is looked at anyway, another one at each pass: all of them within 16 passes (about 2 s).
// A caller calls BeginPass when its cursor is back at 0, asks Look for every slot (empty ones too), and calls Clear when it drops its objects.
#pragma once
#include <cstdint>
#include <vector>
#include "Game/Common/EngineBridge.hpp"

namespace ME3Coop {

class SlotWatch {
public:
    void Clear() { m_seen.clear(); m_pass = 0; }     // a new world, or the caller forgot its objects
    void BeginPass(int32_t count) { ++m_pass; if (m_seen.size() < static_cast<size_t>(count)) m_seen.resize(static_cast<size_t>(count) + 4096, nullptr); }
    // slot i holds o now: must the caller look at it?
    bool Look(int32_t i, const UObject* o) {
        if (static_cast<size_t>(i) >= m_seen.size()) return true;
        const UObject*& was = m_seen[static_cast<size_t>(i)];
        if (was == o && ((static_cast<uint32_t>(i) >> 10) + m_pass) % 16 != 0) return false;
        was = o;
        return true;
    }
    // the caller passed over the object in slot i for a reason that may go away (its address is still listed for a freed object): look again next pass
    void Forget(int32_t i) { if (static_cast<size_t>(i) < m_seen.size()) m_seen[static_cast<size_t>(i)] = nullptr; }

private:
    std::vector<const UObject*> m_seen;   // compared only, never read through
    uint32_t m_pass = 0;
};

}  // namespace ME3Coop
