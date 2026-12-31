#pragma once
// SyncActions: melee and sync kills (v0.8.0, roadmap stage 3 item 27).
//
// Melee: SFXGameModeDefault.TryMelee / TryHeavyMelee start custom action 58, 62, 64-71, 73, 75 or 78 on Shepard. A
// squadmate has only 133 (CustomActionClasses[133]: HenchmanMelee / HenchmanHeavyMelee, what its AI's DoMeleeAttack
// starts; 134 AI_Melee2 too): v0.18.8 (C2, WORKLIST_2026-10-22b) a client playing one starts 133 itself on its melee key,
// and the host plays 133/134 on its copy.
//
// (cover, storm and standing variants) through StartCustomActionWithSyncPartner, with the victim in
// BioPawn.SyncPawn. The client watches its squadmate for those actions and sends MeleeAction; the
// host plays the same action on its copy (BioPawn.StartCustomAction(action, victim)), so the hit and
// the animation happen in the host's game, and the client drops its own damage reports near the
// victim for a moment (the host's hit counts).
// Sync kills: when an enemy grabs a player's squadmate on the host (Brute charge, Banshee impale,
// Atlas grab), the copy runs an SFXCustomAction_SyncPawnPartner_* action. The host stops moving that
// copy from the player's transforms and sends SyncGrab (position, enemy) ten times a second; the
// player's game locks its input, shows a banner and moves its squadmate with the host's, until the
// action ends. The outcome (down or dead) arrives through the normal vitals. Game thread only.

#include <string>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class SyncActions {
public:
    static SyncActions& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    bool HostHolds(uint8_t slot) const { return slot < kMaxPlayers && m_hostGrab[slot].active; }
    bool ClientGrabbed() const { return m_clientGrabbed; }   // v0.21.270
    std::string LocalGrabBanner() const { return m_clientGrabbed ? m_clientGrabber : std::string(); }
    void ProbeSyncWatch();                         // syncwatch: log every custom action change on party pawns
    static bool IsMeleeAction(int action);         // Shepard's melee (58-78) or a squadmate's (133, 134); SquadManager too

private:
    SyncActions() = default;
    void ClientMeleeWatch();
    void ClientMeleePress(double now);             // C2: the melee key on a squadmate starts its own melee (133)
    void ClientGrabTick(double now);
    void HostGrabWatch(double now);
    void HandleMelee(uint8_t slot, const MeleeActionPacket& p);
    void HandleGrab(const SyncGrabPacket& p);
    UObject* CurrentAction(APawn* pawn);
    void SetClientGrabbed(bool on, const std::string& by);

    struct HostGrab { bool active = false; APawn* pawn = nullptr; APawn* enemy = nullptr; double nextSendMs = 0; };
    HostGrab m_hostGrab[kMaxPlayers];
    APawn* m_meleeWatchPawn = nullptr;
    int m_lastAction = 0;
    bool m_meleeKeyWasDown = false;
    double m_meleePressMs = 0;
    bool m_clientGrabbed = false;
    std::string m_clientGrabber;
    double m_lastGrabMsgMs = 0;
    uint64_t m_epoch = 0;
    bool m_syncWatch = false;
    int m_watchLast[kMaxPlayers + 8] = {};
};

} // namespace ME3Coop
