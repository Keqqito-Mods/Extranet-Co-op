#include "ClassScan.hpp"
#include "HotbarSync.hpp"

#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "CombatSync.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"
#include "PadCombos.hpp"
#include "SquadManager.hpp"

namespace ME3Coop {

using namespace Sdk;

HotbarSync& HotbarSync::Get() {
    static HotbarSync instance;
    return instance;
}

UObject* HotbarSync::FindPowerWheel() {
    EngineBridge& eb = EngineBridge::Get();
    // v0.18.4 (S1.1): the HUD (and its wheel) is rebuilt around cutscenes and on map changes; IsPendingKill / IsA refuse a
    // freed object now, and Tick drops the cached wheel on those changes too.
    if (m_wheel && eb.IsLiveObject(m_wheel) && !eb.IsPendingKill(m_wheel) && eb.IsA(m_wheel, "SFXSFHandler_PCPowerWheel")) return m_wheel;
    m_wheel = nullptr;
    UClass* cls = eb.FindClass("SFXSFHandler_PCPowerWheel");
    TArray<UObject*>* objs = eb.GObjects();
    ClassScan is(cls);   // v0.21.189
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (o && is.Is(o) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) { m_wheel = o; break; }
    }
    return m_wheel;
}

bool HotbarSync::Apply(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* wheel = FindPowerWheel();
    FNameRaw player{};
    if (!pc || !eb.IsA(pc, "BioPlayerController") || !wheel || !eb.FindName("Player", player)) {
        if (m_failLogs++ < 3) Log(std::string("HotbarSync: can't map our squadmate's powers yet (") + (!wheel ? "no PC power wheel" : "no controller") + ")");
        return false;
    }
    Define* defs = reinterpret_cast<Define*>(reinterpret_cast<uint8_t*>(pc) + BioPC_HotKeyDefines);
    if (!m_haveSaved) { std::memcpy(m_saved, defs, sizeof(m_saved)); m_haveSaved = true; }
    eb.Call(wheel, "SetupPlayerPowers", "SFXSFHandler_PowerWheel", nullptr);   // icons for the pawn we control now
    // Only powers our squadmate can use (CombatSync's list: learned, not passive), in its order.
    std::vector<FNameRaw> usable;
    CombatSync::Get().UsablePowersOf(pawn, &usable);
    auto& icons = Field<TArray<UObject*>>(wheel, PowerWheel_PowerIcons);
    for (Define& d : *reinterpret_cast<Define(*)[8]>(defs)) d = Define{};
    int slot = 0;
    std::string names;
    std::vector<FNameRaw> shown;   // v0.18.111: the powers the wheel shows (learned ones), for the pad's slots too
    for (const FNameRaw& want : usable) {
        if (slot >= 8) break;
        for (int i = 0; icons.Data && i < std::min(icons.Count, 64); ++i) {
            UObject* icon = icons.Data[i];
            if (!icon || Field<UObject*>(icon, PowerIcon_Pawn) != pawn || !eb.FNameEquals(Field<FNameRaw>(icon, PowerIcon_PowerName), want)) continue;
            defs[slot].nmPawn = player;
            defs[slot].nmPower = want;
            Parms::NewSetQuickSlotPower q{ slot, i, 1u, 1u };
            eb.Call(wheel, "NewSetQuickSlotPower", "SFXSFHandler_PCPowerWheel", &q);
            names += (names.empty() ? "" : ", ") + std::to_string(slot + 1) + " " + eb.FNameToString(want);
            shown.push_back(want);
            ++slot;
            break;
        }
    }
    // Run 000049: slots left empty kept Shepard's old icons; the bar is redrawn from the defines.
    eb.Call(wheel, "SetupQuickSlotPowers", "SFXSFHandler_PCPowerWheel", nullptr);
    m_appliedFor = pawn;
    m_appliedPc = pc;
    PadApply(pawn, shown);
    Log("HotbarSync: hotbar shows " + eb.NameWithNumber(pawn) + "'s powers (" + (names.empty() ? std::string("none found on the wheel") : names) +
        "); Shepard's slots come back when you hand it back");
    return true;
}

void HotbarSync::Restore(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    PadRestore();
    if (!m_haveSaved) { m_appliedFor = nullptr; return; }
    UObject* pc = eb.PC();
    if (pc && pc == m_appliedPc && !eb.IsPendingKill(pc)) {
        std::memcpy(reinterpret_cast<uint8_t*>(pc) + BioPC_HotKeyDefines, m_saved, sizeof(m_saved));
        if (UObject* wheel = FindPowerWheel()) {
            eb.Call(wheel, "SetupPlayerPowers", "SFXSFHandler_PowerWheel", nullptr);
            eb.Call(wheel, "SetupQuickSlotPowers", "SFXSFHandler_PCPowerWheel", nullptr);
        }
        Log(std::string("HotbarSync: Shepard's hotbar slots are back (") + why + ")");
    }
    m_haveSaved = false;
    m_appliedFor = nullptr;
    m_appliedPc = nullptr;
}

void HotbarSync::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) {                 // a new world: the old controller and wheel are gone
        m_epoch = eb.WorldEpoch();
        m_haveSaved = false;                          // the new world reads the defines from the save again
        m_appliedFor = nullptr;
        m_appliedPc = nullptr;
        m_wheel = nullptr;
        m_failLogs = 0;
        m_padHaveSaved = false;                       // v0.18.109: the new world's PlayerInput reads its slots from the save
        m_padInput = nullptr;
    }
    // v0.18.4 (S1.1): the HUD is rebuilt around cutscenes and conversations: find the wheel again after a mode change
    const int mode = eb.CurrentGameMode();
    if (mode != m_lastMode) { m_lastMode = mode; m_wheel = nullptr; }
    NetManager& net = NetManager::Get();
    const bool want = net.IsClient() && net.IsHandshaken() && GameState::Get().Settings().hotbarSquadPowers.load();
    APawn* me = want ? SquadManager::Get().PossessedPawn() : nullptr;
    if (me && me == m_appliedFor) { PadTick(me); return; }
    if (me == m_appliedFor) return;
    if (m_appliedFor || m_haveSaved) Restore(me ? "another squadmate" : "hand-back");
    if (!me) return;
    const double now = EngineBridge::NowMs();
    if (now < m_nextTryMs) return;
    if (!Apply(me)) m_nextTryMs = now + 2000.0;
}

// ---- v0.18.109 (user decision D2): the pad's quick powers for the squadmate we play ----------------------------------------
UObject* HotbarSync::PadInput() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* in = pc ? Field<UObject*>(pc, PC_PlayerInput) : nullptr;
    return (in && eb.IsLiveObject(in) && eb.IsA(in, "BioPlayerInput")) ? in : nullptr;
}

static FNameRaw* PadSlots(UObject* input) {
    return reinterpret_cast<FNameRaw*>(reinterpret_cast<uint8_t*>(input) + BioPlayerInput_MappedPower);
}

// A slot holds a power's class name (SFXPowerManager's remap writes Power.Class.Name) or, from older saves, its PowerName.
UObject* HotbarSync::FindOwnPower(APawn* pawn, const FNameRaw& slot, FNameRaw* powerName) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pm = pawn ? Field<UObject*>(pawn, BioPawn_PowerManager) : nullptr;
    if (!pm || slot.Index == 0) return nullptr;
    const std::string want = eb.FNameToString(slot);
    auto& list = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    for (int i = 0; list.Data && i < std::min(list.Count, 48); ++i) {
        UObject* p = list.Data[i];
        if (!p || !eb.IsLiveObject(p)) continue;
        const FNameRaw pn = Field<FNameRaw>(p, PowerAction_PowerName);
        if (eb.FNameEquals(pn, slot) || want == eb.Name(eb.ClassOf(p))) {
            if (powerName) *powerName = pn;
            return p;
        }
    }
    return nullptr;
}

void HotbarSync::PadApply(APawn* pawn, const std::vector<FNameRaw>& shown) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* in = PadInput();
    if (!in) return;
    FNameRaw* slots = PadSlots(in);
    if (!m_padHaveSaved || m_padInput != in) {
        for (int i = 0; i < kPadMappedPowers; ++i) m_padSaved[i] = slots[i];
        m_padHaveSaved = true;
        m_padInput = in;
    }
    // v0.18.111 (ME3 QA 001057: an early-Mars Liara with only Singularity learned got Warp and Stasis on RB/Y, refused at cast):
    // the slots take the powers the wheel shows, as the hotbar does, not every power the squadmate has
    const std::vector<FNameRaw>& usable = shown;
    std::string names;
    for (int i = 0; i < kPadMappedPowers; ++i) {
        FNameRaw cls{};
        UObject* p = i < static_cast<int>(usable.size()) ? FindOwnPower(pawn, usable[static_cast<size_t>(i)], nullptr) : nullptr;
        if (p && eb.FindName(eb.Name(eb.ClassOf(p)), cls)) slots[i] = cls;
        else slots[i] = FNameRaw{};
        m_padLast[i] = slots[i];
        static const char* kBtn[3] = { "LB", "RB", "Y" };
        names += std::string(names.empty() ? "" : ", ") + kBtn[i] + " " + (slots[i].Index ? eb.FNameToString(slots[i]) : std::string("none"));
    }
    for (int i = 0; i < 3; ++i) { m_padWasDown[i] = false; m_padBackSeen[i] = false; m_padDownMs[i] = 0; }
    Log("HotbarSync: the pad's quick powers are " + eb.NameWithNumber(pawn) + "'s (" + names + "); the power wheel maps others to LB/RB/Y");
}

void HotbarSync::PadRestore() {
    if (!m_padHaveSaved) return;
    UObject* in = PadInput();
    if (in && in == m_padInput) {
        FNameRaw* slots = PadSlots(in);
        for (int i = 0; i < kPadMappedPowers; ++i) slots[i] = m_padSaved[i];
        Log("HotbarSync: Shepard's pad quick powers are back");
    }
    m_padHaveSaved = false;
    m_padInput = nullptr;
}

void HotbarSync::PadTick(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* in = PadInput();
    if (!in || in != m_padInput) return;
    FNameRaw* slots = PadSlots(in);
    static const char* kBtn[3] = { "LB", "RB", "Y" };
    for (int i = 0; i < kPadMappedPowers; ++i) {
        if (slots[i].Index == m_padLast[i].Index && slots[i].Number == m_padLast[i].Number) continue;
        m_padLast[i] = slots[i];
        if (m_padLogs++ < 40)
            Log(std::string("HotbarSync: the pad's ") + kBtn[i] + " quick power is now " + (slots[i].Index ? eb.FNameToString(slots[i]) : std::string("none")) +
                " (mapped in the power wheel)");
    }
    Gamepad& pad = Gamepad::Get();
    const double now = EngineBridge::NowMs();
    const int mode = eb.CurrentGameMode();
    static const uint32_t kMask[3] = { 0x0100, 0x0200, PadCombo::kY };   // XINPUT LEFT_SHOULDER, RIGHT_SHOULDER, Y
    for (int i = 0; i < 3; ++i) {
        const bool down = pad.Down(kMask[i]);
        if (down && !m_padWasDown[i]) { m_padDownMs[i] = now; m_padBackSeen[i] = false; }
        if (down && pad.Down(PadCombo::kBack)) m_padBackSeen[i] = true;   // Back + Y is vote 4, not a power
        if (!down && m_padWasDown[i]) {
            // LB/RB: a tap under 0.3 s (a hold opens the weapon/power wheel); Y: on release (Console_UsePower3)
            const bool tap = i == 2 || now - m_padDownMs[i] < 300.0;
            if (tap && !m_padBackSeen[i] && mode == 0) {
                FNameRaw pn{};
                if (FindOwnPower(pawn, slots[i], &pn)) CombatSync::Get().CastOwnPower(pn, eb.FNameToString(pn), (std::string("pad ") + kBtn[i]).c_str());
                else if (m_padLogs++ < 40) Log(std::string("HotbarSync: pad ") + kBtn[i] + ": no power of " + eb.NameWithNumber(pawn) + " in that slot (" +
                                               (slots[i].Index ? eb.FNameToString(slots[i]) : std::string("none")) + ")");
            }
        }
        m_padWasDown[i] = down;
    }
}

void HotbarSync::OnSessionEnded() {
    Restore("session ended");
}

} // namespace ME3Coop
