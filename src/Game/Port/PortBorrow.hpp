#pragma once
// v0.19.0 PortBorrow (ME1/ME2): the host's story borrows a squadmate a player controls (ME3's SquadStoryBorrow,
// v0.13.0-v0.18.0, on the PortGame interface).
//
// Why (ME3, Mars 2026-10-16): while a player controls a squadmate, the host's copy has its AI off and follows the
// client, and on the client the PlayerController possesses it, so a Kismet latent action that walks it to a mark
// (AI move-to actions, interaction points) never finishes and the story stalls.
// Host, in a mission, every 250 ms per claimed squadmate: a story use is (1) the pawn hidden by the story, (2) a latent
// Kismet action on the pawn or its controller (Actor.LatentActions), a matinee counting only while it plays the pawn,
// voice lines/banter/look-ats never, or (3) the host in a cutscene or conversation. A use seen for 0.5 s (1.5 s for
// (3)) lends the squadmate: its AI back on, its player's transforms ignored, StoryBorrow {slot, 1} to everyone and the
// pawn's transforms sent under that player's slot. It comes back when nothing needs it for 2 s outside a scene; outside
// a cutscene or conversation a lend ends 60 s after the last new use (then 30 s without lends); a scene or matinee that
// has the pawn counts as a use while it lasts (v0.19.8 E1). No take-back button since v0.19.8 (E3.1, as ME3 v0.18.7).
// Client: releases control, watches the host, its copy of the squadmate follows the host's copy (AI off) until it is
// given back, then takes control again.
// Hubs (v0.19.1, WORKLIST_2026-10-20 R3): in ME2's hubs a client plays the real squadmate standing there, so it is lent
// too, but only for a story use of it or a host conversation with it (owner, speaker or listener); control comes back
// where the client stood.
// Game thread only.

#include <cstdint>
#include <set>
#include <string>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

struct GameSnapshot;

class PortBorrow {
public:
    static PortBorrow& Get();
    void Initialize();
    void OnSessionEnded();
    void Tick();                                     // after PortSquad::Tick
    bool IsLent(uint8_t slot) const { return slot < kMaxPlayers && m_lend[slot].active; }   // host
    bool MineLent() const { return m_mineLent; }                                              // client
    void FillSnapshot(GameSnapshot& s) const;
    void ProbeLend(const std::string& args);         // host: `<slot> [seconds] [reason]` | `off`
    void ProbeStory();                               // what the story does with each squad member now
    void ProbeUsePress() { m_hostUseMs = EngineBridge::NowMs(); }   // `cooptest usepress`: as if the host pressed Use
    void ProbeInfo() const;

private:
    PortBorrow() = default;
    struct Lend {
        bool active = false;
        double blackMs = 0;         // v0.21.277: when the host's screen was last black since clearSinceMs (0 = not)
        double sinceMs = 0, clearSinceMs = 0, freshUseMs = 0, quietUntilMs = 0, forcedUntilMs = 0, candidateSinceMs = 0;
        std::string reason, candidate, lastUse;
        bool candidateScene = false;
        double downSinceMs = 0;   // v0.21.274 (F4382-1): down while lent, with the host in no scene, since then
        bool afterScene = false;  // v0.21.272: the last use was a scene or the talk itself, so the return needs no long wait
        double goneSinceMs = 0;   // v0.21.425 (ME1): lent, with no body to be found and the host in no scene, since then
        int32_t talkResRef = 0;   // v0.21.287: the host's hub talk this lend came from (0 none); kept until that talk ends
    };
    std::string StoryUseOf(APawn* pawn, bool withScene, bool* sceneOnly, bool detailed, std::string* ignored) const;
    bool HostInScene() const;
    bool HostSceneWith(APawn* pawn) const;           // R3: our conversation is with this pawn (owner, speaker, listener)
    void SetLend(uint8_t slot, bool on, const std::string& reason);
    void HostTick(double now);
    void SendLentTransforms(double now);
    void HandleStoryBorrow(const StoryBorrowPacket& p);
    void HandleTakeBack(uint8_t slot);

    // v0.21.272 (DECISIONS 27 Dec): host: a lent squadmate takes no damage, until its player's own position comes again after the return
    struct Guard { APawn* pawn = nullptr; bool on = false; double returnedMs = 0, controlMs = 0, retryMs = 0; };
    void GuardTick(double now);
    void GuardOff(uint8_t slot, const char* why);

    Lend m_lend[kMaxPlayers];
    Guard m_guard[kMaxPlayers];
    double m_returnedMs[kMaxPlayers] = {};           // v0.21.272: the last return after a scene (a new use soon after lends at once)
    int m_pauseLogs = 0;
    uint64_t m_epoch = 0;
    double m_nextCheckMs = 0, m_lentSendMs = 0;
    double m_hostUseMs = -1e9;                       // the host's last Use press (H1: "about to talk" needs one)
    bool m_hostUseDown = false;
    uint32_t m_seq = 0;
    std::set<std::string> m_logged;                  // story uses seen, once per world
    // client
    bool m_mineLent = false;
    std::string m_mineReason;
    mutable double m_watchedSceneMs = -1e12;         // v0.20.73: last time our own screen showed a scene during the lend (banner rule)
    mutable int m_bannerState = 0;                   // v0.20.73: 0 not lent, 1 hidden (a scene here), 2 shown; logged on change
    mutable int m_bannerLogs = 0;
};

} // namespace ME3Coop
