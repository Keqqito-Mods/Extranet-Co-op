// ClassScan.hpp - v0.21.253 (me2-qa 004217: PortScenes took 5 to 6 ms of every frame): a pass over GObjects asks the same
// question of tens of thousands of objects, and EngineBridge::IsA checks each object's and class's memory first. The answer
// depends only on the object's class, so one scan works it out once per class and then reads only the class pointer.
//
// Rules: a ClassScan lives for one scan, on the stack (a class can be freed between ticks, never within a scan that runs no
// script); it takes only objects just read from GObjects (such an object is live, so its header can be read).
#pragma once
#include <cstdint>
#include "Game/Common/EngineBridge.hpp"

namespace ME3Coop {

class ClassScan {
public:
    ClassScan() = default;
    explicit ClassScan(const UClass* cls) : m_cls(cls) {}

    // o is an m_cls, as EngineBridge::IsA says
    bool Is(const UObject* o) {
        return Of(o, [this](const UObject* x) { return static_cast<uint8_t>(EngineBridge::Get().IsA(x, m_cls) ? 1 : 0); }) != 0;
    }

    // kinds(o): a value that depends only on o's class; 0 for an object that isn't live
    template <typename F> uint8_t Of(const UObject* o, F&& kinds) {
        EngineBridge& eb = EngineBridge::Get();
        const UClass* c = eb.ClassOf(o);
        if (!c) return 0;
        const uintptr_t a = reinterpret_cast<uintptr_t>(c);
        Slot& s = m_slots[((a >> 4) ^ (a >> 14)) & (kSlots - 1)];
        if (s.cls == c) return s.value && eb.IsLiveObject(o) ? s.value : 0;
        if (!eb.IsLiveObject(o)) return 0;   // says nothing about its class
        s.value = kinds(o);
        s.cls = c;
        return s.value;
    }

private:
    static constexpr size_t kSlots = 1024;
    struct Slot { const UClass* cls = nullptr; uint8_t value = 0; };
    const UClass* m_cls = nullptr;
    Slot m_slots[kSlots];
};

}  // namespace ME3Coop
