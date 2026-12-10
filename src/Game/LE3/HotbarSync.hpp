#pragma once
// HotbarSync (v0.17.0, user request 2026-10-17 / WORKLIST_2026-10-18 P6: "The power display in the upper left corner,
// can this be rebound to display the client's powers?").
// The PC hotbar (8 quick slots) belongs to SFXSFHandler_PCPowerWheel. Its slots are BioPlayerController.m_aHotKeyDefines
// [8] {nmPawn, nmPower}; the icons come from the wheel's m_aPowerIcons, which the native SetupPlayerPowers builds from
// the player's pawn and the henchmen. While a client controls a squadmate, the 8 defines are saved, the squadmate's
// usable powers are written into them (nmPawn 'Player': the squadmate is the PlayerController's pawn) and mapped with
// NewSetQuickSlotPower, the way SFXPawn_Player.AutoMapPC fills the bar. A slot press casts on our squadmate like the
// wheel, and CombatSync's PowerCastWatch sends it to the host as every client cast. The saved defines come back on
// hand-back, at the end of the session and before a new world. Clients can't save in a session, so the changed defines
// are never written to a save. Game thread only; not run in game yet.

#include <cstdint>
#include <string>

#include "EngineBridge.hpp"

namespace ME3Coop {

class HotbarSync {
    friend class RecipeSteps;   // v0.21.25: `wheel <power>` (FindPowerWheel)
public:
    static HotbarSync& Get();
    void Tick();                 // game thread
    void OnSessionEnded();

private:
    HotbarSync() = default;
    UObject* FindPowerWheel();
    bool Apply(APawn* pawn);
    void Restore(const char* why);

    struct Define { Sdk::FNameRaw nmPawn; Sdk::FNameRaw nmPower; };
    Define m_saved[8] = {};
    bool m_haveSaved = false;
    APawn* m_appliedFor = nullptr;
    UObject* m_appliedPc = nullptr;
    UObject* m_wheel = nullptr;
    int m_lastMode = -2;                          // v0.18.4 (S1.1): the game mode at the last tick
    uint64_t m_epoch = 0;
    double m_nextTryMs = 0;
    int m_failLogs = 0;
    // v0.18.109 (user decision D2, 10 Nov: "bind powers to buttons like in base game via controller based power wheel"):
    // the pad's three quick powers (BioPlayerInput.m_nmMappedPower/2/3). SFXGameModeDefault.TryUsePower casts only for an
    // SFXPawn_Player (SFXGame.txt #28557), so with a squadmate the pad's LB/RB taps and Y did nothing. While a client plays
    // a squadmate, Shepard's three slots are saved and the squadmate's first usable powers written in; a press casts the
    // slot's power through CombatSync::CastOwnPower (what Alt+1..4 do). A power the wheel maps to a button lands in the
    // same slots, so it is used from then on; each change is logged.
    Sdk::FNameRaw m_padSaved[3] = {};
    Sdk::FNameRaw m_padLast[3] = {};
    bool m_padHaveSaved = false;
    UObject* m_padInput = nullptr;
    double m_padDownMs[3] = {0, 0, 0};
    bool m_padBackSeen[3] = {false, false, false};
    bool m_padWasDown[3] = {false, false, false};
    int m_padLogs = 0;
    UObject* PadInput();
    void PadApply(APawn* pawn, const std::vector<Sdk::FNameRaw>& shown);
    void PadRestore();
    void PadTick(APawn* pawn);
    UObject* FindOwnPower(APawn* pawn, const Sdk::FNameRaw& slot, Sdk::FNameRaw* powerName);
};

} // namespace ME3Coop
