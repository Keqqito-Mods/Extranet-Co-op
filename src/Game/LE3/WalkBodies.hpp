#pragma once
// WalkBodies: Normandy walkaround bodies, phase 2 (v0.7.0, roadmap stage 2 item 18; plan ARCHITECTURE §5a).
//
// On the Normandy every player walks its own Shepard. Each game shows every *other* player as a body:
//   * a client's player: a copy of its claimed squadmate (stream BioH_<Name>_00_NC, Actor.Spawn an
//     SFXStuntActor with the level's squadmate as template, add the HMM exploration AnimSet and play
//     EX_Walk / EX_Run / EX_Idle on the stunt tree's MatineeAnim node by speed: BodyProbe runs 11-16);
//   * the host, or a client without a squadmate: a Shepard copy (Actor.Spawn of our Shepard's class
//     with its archetype, our appearance IDs and morph head, then UpdateAppearance). A copy because the
//     host's and client's saves are the same, so our Shepard looks like theirs.
// Bodies are moved from SquadManager's interpolated transforms (ApplyPuppetTransform), have no
// controller and no collision, and hide when their player is on another deck (height difference) or
// far away. While bodies are on, the client no longer spectates the host, sends its own Shepard's
// transform, and streaming/door sync from the host is off (each game streams around its own player).
// Game thread only.

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"
#include "Interpolation.hpp"

namespace ME3Coop {

class WalkBodies {
public:
    static std::string HubAreaHere();             // R4: the Citadel hub areas showing here ("" elsewhere)
    static bool IsBodyMap(const std::string& map); // v0.18.15: the Normandy or a Citadel hub (squadmates are stunt actors there)
    bool IsBody(const UObject* o) const { return IsOurBody(o); }   // v0.18.24: probes
    static WalkBodies& Get();
    void Tick();                                   // game thread, after SquadManager
    void ForgetOldWorld();                         // v0.21.64: PreTick: a new world took every actor we held
    void Initialize();                             // v0.18.68: the BodyAnim handler
    // v0.18.68 (X2): our own hub scene (a local matinee with our Shepard in a group, no conversation) plays on our walk body
    // (on by default; probe "scenemirror on|off")
    static void SetSceneMirror(bool on) { s_sceneMirror = on; }
    static bool SceneMirrorOn() { return s_sceneMirror; }
    void OnSessionEnded();

    // True while bodies are in use (session, setting on, on the Normandy, nobody in a mission).
    bool Active() const { return m_active; }
    // v0.21.251 (trial): the same in London's forward base, which stays a mission: scenes, events, levels and doors are the host's
    bool MissionWalk() const { return m_active && EngineBridge::Get().InMission(); }
    AActor* VisibleBodyFor(uint8_t slot) const;    // HUD: the body standing in for a slot, nullptr if none/hidden
    AActor* BodyActor(uint8_t slot) const { return slot < kMaxPlayers ? m_bodies[slot].actor : nullptr; }   // v0.18.69: probes ("body<n>")
    // v0.18.59 (X2 probe matswap): our own squadmate body, hidden or not (our scenes hide it and show Shepard), and a hold
    // that keeps it shown, unmoved, with our Shepard hidden while that matinee plays (the matinee drives it)
    AActor* OwnSquadBody() const;
    void HoldForScene(UObject* interp);
    // v0.18.63 (X2 probe meshas follow): while on, our body is shown and not driven by us (the probe places it and its
    // mesh copies our Shepard's bones), our Shepard hidden; height offset of a stunt body against a pawn's location
    void HoldFollow(bool on);
    float StuntZ() const { return m_stuntZ; }
    // v0.18.66 (X2 probe meshas mirror): our own body plays one sequence of our Shepard's at a time on its MatineeAnim node
    // (the set appended into slack or put over its last set, never an engine allocation); false + why when it can't.
    // MirrorOwnEnd puts its sets back and lets its walk/idle choose again.
    bool MirrorOwnAnim(UObject* set, Sdk::FNameRaw seq, float time, std::string& why);
    void MirrorOwnEnd();

    // Probes (BodyProbe commands).
    void ProbeStatus();                            // bodies
    void ProbeFeed(const std::string& args);       // bodyfeed <slot> [right back] | off: feed our Shepard as that slot (simulated session)
    void ProbeTune(const std::string& args);       // bodytune deck=<dz> far=<units> z=<stunt z> zs=<shepard z>
    void ProbeShepardCopy();                       // shepcopy: one Shepard copy next to us (single player, no session)

private:
    WalkBodies() = default;
    enum class Kind : uint8_t { None, Shepard, Squad };
    enum class State : uint8_t { Empty, Streaming, Ready, Failed };
    struct Body {
        Kind kind = Kind::None;
        uint8_t squad = 0;                         // SquadmateID when kind == Squad
        State state = State::Empty;
        AActor* actor = nullptr;
        UObject* level = nullptr;                  // streaming level we wait for
        double deadlineMs = 0, retryMs = 0;
        bool hidden = false;
        bool sceneHidden = false;                  // v0.18.2 (P6.4): hidden for a conversation or cutscene
        double hideSinceMs = 0, showSinceMs = 0;   // v0.11.0: the deck test must hold for a while (flicker)
        bool asShepard = false;                    // v0.8.0: a squadmate shown as a Shepard copy (no _NC level here)
        double bornMs = 0;                         // v0.13.0: Shepard copy spawn time (match its anims/face again later)
        bool matched = false;
        UObject* madeFrom = nullptr;               // v0.21.262 (E230-1): our Shepard and his look when the copy was made
        uint32_t madeLook = 0;
        double lookDiffersMs = 0;
        UObject* slotNode = nullptr;               // v0.14.0 (F2): Shepard copies play walk/run/idle on this AnimNodeSlot
        // Stunt-actor animation (kind == Squad).
        UObject* seqNode = nullptr;
        UObject* stuntBlend = nullptr;
        Sdk::FNameRaw walk{}, run{}, idle{};
        bool haveAnims = false, haveIdle = false;
        bool idleFrozen = false;        // v0.18.15 (L4.2): no EX_Idle (HMF_EX_Pistol): the idle is a stand-start's first frame, held
        int animState = -1;
        double selectCheckMs = 0;       // v0.18.22 (S8): the body's selection module is checked every 2 s
        // v0.18.66/68 (X2): a sequence on the MatineeAnim node instead of the walk (our scene, or another player's); the set
        // holding it put into the body's AnimSets (in slack, else over its last set) and put back afterwards
        UObject* mirSet = nullptr; UObject* mirReplaced = nullptr; bool mirAppended = false; Sdk::FNameRaw mirSeq{};
        bool animHold = false; double animRecvMs = 0; float animTime = 0, animRate = 1;   // another player's BodyAnim
        UObject* animSet = nullptr; Sdk::FNameRaw animSeq{}; std::string animKey; bool animFailLogged = false;
    };
    // v0.18.22 (WORKLIST_2026-10-27 S8: BananaBee's Citadel Kaidan body kept "Talk Kaidan" over the elevator panel): a
    // body is never selectable (no use, no outline), on every screen; returns true when it had to switch it off
    bool MakeUnselectable(AActor* actor);
    int m_selectLogs = 0;

    bool ComputeActive();
    bool MissionWalkOk();                          // v0.21.251
    double m_walkQuietMs = 0, m_walkFarSinceMs = 0;
    int m_walkLogs = 0;
    AActor* PackagedSquad(uint8_t squad);          // v0.21.251: the stand-in of BioH_<Name>_00_NC where the map has no such level
    // v0.18.1 (P5.3, user decision 2026-10-18): our own slot gets a body too (a client with a squadmate), driven by our
    // own Shepard, who is hidden while it shows (not during conversations and cutscenes).
    bool SampleFor(uint8_t slot, TransformSample& s) const;
    void SelfTick(double now);
    void ShowOwnShepard(bool show, const char* why);
    APawn* m_hiddenShepard = nullptr;              // our Shepard while we hid him (restored on every exit path)
    UObject* m_sceneHold = nullptr;                // v0.18.59: the matinee our own body plays (matswap)
    bool SceneHeld();
    bool m_followHold = false;                     // v0.18.63: meshas follow
    bool MirrorAnim(Body& b, UObject* set, Sdk::FNameRaw seq, float time, std::string& why);   // v0.18.68: any squad body
    void MirrorEnd(Body& b);
    // v0.18.68 (X2): our scene on our body
    static bool s_sceneMirror;
    bool SceneMirrorTick(Body& b, double now);
    void SceneMirrorEnd(Body& b, const char* why);
    void SendBodyAnim(bool playing, const std::string& set, const std::string& seq, float time, float rate);
    void OnBodyAnim(uint8_t fromSlot, const BodyAnimPacket& p);
    void RemoteAnimTick(uint8_t slot, Body& b, double now);
    bool m_smActive = false;
    UObject* m_smInterp = nullptr;
    APawn* m_smPawn = nullptr;
    UObject* m_smParts[4] = { nullptr, nullptr, nullptr, nullptr };
    bool m_smWasHidden[4] = { false, false, false, false };
    bool m_smOldUpdate = false;
    // v0.21.9 (B3, me3-qa 001384: the glass stood on the bar by Javik's hand, not in it): the drink's BioEvtSysTrackProp equips its
    // glass on the scene's Player (our hidden Shepard's right hand, BioD_CitHub_WardsFlux Drinking.InterpData_0 InterpGroup_10
    // BioEvtSysTrackProp_0, GlassShort02). A static mesh attached to our Shepard's body after the scene started goes on our body's
    // mesh at the same bone while the scene plays, and comes off it when the game drops it or the scene ends
    void MirrorProps(Body& b);
    void ReleaseProps();
    // v0.21.10 (B4, me3-qa 001387: on clients the host's Shepard copy stood still at the bar through the host's Flux drink): the host's
    // own Flux drink or dance (a WardsFlux Drinking/Dancing matinee with our Shepard in a group; never a hub scene clients watch,
    // v0.18.106) sends our Shepard's sequence as BodyAnim from slot 0; a client's Shepard-copy body plays it on its slot
    void HostSceneTick(double now);
    void HostSceneEnd(const char* why);
    void CopyAnimTick(uint8_t slot, Body& b, double now);
    bool m_hsActive = false;
    UObject* m_hsInterp = nullptr;
    APawn* m_hsPawn = nullptr;
    UObject* m_hsSeq = nullptr;
    double m_hsScanMs = 0, m_hsSendMs = 0;
    int m_hsLogs = 0, m_copyAnimLogs = 0;
    std::vector<UObject*> m_smStartAttach;      // our Shepard's attachments when the scene started
    struct MovedProp { UObject* comp; UObject* to; };
    std::vector<MovedProp> m_smProps;
    int m_propLogs = 0;
    double m_smScanMs = 0, m_smSendMs = 0, m_smLastTMs = 0;
    // v0.21.12 (17 Nov B3, QA 001492: EDI's second drink ended, the game's follow-up Drinking.SeqAct_Interp_2 took the body
    // 2.1 s later, and meanwhile our scene check showed our male Shepard and hid EDI): when our own hub scene left our body,
    // that body stays the one shown for up to kAfterSceneMs while a scene runs here without a conversation
    double m_smEndMs = 0;
    bool m_smGraceLogged = false;
    double m_selfSceneStartMs = 0;                 // v0.21.48: when a scene here started (our body hides 150 ms in)
    int m_rehideLogs = 0;                  // v0.21.13 (QA 001504)
    UObject* m_smSeqObj = nullptr;
    std::string m_smSetName, m_smSeqName, m_smWhy;
    float m_smLastT = 0, m_smRate = 1;
    int m_smLogs = 0, m_smReHides = 0;
    bool m_selfNoBodyLogged = false;
    bool m_femaleSetTried = false;                 // v0.18.2 (Y5): an explore package loaded once per world for HMF_EX_Pistol
    bool m_femaleSetFound = false;                 // v0.18.17 (M8): that load found it (so it may run again once the set is gone)
    // v0.18.15 (L12.3): host: Normandy doors opened (animation only) for the co-op players' bodies
    void BodyDoorsTick(double now, bool active);
    std::vector<UObject*> m_doorList;
    std::unordered_set<UObject*> m_bodyDoors;
    double m_doorNextMs = 0, m_doorScanMs = 0;
    uint64_t m_doorEpoch = 0;
    int m_doorLogs = 0;
    static constexpr float kBodyDoorUnits = 260.0f;
    static constexpr uint8_t kDoorClosed = 0;      // ESFXDoorState EDS_Closed
    void Want(uint8_t slot, Kind& kind, uint8_t& squad) const;
    void StartBody(uint8_t slot, Body& b, Kind kind, uint8_t squad);
    void FinishSquadBody(uint8_t slot, Body& b, AActor* src = nullptr);
    AActor* SpawnSquadCopy(const char* tag, const FVector& at, const FRotator& rot, AActor* src = nullptr);
    AActor* SpawnShepardCopy(const FVector& at, const FRotator& rot);
    void MatchShepardCopy(APawn* copy, const char* when);   // v0.13.0 (stage 9 §6): our AnimSets and face
    void SetupShepardSlotAnims(Body& b);           // v0.14.0 (stage 9 F2): the copy only turned in place
    void UpdateSlotAnim(Body& b, float speed);
    void SetupStuntAnims(Body& b);
    void FallBackIdle(Body& b, UObject* comp);      // v0.18.15 (L4.2): a held stand-start frame when its sets have no EX_Idle
    void UpdateStuntAnim(Body& b, float speed);
    void SetHidden(Body& b, bool hidden);
    void DestroyBody(Body& b, const char* why);
    void DestroyAll(const char* why);
    void DriveBody(uint8_t slot, Body& b, double now);
    void FeedTick(double now);
    bool IsOurBody(const UObject* o) const;

    Body m_bodies[kMaxPlayers];
    bool m_active = false;
    uint64_t m_epoch = 0;
    float m_deckDz = 350.0f;                       // a body more than this above/below us is on another deck
    double m_walkPlaceMs = 0;                      // v0.21.253: when to step off the host's spot (0 = no need)
    float m_farDist = 8000.0f;                     // or farther than this (another map, a stale position)
    float m_stuntZ = 0.0f, m_shepardZ = 0.0f;      // height offsets per body kind (tuning)
    // bodyfeed (single PC): our Shepard's movement becomes slot m_feedSlot's transforms.
    int m_feedSlot = -1;
    float m_feedRight = 120.0f, m_feedBack = 150.0f;
    uint32_t m_feedSeq = 0;
    bool m_feedHold = false;                       // bodyfeed hold: keep sending the last position
    TransformSample m_feedLast;
    AActor* m_probeCopy = nullptr;                 // shepcopy
};

} // namespace ME3Coop
