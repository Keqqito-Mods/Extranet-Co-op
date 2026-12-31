#include "WalkBodies.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "ClassScan.hpp"
#include "CutsceneWatch.hpp"
#include "KismetSync.hpp"
#include "SquadManager.hpp"
#include "WorldSync.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr double kStaleMs = 5000.0;          // no transform for this long: the player has no body
static constexpr double kStreamTimeoutMs = 10000.0;
static constexpr double kRetryMs = 20000.0;

static std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// v0.21.196 (me3-qa 004257: a new body took 90 ms of a frame beside the game's own package load): the loaded AnimSet whose name comes first
// in `names` (lower case), in one pass; it was one pass over all objects for each name.
// v0.21.261 (E219-1): sets of one name differ (a Cannibal's MY_DYN_HMM_EX_Pistol has no walk): only one that holds EX_Walk
static bool SetWalks(UObject* set) {
    EngineBridge& eb = EngineBridge::Get();
    auto& seqs = Field<TArray<UObject*>>(set, AnimSet_Sequences);
    for (int j = 0; seqs.Data && j < std::min(seqs.Count, 4096); ++j)
        if (seqs.Data[j] && Lower(eb.FNameToString(Field<FNameRaw>(seqs.Data[j], AnimSequence_SequenceName))) == "ex_walk") return true;
    return false;
}
static UObject* FindAnimSet(const std::vector<const char*>& names) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* setClass = eb.FindClass("AnimSet");
    TArray<UObject*>* objs = eb.GObjects();
    UObject* best = nullptr;
    size_t rank = names.size();
    ClassScan sets(setClass);
    for (int32_t i = 0; setClass && objs && objs->Data && i < objs->Count && rank > 0; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !sets.Is(o) || eb.IsPendingKill(o)) continue;
        const std::string name = Lower(eb.Name(o));
        for (size_t n = 0; n < rank; ++n) if (name == names[n]) { if (SetWalks(o)) { rank = n; best = o; } break; }
    }
    return best;
}

static bool IsNormandyMap(const std::string& map) { return Lower(map).rfind("biop_nor", 0) == 0; }
// v0.8.0 item 28: the Citadel hubs too (Citadel docks/wards hub, Presidium). Squadmate bodies there fall
// back to a Shepard copy when the squadmate's BioH_*_NC level isn't part of the map.
static bool IsHubMap(const std::string& map) {
    const std::string l = Lower(map);
    // v0.10.0: + the Citadel DLC apartment and party (BioP_CitApt).
    // v0.21.176 (me3-qa 004073: no body and no control for the client in the apartment): that DLC's hub is one map, BioP_CitHot; the
    // apartment (BioP_CitApt), the Strip and the arena are levels of it, so BioP_CitApt is never the map's name. In the arena's fights
    // Shepard is a combat pawn (SFXSeqAct_ToggleCombatPawn): InMission() is true then, and the bodies are off as in a mission
    return l.rfind("biop_cithub", 0) == 0 || l.rfind("biop_citprs", 0) == 0 || l.rfind("biop_citapt", 0) == 0 || l.rfind("biop_cithot", 0) == 0;
}

bool WalkBodies::IsBodyMap(const std::string& map) { return IsNormandyMap(map) || IsHubMap(map); }

// v0.18.15 (WORKLIST_2026-10-25 L12.3, o6: on the host's screen the co-op players' bodies walked through closed Normandy
// doors; docs/research/ME3_DUMP_FINDINGS_2026-10-25.md §10.7): Normandy doors are SFXDoors of the proximity type, opened by
// the native check for pawns, and the bodies on the host are stunt actors. A closed door next to a body plays its open
// animation here (SFXDoor.OpenDoor: animation, sound, collision channels only; SetDoorState would save the state and fire
// Kismet) and closes again when no body is near and the door's own state is still closed.
void WalkBodies::BodyDoorsTick(double now, bool active) {
    EngineBridge& eb = EngineBridge::Get();
    if (!active) {                                    // bodies off: every door we opened goes back
        for (UObject* d : m_bodyDoors)
            if (eb.IsLiveObject(d) && !eb.IsPendingKill(d) && Field<uint8_t>(d, Door_CurrentDoorState) == kDoorClosed) {
                Parms::DoorInstant c{ 0u, 0u };
                eb.Call(d, "CloseDoor", "SFXDoor", &c);
            }
        m_bodyDoors.clear();
        return;
    }
    if (now < m_doorNextMs) return;
    m_doorNextMs = now + 250.0;
    if (m_doorEpoch != eb.WorldEpoch() || now - m_doorScanMs > 5000.0) {
        if (m_doorEpoch != eb.WorldEpoch()) m_bodyDoors.clear();
        m_doorEpoch = eb.WorldEpoch();
        m_doorScanMs = now;
        m_doorList.clear();
        UClass* door = eb.FindClass("SFXDoor");
        TArray<UObject*>* objs = eb.GObjects();
        ClassScan doors(door);   // v0.21.196
        for (int32_t i = 0; door && objs && objs->Data && i < objs->Count && m_doorList.size() < 256; ++i) {
            UObject* o = objs->Data[i];
            if (o && doors.Is(o) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) m_doorList.push_back(o);
        }
    }
    std::vector<FVector> bodies;
    for (uint8_t s = 1; s < kMaxPlayers; ++s)
        if (AActor* a = VisibleBodyFor(s)) bodies.push_back(eb.Location(a));
    for (UObject* d : m_doorList) {
        if (!eb.IsLiveObject(d) || eb.IsPendingKill(d)) continue;
        const FVector at = eb.Location(static_cast<AActor*>(d));
        bool bodyNear = false;
        for (const FVector& b : bodies) bodyNear = bodyNear || ((b - at).Size2D() < kBodyDoorUnits && std::fabs(b.Z - at.Z) < 250.0f);
        const bool closed = Field<uint8_t>(d, Door_CurrentDoorState) == kDoorClosed;
        const bool ours = m_bodyDoors.count(d) != 0;
        if (bodyNear && closed && !ours) {
            Parms::DoorInstant o{ 0u, 0u };
            eb.Call(d, "OpenDoor", "SFXDoor", &o);
            m_bodyDoors.insert(d);
            if (m_doorLogs++ < 20) Log("WalkBodies: " + eb.NameWithNumber(d) + " opens here for a co-op player's body");
        } else if (ours && !bodyNear) {
            if (closed) { Parms::DoorInstant c{ 0u, 0u }; eb.Call(d, "CloseDoor", "SFXDoor", &c); }
            m_bodyDoors.erase(d);
        }
    }
}

// R4: the visible BioA_CitHub_* area levels here ("" off the Citadel hub). Global levels aren't areas.
std::string WalkBodies::HubAreaHere() {
    EngineBridge& eb = EngineBridge::Get();
    std::string map = eb.MapName();
    for (char& c : map) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    if (map != "biop_cithub" || !eb.WorldInfo()) return {};
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    std::string out;
    for (int i = 0; levels.Data && i < std::min(levels.Count, 256); ++i) {
        UObject* l = levels.Data[i];
        if (!l || !(Field<uint32_t>(l, LevelStreaming_Flags) & LevelStreaming_bIsVisible)) continue;
        const std::string name = eb.FNameToString(Field<FNameRaw>(l, LevelStreaming_PackageName));
        if (name.rfind("BioA_CitHub_", 0) != 0 || name.find("Global") != std::string::npos) continue;
        if (out.size() < 160) out += (out.empty() ? "" : ", ") + name.substr(12);
    }
    return out;
}

WalkBodies& WalkBodies::Get() {
    static WalkBodies instance;
    return instance;
}

bool WalkBodies::IsOurBody(const UObject* o) const {
    if (!o) return false;
    if (o == m_probeCopy) return true;
    for (const Body& b : m_bodies) if (b.actor == o) return true;
    return false;
}

AActor* WalkBodies::VisibleBodyFor(uint8_t slot) const {
    if (!m_active || slot >= kMaxPlayers) return nullptr;
    const Body& b = m_bodies[slot];
    return (b.state == State::Ready && !b.hidden) ? b.actor : nullptr;
}

// v0.21.251 (the user, 29 Dec: "Test giving them a squad mate."): London's forward base, where the game takes the squad away and Shepard is
// the hubs' pawn. Off while a scene or talk runs on either screen: the client then watches as since v0.21.242 (our Shepard is the host's copy).
bool WalkBodies::MissionWalkOk() {
    if (!GameState::Get().Settings().walkaroundHubs.load() || !SquadManager::SquadlessSection()) { m_walkQuietMs = m_walkFarSinceMs = 0; return false; }
    EngineBridge& eb = EngineBridge::Get();
    WorldSync& ws = WorldSync::Get();
    SquadManager& sm = SquadManager::Get();
    const bool client = NetManager::Get().IsClient();
    const double now = EngineBridge::NowMs();
    const int mode = eb.CurrentGameMode();
    const bool busy = mode == 7 || mode == 8 || mode == 10 || ws.LocalCinematic() || ws.LocalConversationRunning() || CutsceneWatch::LocalSceneRunning() ||
                      (client && (ws.HostInCinematic() || sm.ClientLent() || !sm.HostInMission() || !sm.HostSpecialSection().empty()));
    if (busy || m_walkQuietMs <= 0) m_walkQuietMs = now;
    if (busy || now - m_walkQuietMs < 1000.0) { m_walkFarSinceMs = 0; return false; }
    // the levels are the host's: a client far away or below them for 2 s watches for a second, which puts it beside him
    TransformSample h;
    APawn* me = eb.PlayerPawn();
    if (client && me && sm.RemoteSample(0, h)) {
        const FVector d = FVector(h.pos[0], h.pos[1], h.pos[2]) - eb.Location(me);
        const bool tooFar = std::sqrt(d.X * d.X + d.Y * d.Y) > 6000.0f || d.Z > 1500.0f;
        if (!tooFar) m_walkFarSinceMs = 0;
        else if (m_walkFarSinceMs <= 0) m_walkFarSinceMs = now;
        else if (now - m_walkFarSinceMs > 2000.0) {
            m_walkFarSinceMs = 0;
            m_walkQuietMs = now;
            if (m_walkLogs++ < 20) {
                char line[160];
                snprintf(line, sizeof(line), "WalkBodies: too far from the host in the forward base (%.0f, %.0f, %.0f units); back beside him", d.X, d.Y, d.Z);
                Log(line);
            }
            return false;
        }
    }
    return true;
}

bool WalkBodies::ComputeActive() {
    EngineBridge& eb = EngineBridge::Get();
    if (!GameState::Get().Settings().walkaroundBodies.load() || !NetManager::Get().IsActive()) return false;
    if (eb.InGame() && eb.WorldSettled() && eb.InMission()) return MissionWalkOk();   // v0.21.251
    if (!eb.InGame() || !eb.WorldSettled() || eb.InMission()) return false;
    if (SquadManager::Get().HostInMission()) return false;           // the client is following into a mission
    if (IsNormandyMap(eb.MapName())) return true;
    return GameState::Get().Settings().walkaroundHubs.load() && IsHubMap(eb.MapName());
}

// v0.21.259 (E591-2): the forward base's own squadmates are the story's; their player keeps its body beside them (from v0.21.253 it played them, and
// the host, where nothing moves squadmates while bodies walk, saw nobody)

void WalkBodies::Want(uint8_t slot, Kind& kind, uint8_t& squad) const {
    kind = Kind::None;
    squad = 0;
    SquadManager& sm = SquadManager::Get();
    if (slot == NetManager::Get().MySlot()) {        // v0.18.1 (P5.3): a client walks as its squadmate on its own screen too
        const SquadmateID mine = sm.ClaimOf(slot);
        if (NetManager::Get().IsClient() && GameState::Get().Settings().walkAsSquadmate.load() && GetSquadmateInfo(mine) &&
            !GetSquadmateInfo(mine)->temporary) { kind = Kind::Squad; squad = static_cast<uint8_t>(mine); }
        return;
    }
    if (sm.RemoteAgeMs(slot) > kStaleMs) return;
    const SquadmateID claim = slot == 0 ? SquadmateID::None : sm.ClaimOf(slot);
    if (GetSquadmateInfo(claim)) { kind = Kind::Squad; squad = static_cast<uint8_t>(claim); }
    else kind = Kind::Shepard;                       // the host, or a client without a squadmate
}

bool WalkBodies::SampleFor(uint8_t slot, TransformSample& s) const {
    if (slot != NetManager::Get().MySlot()) return SquadManager::Get().RemoteSample(slot, s);
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me) return false;
    const FVector l = eb.Location(me), v = eb.Velocity(me);
    s = TransformSample{};
    s.pos[0] = l.X; s.pos[1] = l.Y; s.pos[2] = l.Z;
    s.vel[0] = v.X; s.vel[1] = v.Y; s.vel[2] = v.Z;
    s.yaw = eb.Rotation(me).Yaw;
    return true;
}

void WalkBodies::ShowOwnShepard(bool show, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (show) {
        if (!m_hiddenShepard) return;
        if (eb.IsLiveObject(m_hiddenShepard) && !eb.IsPendingKill(m_hiddenShepard)) {
            Parms::SetHidden h{ 0 };
            eb.Call(m_hiddenShepard, "SetHidden", "Actor", &h);
        }
        Log(std::string("WalkBodies: our Shepard is visible again (") + why + ")");
        m_hiddenShepard = nullptr;
        return;
    }
    APawn* me = eb.PlayerPawn();
    if (!me) return;
    if (me == m_hiddenShepard) {
        // v0.21.13 (ME3 QA 001504, V2112-2: after EDI's drink our Shepard stood in her spot for good): a hub scene shows our Shepard
        // again by itself; v0.21.12's hold after the scene skipped the show-and-hide round trip that used to cover it, so a
        // Shepard we hid but that is shown now is hidden again
        if (Field<uint32_t>(me, Actor_Flags25C) & Actor_bHidden) return;
        Parms::SetHidden h{ 1 };
        eb.Call(me, "SetHidden", "Actor", &h);
        if (m_rehideLogs++ < 20) Log(std::string("WalkBodies: our Shepard was shown again by something else; hidden again (") + why + ")");
        return;
    }
    if (m_hiddenShepard) ShowOwnShepard(true, "another pawn");
    Parms::SetHidden h{ 1 };
    eb.Call(me, "SetHidden", "Actor", &h);
    m_hiddenShepard = me;
    Log(std::string("WalkBodies: our Shepard is hidden; you walk as your squadmate (") + why + ")");
}

// Our own body: shown, with Shepard hidden, except in conversations and cutscenes (they use the Shepard pawn).
AActor* WalkBodies::OwnSquadBody() const {
    const uint8_t me = NetManager::Get().MySlot();
    if (!m_active || me >= kMaxPlayers) return nullptr;
    const Body& b = m_bodies[me];
    return (b.kind == Kind::Squad && !b.asShepard && b.state == State::Ready) ? b.actor : nullptr;
}

void WalkBodies::HoldForScene(UObject* interp) {
    m_sceneHold = interp;
    Log("WalkBodies: our body plays " + EngineBridge::Get().FullPath(interp, 8) + "; shown, our Shepard hidden, not moved until it ends");
}

void WalkBodies::HoldFollow(bool on) {
    if (m_followHold == on) return;
    m_followHold = on;
    Log(std::string("WalkBodies: ") + (on ? "our body is held for meshas follow/mirror; shown, our Shepard hidden"
                                           : "meshas follow over; our body walks again"));
}

// v0.18.66 (X2, 000753: our Shepard wearing a squadmate's meshes leaves the bones his skeleton lacks unposed, the streaks):
// the body keeps its own mesh and skeleton, which plays HMM sequences already (it walks with them), and plays the sequence
// our Shepard plays. The set holding it goes into the body's AnimSets the way FinishSquadBody adds its walk set.
// v0.18.68: per body (ours for our own scene, another player's from its BodyAnim).
// v0.21.16 (ME3 people session 26 Nov, crash 2 at 22:34:40: MassEffect3.exe+0x76fc57 under MirrorEnd's UpdateAnimations, an
// AnimSet's Sequences read from freed memory): the game frees an AnimSet that only our body held (the female walk set our
// LoadPackage brought in is garbage collected once no body holds it, see FinishSquadBody), and every lookup over the body's
// sets (UpdateAnimations, AnimNodeSequence.SetAnim) then walks the freed set. A dead or empty entry leaves the body's sets
// before each of our calls that walks them; returns how many went.
static int DropDeadSets(EngineBridge& eb, UObject* comp) {
    if (!comp || !eb.IsLiveObject(comp)) return 0;
    auto& sets = Field<TArray<UObject*>>(comp, SkelComp_AnimSets);
    if (!sets.Data || sets.Count <= 0 || sets.Count > 256) return 0;
    int w = 0;
    for (int i = 0; i < sets.Count; ++i)
        if (!eb.IsPendingKill(sets.Data[i])) sets.Data[w++] = sets.Data[i];   // IsPendingKill: null, freed or pending kill
    const int dropped = sets.Count - w;
    sets.Count = w;
    if (dropped) Log("WalkBodies: " + std::to_string(dropped) + " freed anim set(s) taken out of a body's sets (" + eb.NameWithNumber(Field<UObject*>(comp, Object_Outer)) + ")");
    return dropped;
}
// v0.21.16: our set leaves wherever it sits (the game may have changed the array meanwhile); nothing else is put back, since
// MirrorAnim no longer takes a set out (a set held only in our own field was garbage collected under it: crash 2)
static void MirrorPutSetBack(EngineBridge& eb, UObject* comp, UObject*& set, UObject*& replaced, bool& appended) {
    if (!set) return;
    auto& sets = Field<TArray<UObject*>>(comp, SkelComp_AnimSets);
    for (int i = (sets.Data ? std::min(sets.Count, 256) : 0) - 1; i >= 0; --i) {
        if (sets.Data[i] != set) continue;
        for (int k = i; k + 1 < sets.Count; ++k) sets.Data[k] = sets.Data[k + 1];
        --sets.Count;
        break;
    }
    set = nullptr; replaced = nullptr; appended = false;
    // v0.21.46 (automation item 5): the v0.21.16 fix holds: with append-only scene sets nothing freed is left in a body's sets
    // when a mirrored scene ends (DropDeadSets is the safety net; a set it finds means something still frees one under us)
    const int dead = DropDeadSets(eb, comp);
    COOP_EXPECT_MSG(dead == 0, "V2116-2", std::to_string(dead) + " freed anim set(s) in " + eb.NameWithNumber(Field<UObject*>(comp, Object_Outer)) + "'s sets at a mirrored scene's end");
    eb.Call(comp, "UpdateAnimations", "SkeletalMeshComponent", nullptr);
}
bool WalkBodies::MirrorAnim(Body& b, UObject* set, Sdk::FNameRaw seq, float time, std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    if (b.kind != Kind::Squad || b.asShepard || b.state != State::Ready || !b.actor || !b.haveAnims || !b.seqNode) { why = "the body has no MatineeAnim node"; return false; }
    UObject* comp = Field<UObject*>(b.actor, StuntActor_BodyMesh);
    if (!comp || !set) { why = "no body mesh or set"; return false; }
    auto& sets = Field<TArray<UObject*>>(comp, SkelComp_AnimSets);
    bool have = false;
    for (int i = 0; sets.Data && i < sets.Count && !have; ++i) have = sets.Data[i] == set;
    if (!have) {
        MirrorPutSetBack(eb, comp, b.mirSet, b.mirReplaced, b.mirAppended);
        if (!sets.Data || sets.Count <= 0) { why = "the body has no AnimSets"; return false; }
        // v0.21.16 (crash 2): only into slack (FinishSquadBody keeps a slot free); never over another set, whose only
        // reference would then be our field
        if (sets.Count >= sets.Max) { why = "no free slot in the body's AnimSets"; return false; }
        sets.Data[sets.Count++] = set; b.mirAppended = true;
        b.mirSet = set;
        b.mirSeq = {};
        DropDeadSets(eb, comp);                        // v0.21.16
        eb.Call(comp, "UpdateAnimations", "SkeletalMeshComponent", nullptr);
    }
    if (b.mirSeq.Index != seq.Index || b.mirSeq.Number != seq.Number) {
        Parms::AnimSeqSetAnim sa{ seq };
        DropDeadSets(eb, comp);                        // v0.21.16: SetAnim walks every set
        eb.Call(b.seqNode, "SetAnim", "AnimNodeSequence", &sa);
        if (!Field<UObject*>(b.seqNode, AnimNodeSequence_AnimSeq)) { why = "SetAnim found no " + eb.FNameToString(seq) + " in the body's sets"; b.mirSeq = {}; return false; }
        Parms::AnimSeqPlayAnim pa{ 0u, 0.0f, time };            // held: the position is set every tick
        eb.Call(b.seqNode, "PlayAnim", "AnimNodeSequence", &pa);
        if (b.stuntBlend) { Parms::SetActiveChild ac{ 0, 0.15f }; eb.Call(b.stuntBlend, "SetActiveChild", "AnimNodeBlendList", &ac); }
        b.mirSeq = seq;
    }
    Parms::AnimSeqSetPosition sp{ time, 0u };
    eb.Call(b.seqNode, "SetPosition", "AnimNodeSequence", &sp);
    return true;
}
void WalkBodies::MirrorEnd(Body& b) {
    EngineBridge& eb = EngineBridge::Get();
    const bool stunt = b.kind == Kind::Squad && !b.asShepard;   // v0.21.10: a Shepard copy has no stunt mesh (its scene set stays added)
    UObject* comp = (stunt && b.actor && b.state == State::Ready && eb.IsLiveObject(b.actor)) ? Field<UObject*>(b.actor, StuntActor_BodyMesh) : nullptr;
    if (comp) MirrorPutSetBack(eb, comp, b.mirSet, b.mirReplaced, b.mirAppended);
    b.mirSet = b.mirReplaced = nullptr; b.mirAppended = false; b.mirSeq = {};
    b.animState = -1;                                // its walk/idle is picked again on the next drive
}
bool WalkBodies::MirrorOwnAnim(UObject* set, Sdk::FNameRaw seq, float time, std::string& why) {
    const uint8_t me = NetManager::Get().MySlot();
    if (me >= kMaxPlayers || !OwnSquadBody()) { why = "we have no squadmate walk body"; return false; }
    return MirrorAnim(m_bodies[me], set, seq, time, why);
}
void WalkBodies::MirrorOwnEnd() {
    const uint8_t me = NetManager::Get().MySlot();
    if (me < kMaxPlayers) MirrorEnd(m_bodies[me]);
}

// v0.18.68 (X2, user decision 4 Nov: "the clients own squadmate drink on all screens is optimal, but if it is not possible, the
// client drinking should not ask or take over the host"): 000760 showed the probe's way works (Javik leans on the bar and
// drinks in his own body). Our own hub scene: a local matinee that has our Shepard in a group, with no conversation running
// and no host scene watched here. While it plays, our Shepard's mesh parts are hidden (the scene shows its actors, so they are
// hidden again each tick), our body stands where the walkaround puts it and plays the sequence our Shepard plays most, and
// BodyAnim tells the other screens. The host never runs any of it.
bool WalkBodies::s_sceneMirror = true;

static UObject* PlayingInterpWith(EngineBridge& eb, UObject* actor) {
    UClass* interpCls = eb.FindClass("SeqAct_Interp");
    TArray<UObject*>* objs = eb.GObjects();
    ClassScan interps(interpCls);   // v0.21.196
    for (int32_t i = 0; interpCls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* op = objs->Data[i];
        if (!op || !interps.Is(op) || eb.IsPendingKill(op)) continue;
        if (!(Field<uint32_t>(op, Interp_Flags) & Interp_bIsPlaying)) continue;
        auto& groups = Field<TArray<UObject*>>(op, Interp_GroupInst);
        for (int k = 0; groups.Data && k < std::min(groups.Count, 64); ++k) {
            UObject* gi = groups.Data[k];
            if (gi && IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8) && Field<UObject*>(gi, InterpGroupInst_GroupActor) == actor) return op;
        }
    }
    return nullptr;
}

static UObject* OurPart(APawn* me, int i) {
    static const size_t kFields[4] = { Pawn_Mesh, BioPawn_HeadMesh, BioPawn_HairMesh, BioPawn_HeadGearMesh };
    return me ? Field<UObject*>(me, kFields[i]) : nullptr;
}

// v0.21.10: the sequence a pawn's mesh plays most in a scene, and the set of that mesh that lists it (a sequence's Outer is its
// BioAnimSetData). v0.18.102 (6 Nov session report problem 6, the Flux drink with no drinking): a scene's gesture track plays the pose
// (DP_LeanBar_HeadUp_Idle) under BioAnimNodeBlendPoseAndGestures' "Pose" child and the drink as a "Gesture_N" child layered over it
// (BioD_CitHub_WardsFlux Drinking.InterpData_0 BioEvtSysTrackGesture_2; the stunt tree BIOG_StuntActor_O.BioAnimNodeBlendPoseAndGestures_4:
// Pose, Gesture_N/RefPose_N pairs). The pose node always weighs the most, so while a gesture child is blended in, it wins.
static UObject* SceneSequenceOf(EngineBridge& eb, UObject* mesh, UObject*& set, bool& isGesture) {
    set = nullptr;
    isGesture = false;
    if (!mesh) return nullptr;
    UObject* best = nullptr; float bestW = 0.0f;
    auto& ticks = Field<TArray<uint8_t>>(mesh, SkelComp_AnimTickArray);
    for (int i = 0; ticks.Data && i < std::min(ticks.Count, 512); ++i) {
        const uint8_t* e = ticks.Data + static_cast<size_t>(i) * AnimTickEntry_Stride;
        UObject* node = *reinterpret_cast<UObject* const*>(e);
        const float w = *reinterpret_cast<const float*>(e + AnimTickEntry_TotalWeight);
        if (!node || w <= bestW || !eb.IsA(node, "AnimNodeSequence") || !Field<UObject*>(node, AnimNodeSequence_AnimSeq)) continue;
        best = node; bestW = w;
    }
    UObject* gesture = nullptr; float gestureW = 0.5f;
    for (int i = 0; ticks.Data && i < std::min(ticks.Count, 512); ++i) {
        const uint8_t* e = ticks.Data + static_cast<size_t>(i) * AnimTickEntry_Stride;
        UObject* node = *reinterpret_cast<UObject* const*>(e);
        if (!node || *reinterpret_cast<const float*>(e + AnimTickEntry_TotalWeight) <= 0.0f || !eb.IsA(node, "BioAnimNodeBlendPoseAndGestures")) continue;
        auto& kids = Field<TArray<uint8_t>>(node, AnimBlendBase_Children);
        for (int k = 1; kids.Data && k < std::min(kids.Count, 32); ++k) {
            const uint8_t* c = kids.Data + static_cast<size_t>(k) * AnimBlendChild_Stride;
            const float cw = *reinterpret_cast<const float*>(c + AnimBlendChild_Weight);
            UObject* anim = *reinterpret_cast<UObject* const*>(c + AnimBlendChild_Anim);
            if (cw <= gestureW || !anim || !eb.IsA(anim, "AnimNodeSequence") || !Field<UObject*>(anim, AnimNodeSequence_AnimSeq)) continue;
            if (eb.FNameToString(*reinterpret_cast<const Sdk::FNameRaw*>(c + AnimBlendChild_Name)).rfind("Gesture", 0) != 0) continue;
            gesture = anim; gestureW = cw;
        }
    }
    if (gesture) { best = gesture; isGesture = true; }
    UObject* seqObj = best ? Field<UObject*>(best, AnimNodeSequence_AnimSeq) : nullptr;
    if (seqObj) {
        auto& mine = Field<TArray<UObject*>>(mesh, SkelComp_AnimSets);
        for (int i = 0; mine.Data && i < std::min(mine.Count, 128) && !set; ++i) {
            UObject* s = mine.Data[i];
            if (!s || !eb.IsA(s, "AnimSet")) continue;
            auto& seqs = Field<TArray<UObject*>>(s, AnimSet_Sequences);
            for (int j = 0; seqs.Data && j < std::min(seqs.Count, 4096) && !set; ++j) if (seqs.Data[j] == seqObj) set = s;
        }
    }
    return best;
}

bool WalkBodies::SceneMirrorTick(Body& b, double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (m_smActive) {
        const bool playing = m_smInterp && eb.IsLiveObject(m_smInterp) && !eb.IsPendingKill(m_smInterp) &&
                             (Field<uint32_t>(m_smInterp, Interp_Flags) & Interp_bIsPlaying);
        if (!playing) { SceneMirrorEnd(b, "the scene is over"); return false; }
        if (!s_sceneMirror) { SceneMirrorEnd(b, "scenemirror off"); return false; }
        if (!me || me != m_smPawn) { SceneMirrorEnd(b, "our pawn changed"); return false; }
        if (WorldSync::Get().LocalConversationRunning()) { SceneMirrorEnd(b, "a conversation started"); return false; }
    } else {
        if (!s_sceneMirror || !me || !NetManager::Get().IsClient() || !m_active) return false;   // bodies on = a hub
        if (!CutsceneWatch::LocalSceneRunning() || WorldSync::Get().LocalConversationRunning() || CutsceneWatch::Get().HubSceneWatchedHere()) return false;
        // v0.18.108 (WORKLIST_2026-11-10 S4's log, 9 Nov 21:13:29: the Citadel arrival's ANIMCUTSCENE_promar_mars_escape_MB, a
        // story cutscene of our own game, played on Liara's body with our Shepard hidden): only our own local hub use (the
        // Flux drink or dance, KismetSync's group 1) plays on our body
        if (!KismetSync::Get().LocalHubUseRunning()) return false;
        if (now - m_smScanMs < 500.0) return false;
        m_smScanMs = now;
        UObject* interp = PlayingInterpWith(eb, me);
        if (!interp) return false;
        m_smActive = true; m_smInterp = interp; m_smPawn = me;
        m_smSeqObj = nullptr; m_smSetName.clear(); m_smSeqName.clear(); m_smWhy.clear();
        m_smLogs = 0; m_smReHides = 0; m_smSendMs = 0; m_smLastTMs = 0; m_smRate = 1;
        for (int i = 0; i < 4; ++i) {
            m_smParts[i] = OurPart(me, i);
            m_smWasHidden[i] = m_smParts[i] && (Field<uint32_t>(m_smParts[i], PrimComp_HiddenFlags) & PrimComp_bHidden) != 0;
        }
        m_smStartAttach.clear();                       // v0.21.9
        m_smProps.clear();
        if (UObject* mesh = m_smParts[0]) {
            auto& at = Field<TArray<uint8_t>>(mesh, SkelComp_Attachments);
            for (int i = 0; at.Data && i < std::min(at.Count, 64); ++i)
                m_smStartAttach.push_back(*reinterpret_cast<UObject* const*>(at.Data + static_cast<size_t>(i) * Attachment_Stride));
        }
        if (UObject* mesh = m_smParts[0]) {
            m_smOldUpdate = (Field<uint32_t>(mesh, SkelComp_UpdateFlags) & SkelComp_bUpdateSkelWhenNotRendered) != 0;
            Field<uint32_t>(mesh, SkelComp_UpdateFlags) |= SkelComp_bUpdateSkelWhenNotRendered;   // it animates while hidden
        }
        Log("WalkBodies: our hub scene " + eb.FullPath(interp, 8) + " plays on our body " + eb.NameWithNumber(b.actor) + "; our Shepard hidden");
    }
    // our Shepard stays hidden (the scene shows its actors)
    for (int i = 0; i < 4; ++i) {
        UObject* c = m_smParts[i];
        if (!c || !eb.IsLiveObject(c) || (Field<uint32_t>(c, PrimComp_HiddenFlags) & PrimComp_bHidden)) continue;
        Parms::SetHidden h{ 1u };
        eb.Call(c, "SetHidden", "PrimitiveComponent", &h);
        if (m_smReHides++ == 0) Log("WalkBodies: the scene showed our Shepard; his parts are hidden again (each tick while it plays)");
    }
    const FVector loc = eb.Location(me);
    const int yaw = Field<FRotatorRaw>(me, Actor_Rotation).Yaw;
    eb.ApplyPuppetTransform(reinterpret_cast<APawn*>(b.actor), FVector(loc.X, loc.Y, loc.Z + m_stuntZ), FRotator(0, yaw, 0), FVector(0, 0, 0));
    MirrorProps(b);                                    // v0.21.9 (B3): the scene's glass in our body's hand
    UObject* mesh = m_smParts[0];
    UObject* set = nullptr;
    bool gestureOn = false;
    UObject* best = SceneSequenceOf(eb, mesh, set, gestureOn);   // v0.21.10: shared with the host's own Flux scene
    UObject* seqObj = best ? Field<UObject*>(best, AnimNodeSequence_AnimSeq) : nullptr;
    std::string why;
    bool ok = false;
    const float t = best ? Field<float>(best, AnimNodeSequence_CurrentTime) : 0.0f;
    if (!best) why = "our Shepard plays no sequence";
    else if (!set) why = "no set of our Shepard's mesh lists it";
    else ok = MirrorAnim(b, set, Field<Sdk::FNameRaw>(best, AnimNodeSequence_AnimSeqName), t, why);
    const std::string seqName = best ? eb.FNameToString(Field<Sdk::FNameRaw>(best, AnimNodeSequence_AnimSeqName)) : std::string();
    const std::string setName = set ? std::string(eb.Name(set)) : std::string();
    const bool newSeq = seqObj != m_smSeqObj;
    if (newSeq || (!ok && why != m_smWhy)) {
        if (m_smLogs++ < 30)
            Log("WalkBodies: our scene: " + (best ? seqName + " (" + (setName.empty() ? std::string("no set") : setName) + ")" : std::string("no sequence")) +
                (ok ? (gestureOn ? " plays on our body (the scene's gesture over its pose)" : " plays on our body") : " NOT played: " + why));
        m_smWhy = ok ? std::string() : why;
    }
    // how fast the sequence runs (the receivers run it on between packets)
    if (newSeq) { m_smRate = 1.0f; m_smLastT = t; m_smLastTMs = now; }
    else if (now - m_smLastTMs >= 80.0) {
        const float r = static_cast<float>((t - m_smLastT) / ((now - m_smLastTMs) / 1000.0));
        if (std::isfinite(r) && r >= 0.0f && r <= 3.0f) m_smRate = r;
        m_smLastT = t; m_smLastTMs = now;
    }
    m_smSeqObj = seqObj;
    if (ok && (newSeq || now - m_smSendMs >= 100.0)) {
        m_smSendMs = now;
        m_smSetName = setName; m_smSeqName = seqName;
        SendBodyAnim(true, setName, seqName, t, m_smRate);
    }
    return true;
}

void WalkBodies::MirrorProps(Body& b) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* from = m_smParts[0];
    UObject* to = b.actor && eb.IsLiveObject(b.actor) ? Field<UObject*>(b.actor, StuntActor_BodyMesh) : nullptr;
    if (!from || !to || !eb.IsLiveObject(from) || !eb.IsLiveObject(to)) return;
    // the game dropped a prop we moved (its unequip detached it from our body): forgotten
    auto attachedTo = [&](UObject* mesh, UObject* comp) {
        auto& at = Field<TArray<uint8_t>>(mesh, SkelComp_Attachments);
        for (int i = 0; at.Data && i < std::min(at.Count, 64); ++i)
            if (*reinterpret_cast<UObject* const*>(at.Data + static_cast<size_t>(i) * Attachment_Stride) == comp) return true;
        return false;
    };
    for (size_t i = 0; i < m_smProps.size();) {
        const MovedProp& p = m_smProps[i];
        if (!eb.IsLiveObject(p.comp) || !eb.IsLiveObject(p.to) || !attachedTo(p.to, p.comp)) {
            if (m_propLogs++ < 20) Log("WalkBodies: the scene dropped its prop (it left our body's hand)");
            m_smProps.erase(m_smProps.begin() + static_cast<std::ptrdiff_t>(i));
        } else ++i;
    }
    // new static meshes on our Shepard's body since the scene started: the scene's props
    std::vector<Parms::SkelAttachComponent> move;
    auto& at = Field<TArray<uint8_t>>(from, SkelComp_Attachments);
    for (int i = 0; at.Data && i < std::min(at.Count, 64) && move.size() < 4; ++i) {
        const uint8_t* e = at.Data + static_cast<size_t>(i) * Attachment_Stride;
        UObject* comp = *reinterpret_cast<UObject* const*>(e);
        if (!comp || !eb.IsLiveObject(comp) || !eb.IsA(comp, "StaticMeshComponent")) continue;
        if (std::find(m_smStartAttach.begin(), m_smStartAttach.end(), comp) != m_smStartAttach.end()) continue;
        Parms::SkelAttachComponent a{};
        static_assert(offsetof(Parms::SkelAttachComponent, Scale) + 12 == Attachment_Stride && offsetof(Parms::SkelAttachComponent, BoneName) == Attachment_BoneName,
                      "AttachComponent parms = FAttachment");
        memcpy(&a, e, Attachment_Stride);
        move.push_back(a);
    }
    for (Parms::SkelAttachComponent& a : move) {
        UObject* comp = static_cast<UObject*>(a.Component);
        Parms::SkelDetachComponent d{ comp };
        const bool off = eb.Call(from, "DetachComponent", "SkeletalMeshComponent", &d);
        const bool on = off && eb.Call(to, "AttachComponent", "SkeletalMeshComponent", &a) && attachedTo(to, comp);
        if (on) m_smProps.push_back(MovedProp{ comp, to });
        else m_smStartAttach.push_back(comp);            // not tried again
        if (m_propLogs++ < 20) {
            UObject* sm = Field<UObject*>(comp, StaticMeshComp_StaticMesh);
            Log("WalkBodies: the scene's prop " + (sm ? eb.NameWithNumber(sm) : eb.NameWithNumber(comp)) + " on our Shepard's " +
                eb.FNameToString(a.BoneName) + (on ? " now in our body's hand (" + eb.NameWithNumber(b.actor) + ")" :
                off ? ": NOT attached to our body (left off)" : ": NOT detached from our Shepard (left there)"));
        }
    }
}

void WalkBodies::ReleaseProps() {
    EngineBridge& eb = EngineBridge::Get();
    int n = 0;
    for (const MovedProp& p : m_smProps) {
        if (!eb.IsLiveObject(p.comp) || !eb.IsLiveObject(p.to)) continue;
        Parms::SkelDetachComponent d{ p.comp };
        if (eb.Call(p.to, "DetachComponent", "SkeletalMeshComponent", &d)) ++n;   // a detached component leaves the scene
    }
    if (n && m_propLogs++ < 20) Log("WalkBodies: " + std::to_string(n) + " scene prop(s) taken off our body at the scene's end");
    m_smProps.clear();
    m_smStartAttach.clear();
}

void WalkBodies::SceneMirrorEnd(Body& b, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_smActive) return;
    m_smActive = false;
    ReleaseProps();                                    // v0.21.9
    MirrorEnd(b);
    for (int i = 0; i < 4; ++i) {
        UObject* c = m_smParts[i];
        if (c && eb.IsLiveObject(c) && !m_smWasHidden[i]) {
            Parms::SetHidden h{ 0u };
            eb.Call(c, "SetHidden", "PrimitiveComponent", &h);
        }
    }
    if (m_smParts[0] && eb.IsLiveObject(m_smParts[0]) && !m_smOldUpdate)
        Field<uint32_t>(m_smParts[0], SkelComp_UpdateFlags) &= ~SkelComp_bUpdateSkelWhenNotRendered;
    for (auto& p : m_smParts) p = nullptr;
    m_smInterp = nullptr; m_smPawn = nullptr; m_smSeqObj = nullptr;
    SendBodyAnim(false, std::string(), std::string(), 0.0f, 0.0f);
    m_smEndMs = EngineBridge::NowMs();                 // v0.21.12 (B3)
    m_smGraceLogged = false;
    Log(std::string("WalkBodies: our hub scene left our body (") + why + "); it walks again");
}

void WalkBodies::HostSceneTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    APawn* me = eb.PlayerPawn();
    if (m_hsActive) {
        const bool playing = m_hsInterp && eb.IsLiveObject(m_hsInterp) && !eb.IsPendingKill(m_hsInterp) &&
                             (Field<uint32_t>(m_hsInterp, Interp_Flags) & Interp_bIsPlaying);
        if (!playing) { HostSceneEnd("the scene is over"); return; }
        if (!me || me != m_hsPawn || !s_sceneMirror) { HostSceneEnd("our pawn changed, or scenemirror off"); return; }
        if (net.ConnectedClientCount() <= 0) { HostSceneEnd("no client"); return; }
    } else {
        if (!s_sceneMirror || !me || net.ConnectedClientCount() <= 0 || !CutsceneWatch::LocalSceneRunning() ||
            WorldSync::Get().LocalConversationRunning()) return;
        if (now - m_hsScanMs < 1000.0) return;          // a GObjects walk: once a second while our scene runs
        m_hsScanMs = now;
        UObject* interp = PlayingInterpWith(eb, me);
        if (!interp) return;
        const std::string path = Lower(eb.FullPath(interp, 12));
        if (path.find("wardsflux") == std::string::npos ||
            (path.find("main_sequence.drinking.") == std::string::npos && path.find("main_sequence.dancing.") == std::string::npos)) return;
        m_hsActive = true; m_hsInterp = interp; m_hsPawn = me; m_hsSeq = nullptr; m_hsSendMs = 0; m_hsLogs = 0;
        Log("WalkBodies: our own Flux scene " + eb.FullPath(interp, 8) + ": its animation goes to the clients (our Shepard's copy there plays it)");
    }
    UObject* mesh = Field<UObject*>(me, Pawn_Mesh);
    UObject* set = nullptr;
    bool gesture = false;
    UObject* best = mesh && eb.IsLiveObject(mesh) ? SceneSequenceOf(eb, mesh, set, gesture) : nullptr;
    UObject* seqObj = best ? Field<UObject*>(best, AnimNodeSequence_AnimSeq) : nullptr;
    const bool newSeq = seqObj != m_hsSeq;
    m_hsSeq = seqObj;
    if (!best || !set) {
        if (newSeq && m_hsLogs++ < 20) Log(std::string("WalkBodies: our scene: nothing sent (") + (best ? "no set of our mesh lists its sequence" : "our Shepard plays no sequence") + ")");
        return;
    }
    const std::string seqName = eb.FNameToString(Field<Sdk::FNameRaw>(best, AnimNodeSequence_AnimSeqName));
    const std::string setName = eb.Name(set);
    if (newSeq && m_hsLogs++ < 20) Log("WalkBodies: our scene sends " + seqName + " (" + setName + ")" + (gesture ? " (the gesture over its pose)" : ""));
    if (!newSeq && now - m_hsSendMs < 100.0) return;
    m_hsSendMs = now;
    BodyAnimPacket p{};
    p.playing = 1;
    p.playerIndex = 0;
    p.time = Field<float>(best, AnimNodeSequence_CurrentTime);
    p.rate = 1.0f;
    if (setName.size() < kBodyAnimName) CopyToField(p.setName, setName);
    if (seqName.size() < kBodyAnimName) CopyToField(p.seqName, seqName);
    net.Broadcast(CH_TRANSFORM, p, false);
}

void WalkBodies::HostSceneEnd(const char* why) {
    if (!m_hsActive) return;
    m_hsActive = false;
    m_hsInterp = nullptr; m_hsPawn = nullptr; m_hsSeq = nullptr;
    BodyAnimPacket p{};
    p.playing = 0;
    p.playerIndex = 0;
    NetManager::Get().Broadcast(CH_TRANSFORM, p, true);   // the end is reliable
    Log(std::string("WalkBodies: our own Flux scene is over for the clients (") + why + ")");
}

// v0.21.10 (B4): a Shepard-copy body (the host's, or a client's without a squadmate body) plays another player's scene sequence on its
// slot: the set goes in through BioPawn.AddAnimSet (as its walk set did), PlayCustomAnim starts it at the sender's time and rate
void WalkBodies::CopyAnimTick(uint8_t slot, Body& b, double now) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string who = slot == 0 ? std::string("the host") : "Player " + std::to_string(slot + 1);
    if (now - b.animRecvMs > 2000.0) {
        b.animHold = false; b.animKey.clear(); MirrorEnd(b);
        Log("WalkBodies: " + who + "'s body animation stopped coming; its Shepard copy walks again");
        return;
    }
    if (b.mirSeq.Index == b.animSeq.Index && b.mirSeq.Number == b.animSeq.Number) return;   // playing it already
    UObject* comp = Field<UObject*>(b.actor, Pawn_Mesh);
    if (!comp || !eb.IsLiveObject(comp) || !b.slotNode || !b.animSet) return;
    auto& sets = Field<TArray<UObject*>>(comp, SkelComp_AnimSets);
    bool have = false;
    for (int i = 0; sets.Data && i < std::min(sets.Count, 128) && !have; ++i) have = sets.Data[i] == b.animSet;
    if (!have) {
        Parms::AddAnimSet a{ b.animSet };
        eb.Call(b.actor, "AddAnimSet", "BioPawn", &a);
        eb.Call(comp, "UpdateAnimations", "SkeletalMeshComponent", nullptr);
    }
    const float t = b.animTime + static_cast<float>((now - b.animRecvMs) / 1000.0) * b.animRate;
    Parms::PlayCustomAnim p{ b.animSeq, std::max(0.1f, b.animRate), 0.2f, 0.2f, 0u, 1u, std::max(0.0f, t), 0.0f };
    eb.Call(b.slotNode, "PlayCustomAnim", "AnimNodeSlot", &p);
    b.mirSeq = b.animSeq;
    b.animState = -1;                                // its walk/idle is picked again when the scene ends
    if (m_copyAnimLogs++ < 30)
        Log("WalkBodies: " + who + "'s Shepard copy plays " + eb.FNameToString(b.animSeq) + (have ? std::string() : " (its set " + std::string(eb.Name(b.animSet)) + " added)") +
            (p.ReturnValue > 0.0f ? "" : ": PlayCustomAnim found no such sequence (NOT played)"));
}

void WalkBodies::SendBodyAnim(bool playing, const std::string& set, const std::string& seq, float time, float rate) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient()) return;
    BodyAnimPacket p{};
    p.playing = playing ? 1 : 0;
    p.playerIndex = net.MySlot();
    p.time = time;
    p.rate = rate;
    if (set.size() < kBodyAnimName) CopyToField(p.setName, set);
    if (seq.size() < kBodyAnimName) CopyToField(p.seqName, seq);
    net.SendToHost(CH_TRANSFORM, p, !playing);       // the end is reliable; the stream isn't
}

void WalkBodies::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::BodyAnim, [this](uint8_t slot, const uint8_t* d, size_t) {
        BodyAnimPacket p; memcpy(&p, d, sizeof(p));
        OnBodyAnim(slot, p);
    });
}

// The set holding a sequence of that name: the sender's set by name if it is loaded here, else any loaded set that lists it.
static UObject* FindSetFor(EngineBridge& eb, const std::string& setName, const std::string& seqName, Sdk::FNameRaw& seqOut) {
    UClass* setCls = eb.FindClass("AnimSet");
    TArray<UObject*>* objs = eb.GObjects();
    auto holds = [&](UObject* s) {
        auto& seqs = Field<TArray<UObject*>>(s, AnimSet_Sequences);
        for (int j = 0; seqs.Data && j < std::min(seqs.Count, 4096); ++j) {
            UObject* q = seqs.Data[j];
            if (q && eb.FNameToString(Field<Sdk::FNameRaw>(q, AnimSequence_SequenceName)) == seqName) { seqOut = Field<Sdk::FNameRaw>(q, AnimSequence_SequenceName); return true; }
        }
        return false;
    };
    ClassScan sets(setCls);   // v0.21.196
    for (int pass = 0; pass < 2; ++pass)
        for (int32_t i = 0; setCls && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !sets.Is(o) || eb.IsPendingKill(o)) continue;
            if (pass == 0 && eb.Name(o) != setName) continue;
            if (holds(o)) return o;
        }
    return nullptr;
}

void WalkBodies::OnBodyAnim(uint8_t fromSlot, const BodyAnimPacket& in) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    BodyAnimPacket p = in;
    if (!std::isfinite(p.time) || !std::isfinite(p.rate)) return;
    if (net.IsHost()) {
        if (fromSlot == 0 || fromSlot >= kMaxPlayers) return;
        p.playerIndex = fromSlot;                    // never trust the claimed slot
        net.Broadcast(CH_TRANSFORM, p, p.playing == 0, fromSlot);
    } else if (p.playerIndex >= kMaxPlayers || p.playerIndex == net.MySlot() || (p.playerIndex == 0 && fromSlot != 0)) {   // v0.21.10: the host's own
        return;
    }
    Body& b = m_bodies[p.playerIndex];
    const std::string who = "Player " + std::to_string(p.playerIndex + 1);
    if (!p.playing) {
        if (b.animHold) { MirrorEnd(b); b.animHold = false; b.animKey.clear(); Log("WalkBodies: " + who + "'s scene is over; its body walks again"); }
        return;
    }
    const bool shepCopy = (b.kind == Kind::Shepard || b.asShepard) && b.state == State::Ready && b.slotNode;   // v0.21.10 (B4)
    if (!shepCopy && (b.kind != Kind::Squad || b.asShepard || b.state != State::Ready || !b.haveAnims)) {
        if (!b.animFailLogged) { b.animFailLogged = true; Log("WalkBodies: " + who + "'s body animation not shown: its body here is no squadmate walk body"); }
        return;
    }
    const std::string set = SafeString(p.setName), seq = SafeString(p.seqName);
    const std::string key = set + "." + seq;
    if (key != b.animKey) {
        b.animKey = key;
        Sdk::FNameRaw name{};
        b.animSet = FindSetFor(eb, set, seq, name);
        b.animSeq = name;
        if (b.animSet) Log("WalkBodies: " + who + "'s body plays " + seq + " (" + eb.Name(b.animSet) + (eb.Name(b.animSet) == set ? "" : ", theirs is " + set) + ")");
        else Log("WalkBodies: " + who + "'s body can't play " + seq + ": no set loaded here lists it (theirs is " + set + ")");
    }
    b.animHold = b.animSet != nullptr;
    b.animRecvMs = EngineBridge::NowMs();
    b.animTime = p.time;
    b.animRate = std::max(0.0f, std::min(3.0f, p.rate));
}

void WalkBodies::RemoteAnimTick(uint8_t slot, Body& b, double now) {
    if (now - b.animRecvMs > 2000.0) {               // no packet for 2 s: the scene's end was lost, or they left
        MirrorEnd(b); b.animHold = false; b.animKey.clear();
        Log("WalkBodies: Player " + std::to_string(slot + 1) + "'s body animation stopped coming; it walks again");
        return;
    }
    const float t = b.animTime + static_cast<float>((now - b.animRecvMs) / 1000.0) * b.animRate;
    std::string why;
    if (!MirrorAnim(b, b.animSet, b.animSeq, t, why) && !b.animFailLogged) {
        b.animFailLogged = true;
        Log("WalkBodies: Player " + std::to_string(slot + 1) + "'s body animation not played: " + why);
    }
}

// v0.18.59: true while the held matinee still plays (cleared, with a line, when it ends or goes away)
bool WalkBodies::SceneHeld() {
    if (!m_sceneHold) return false;
    EngineBridge& eb = EngineBridge::Get();
    const bool playing = eb.IsLiveObject(m_sceneHold) && !eb.IsPendingKill(m_sceneHold) && eb.IsA(m_sceneHold, "SeqAct_Interp") &&
                         (Field<uint32_t>(m_sceneHold, Interp_Flags) & Interp_bIsPlaying);
    if (playing && OwnSquadBody()) return true;
    Log("WalkBodies: our body's scene is over; back on our Shepard");
    m_sceneHold = nullptr;
    return false;
}

void WalkBodies::SelfTick(double now) {
    const uint8_t me = NetManager::Get().MySlot();
    Body& b = m_bodies[me];
    const bool ready = m_active && b.kind == Kind::Squad && !b.asShepard && b.state == State::Ready && b.actor;
    if (ready && SceneMirrorTick(b, now)) {          // v0.18.68 (X2): our own hub scene plays on our body
        if (b.hidden) SetHidden(b, false);
        return;
    }
    if (!ready && m_smActive) SceneMirrorEnd(b, "our body went away");
    if (ready && (m_followHold || SceneHeld())) {    // v0.18.59 (matswap): the matinee plays on our body, not our Shepard; v0.18.63: follow
        if (b.hidden) SetHidden(b, false);
        ShowOwnShepard(false, "our body plays the scene");
        return;
    }
    // Our own game's scene (LocalCinematic is the host's poll): cinematic mode, a conversation here, or the camera on
    // something else (a matinee camera).
    const bool scene = CutsceneWatch::LocalSceneRunning();   // v0.18.2: shared with the hub scenes
    // v0.21.12 (B3): right after our own hub scene left our body, a scene still running here (a follow-up shot, the camera still
    // on the scene's) keeps our body shown; a conversation uses the Shepard pawn and takes it back at once
    constexpr double kAfterSceneMs = 4000.0;
    const bool grace = ready && scene && m_smEndMs > 0 && now - m_smEndMs < kAfterSceneMs && !WorldSync::Get().LocalConversationRunning();
    if (grace && !m_smGraceLogged) {
        m_smGraceLogged = true;
        Log("WalkBodies: our hub scene just ended and a scene still runs here (no conversation): our body stays shown for up to 4 s");
    }
    // v0.21.48 (me3-qa 002082: our own Kaidan body hidden for one frame (23 ms) as our local drink use started, before the scene
    // mirror took it): a scene here hides our body only once it has run 150 ms; the mirror takes over within that
    if (!scene) m_selfSceneStartMs = 0;
    else if (m_selfSceneStartMs <= 0) m_selfSceneStartMs = now;
    if (ready && scene && !grace && !b.hidden && now - m_selfSceneStartMs < 150.0) return;
    // v0.21.52 (me3-qa 002150): watching the host's hub scene with no scene or conversation of our own, our body stood in the shot
    // (Garrus where the host sees Liara); the host hides it in its scene too. Our Shepard stays hidden: the host's copy plays Shepard.
    if (ready && !scene && NetManager::Get().IsClient() && CutsceneWatch::Get().HubWatching()) {
        if (!b.hidden) {
            SetHidden(b, true);
            Log("WalkBodies: our body hidden while we watch the host's hub scene");
        }
        ShowOwnShepard(false, "watching the host's hub scene");
        return;
    }
    if (ready && (!scene || grace)) {
        if (b.hidden) SetHidden(b, false);
        ShowOwnShepard(false, "walkaround");
    } else {
        if (ready && !b.hidden) SetHidden(b, true);
        ShowOwnShepard(true, !m_active ? "walkaround off" : scene ? "a conversation or cutscene" : "no body");
    }
}

void WalkBodies::OnSessionEnded() {
    if (m_smActive && NetManager::Get().MySlot() < kMaxPlayers) SceneMirrorEnd(m_bodies[NetManager::Get().MySlot()], "session ended");
    HostSceneEnd("session ended");                     // v0.21.10
    m_sceneHold = nullptr;
    m_followHold = false;
    ShowOwnShepard(true, "session ended");
    DestroyAll("session ended");
    m_active = false;
    m_feedSlot = -1;
}

// v0.21.64 (me3-qa 002452, R2452-1: a crash reading the old world's body in the first tick of a new world): from PreTick, before
// the packet handlers, the queued tasks and the modules that tick before this one (the probes) can ask for a body
void WalkBodies::ForgetOldWorld() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) {               // a new world destroyed every actor we held
        m_epoch = eb.WorldEpoch();
        m_followHold = false;                        // v0.18.63
        m_smActive = false; m_smInterp = nullptr; m_smPawn = nullptr; m_smSeqObj = nullptr;   // v0.18.68: the old world's actors are gone
        for (auto& prt : m_smParts) prt = nullptr;
        if (m_hsActive) HostSceneEnd("a new world");      // v0.21.10
        for (Body& b : m_bodies) b = Body{};
        m_probeCopy = nullptr;
        m_active = false;
        m_hiddenShepard = nullptr;                   // v0.18.1: the old world's pawn is gone
        m_selfNoBodyLogged = false;
        m_femaleSetTried = false;                    // v0.18.2: the loaded set may have gone with the world
        m_femaleSetFound = false;
    }
}

static uint32_t LookOfShepard(APawn* me);          // v0.21.262

void WalkBodies::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    ForgetOldWorld();
    const bool active = ComputeActive();
    if (active != m_active) {
        m_active = active;
        // v0.18.2 (Cowork Y5): the hub decision of 2026-10-18 (co-op players are their squadmate on their own screen too).
        const bool asSquad = NetManager::Get().IsClient() && GameState::Get().Settings().walkAsSquadmate.load();
        Log(std::string("WalkBodies: ") + (active ? "on (" + eb.MapName() + (asSquad ? "; co-op players walk as their squadmate, on every screen; "
                                                                                       "Shepard without a squadmate)"
                                                                                     : "; the host walks Shepard, co-op players show as their squadmate)")
                                                   : std::string("off")));
        if (!active) { ShowOwnShepard(true, "walkaround off"); DestroyAll("bodies off"); }
        m_walkPlaceMs = active && MissionWalk() && NetManager::Get().IsClient() ? now + 500.0 : 0;   // v0.21.253
    }
    FeedTick(now);
    if (!m_active) { if (m_hiddenShepard) ShowOwnShepard(true, "walkaround off"); BodyDoorsTick(now, false); return; }
    if (m_walkPlaceMs > 0 && now >= m_walkPlaceMs) {   // v0.21.253 (E195-1): we watched from inside the host's Shepard
        m_walkPlaceMs = 0;
        TransformSample h;
        APawn* me = eb.PlayerPawn();
        if (me && SquadManager::Get().RemoteSample(0, h)) {
            const FVector at(h.pos[0], h.pos[1], h.pos[2]);
            if ((eb.Location(me) - at).Size() < 100.0f) {
                std::string how;
                const bool ok = SquadManager::Get().PutBeside(me, at, h.yaw, how);
                Log(std::string("WalkBodies: we stood on the host's spot; beside him now: ") + (ok ? "" : "NO, ") + how);
            }
        }
    }
    if (NetManager::Get().IsHost() && !MissionWalk()) BodyDoorsTick(now, true);   // v0.18.15 (L12.3); v0.21.251: never London's story doors
    if (NetManager::Get().IsHost()) HostSceneTick(now);         // v0.21.10 (B4)
    else if (m_hsActive) HostSceneEnd("no longer the host");

    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        Body& b = m_bodies[slot];
        Kind kind; uint8_t squad;
        Want(slot, kind, squad);
        if (b.kind != kind || b.squad != squad) {
            if (b.actor || b.state != State::Empty) DestroyBody(b, kind == Kind::None ? "player gone" : "player changed squadmate");
            b = Body{};
            if (kind != Kind::None) StartBody(slot, b, kind, squad);
            continue;
        }
        switch (b.state) {
        case State::Streaming: {
            const bool loaded = Field<UObject*>(b.level, LevelStreaming_LoadedLevel) != nullptr;
            const bool visible = (Field<uint32_t>(b.level, LevelStreaming_Flags) & LevelStreaming_bIsVisible) != 0;
            if (loaded && visible) FinishSquadBody(slot, b);
            else if (now > b.deadlineMs) {
                b.state = State::Failed;
                b.retryMs = now + kRetryMs;
                Log("WalkBodies: Player " + std::to_string(slot + 1) + "'s squadmate level did not load within 10 s; retrying in 20 s");
            }
            break;
        }
        case State::Failed:
            if (now >= b.retryMs) { const Kind k = b.kind; const uint8_t q = b.squad; b = Body{}; StartBody(slot, b, k, q); }
            break;
        case State::Ready:
            if (!b.actor || eb.IsPendingKill(b.actor)) {
                Log("WalkBodies: Player " + std::to_string(slot + 1) + "'s body was destroyed by the game; making a new one");
                b = Body{};
            } else if (b.kind == Kind::Shepard || b.asShepard) {
                APawn* me = eb.PlayerPawn();
                const uint32_t look = LookOfShepard(me);
                if (look && !b.madeFrom) { b.madeFrom = me; b.madeLook = look; }   // the tick after it was made
                if (!look || (b.madeFrom == me && b.madeLook == look)) b.lookDiffersMs = 0;
                else if (b.lookDiffersMs <= 0) b.lookDiffersMs = now;
                else if (now - b.lookDiffersMs > 1000.0) {
                    Log("WalkBodies: Player " + std::to_string(slot + 1) + "'s Shepard copy is made again: our Shepard " +
                        (b.madeFrom != me ? "is another pawn now, " + eb.NameWithNumber(me) : std::string("looks different now")));
                    DestroyBody(b, "Shepard's look changed");
                    b = Body{};
                    break;
                }
                DriveBody(slot, b, now);
            } else {
                DriveBody(slot, b, now);
            }
            break;
        default: break;
        }
    }
    SelfTick(now);                                   // v0.18.1 (P5.3)
}

// v0.21.262 (E230-1): what SpawnShepardCopy copies from our Shepard, as one number; 0 when our pawn is no Shepard
static uint32_t LookOfShepard(APawn* me) {
    EngineBridge& eb = EngineBridge::Get();
    if (!me || !eb.IsLiveObject(me) || eb.IsPendingKill(me) || !eb.IsA(me, "SFXPawn_Player")) return 0;
    uint32_t h = 2166136261u;
    auto add = [&](uint32_t v) { h = (h ^ v) * 16777619u; };
    for (int i = 0; i < SFXPawnPlayer_AppearanceIDCount; ++i) add(Field<uint32_t>(me, SFXPawnPlayer_AppearanceIDs + 4 * static_cast<size_t>(i)));
    add(Field<uint32_t>(me, SFXPawnPlayer_Flags1560) & SFXPawnPlayer_bUseCasualAppearance);
    add(Field<uint8_t>(me, SFXPawnPlayer_CombatAppearance));
    add(Field<uint8_t>(me, SFXPawnParty_ForcedHelmetState));   // v0.21.263 (E235-1)
    return h ? h : 1u;
}

void WalkBodies::StartBody(uint8_t slot, Body& b, Kind kind, uint8_t squad) {
    EngineBridge& eb = EngineBridge::Get();
    b.kind = kind;
    b.squad = squad;
    const std::string who = "Player " + std::to_string(slot + 1);
    if (kind == Kind::Shepard) {
        TransformSample s;
        FVector at = eb.Location(eb.PlayerPawn());
        FRotator rot;
        if (SampleFor(slot, s)) { at = FVector(s.pos[0], s.pos[1], s.pos[2]); rot = FRotator(0, s.yaw, 0); }
        b.actor = SpawnShepardCopy(at, rot);
        b.bornMs = EngineBridge::NowMs();
        b.state = b.actor ? State::Ready : State::Failed;
        b.retryMs = EngineBridge::NowMs() + kRetryMs;
        Log("WalkBodies: " + who + ": Shepard copy " + (b.actor ? eb.NameWithNumber(b.actor) : std::string("FAILED (retrying in 20 s)")));
        return;
    }
    const SquadmateInfo* info = GetSquadmateInfo(static_cast<SquadmateID>(squad));
    const std::string level = Lower(std::string(info->package) + "_00_nc");
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    b.level = nullptr;
    for (int i = 0; levels.Data && i < std::min(levels.Count, 4096); ++i) {
        UObject* lvl = levels.Data[i];
        if (lvl && Lower(eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName))) == level) { b.level = lvl; break; }
    }
    if (!b.level && MissionWalk()) {                 // v0.21.251: London's map has no NC levels
        if (AActor* src = PackagedSquad(squad)) { FinishSquadBody(slot, b, src); return; }
    }
    if (!b.level && slot == NetManager::Get().MySlot()) {
        // v0.18.1 (P5.3): no copy of our squadmate on this map (the others see us as Shepard here too): we stay Shepard.
        b.state = State::Failed;
        b.retryMs = EngineBridge::NowMs() + 1e12;
        if (!m_selfNoBodyLogged) { m_selfNoBodyLogged = true; Log("WalkBodies: no " + level + " on this map; you stay Shepard here (as the others see you)"); }
        return;
    }
    if (!b.level) {
        // v0.8.0 item 28: hubs other than the Normandy don't carry the squadmates' _NC levels; show the
        // player as a Shepard copy there instead of retrying forever.
        TransformSample s;
        FVector at = eb.Location(eb.PlayerPawn());
        FRotator rot;
        if (SampleFor(slot, s)) { at = FVector(s.pos[0], s.pos[1], s.pos[2]); rot = FRotator(0, s.yaw, 0); }
        b.actor = SpawnShepardCopy(at, rot);
        b.bornMs = EngineBridge::NowMs();
        b.asShepard = true;
        b.state = b.actor ? State::Ready : State::Failed;
        b.retryMs = EngineBridge::NowMs() + kRetryMs;
        Log("WalkBodies: " + who + ": no " + level + " on this map; Shepard copy instead (" +
            (b.actor ? eb.NameWithNumber(b.actor) : std::string("FAILED, retrying in 20 s")) + ")");
        return;
    }
    const bool loaded = Field<UObject*>(b.level, LevelStreaming_LoadedLevel) != nullptr;
    const bool visible = (Field<uint32_t>(b.level, LevelStreaming_Flags) & LevelStreaming_bIsVisible) != 0;
    if (loaded && visible) { FinishSquadBody(slot, b); return; }
    Parms::LevelStreamingStatusChanged p{ b.level, 1u, 1u, 0u };
    eb.Call(eb.PC(), "LevelStreamingStatusChanged", "PlayerController", &p);
    b.state = State::Streaming;
    b.deadlineMs = EngineBridge::NowMs() + kStreamTimeoutMs;
    Log("WalkBodies: " + who + ": streaming " + level + " in for " + info->name + "'s body");
}

// v0.21.251: the package's own stunt actor, loaded but in no world: only its class and archetype are used (SpawnSquadCopy), in this same tick
AActor* WalkBodies::PackagedSquad(uint8_t squad) {
    EngineBridge& eb = EngineBridge::Get();
    const SquadmateInfo* info = GetSquadmateInfo(static_cast<SquadmateID>(squad));
    UClass* stunt = eb.FindClass("SFXStuntActor");
    UClass* gameClass = eb.FindClass("SFXGame");
    TArray<UObject*>* objs = eb.GObjects();
    if (!info || !objs || !stunt || !gameClass) return nullptr;
    std::string pkg = std::string(info->package) + "_00_NC";
    const std::string want = Lower(pkg) + ".", tag = Lower(info->tags[0]);
    auto find = [&]() -> AActor* {
        ClassScan stunts(stunt);
        for (int32_t i = 0; i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !stunts.Is(o) || eb.IsPendingKill(o) || IsOurBody(o)) continue;
            if (Lower(eb.FNameToString(eb.TagOf(static_cast<AActor*>(o)))) != tag) continue;
            UObject* arch = Field<UObject*>(o, Object_ObjectArchetype);
            if (!arch || strncmp(eb.Name(arch), "Default__", 9) == 0) continue;
            if (Lower(eb.FullPath(o, 12)).rfind(want, 0) == 0) return static_cast<AActor*>(o);
        }
        return nullptr;
    };
    AActor* found = find();
    if (found) return found;
    UObject* game = nullptr;                         // static native: any SFXGame object will do
    ClassScan games(gameClass);
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !games.Is(o) || eb.IsPendingKill(o)) continue;
        game = o;
        if (strncmp(eb.Name(o), "Default__", 9) != 0) break;
    }
    std::wstring w(pkg.begin(), pkg.end());
    std::vector<wchar_t> buf(w.begin(), w.end());
    buf.push_back(0);
    Parms::LoadPackageParms p{ { buf.data(), static_cast<int32_t>(buf.size()), static_cast<int32_t>(buf.size()) } };
    const double t0 = EngineBridge::NowMs();
    const bool called = game && eb.Call(game, "LoadPackage", "SFXGame", &p);
    found = find();
    Log("WalkBodies: SFXGame.LoadPackage(" + pkg + ") for " + info->name + "'s body (" + std::to_string(static_cast<int>(EngineBridge::NowMs() - t0)) + " ms): " +
        (!called ? "call FAILED" : found ? eb.FullPath(found, 8) + ", archetype " + eb.FullPath(Field<UObject*>(found, Object_ObjectArchetype), 8)
                                         : "no stand-in tagged " + tag + " in it"));
    return found;
}

void WalkBodies::FinishSquadBody(uint8_t slot, Body& b, AActor* src) {
    EngineBridge& eb = EngineBridge::Get();
    const SquadmateInfo* info = GetSquadmateInfo(static_cast<SquadmateID>(b.squad));
    TransformSample s;
    FVector at = eb.Location(eb.PlayerPawn());
    FRotator rot;
    if (SampleFor(slot, s)) { at = FVector(s.pos[0], s.pos[1], s.pos[2] + m_stuntZ); rot = FRotator(0, s.yaw, 0); }
    b.actor = SpawnSquadCopy(info->tags[0], at, rot, src);
    if (!b.actor) {
        b.state = State::Failed;
        b.retryMs = EngineBridge::NowMs() + kRetryMs;
        Log("WalkBodies: Player " + std::to_string(slot + 1) + ": could not copy " + info->tags[0] + "; retrying in 20 s");
        return;
    }
    SetupStuntAnims(b);
    b.state = State::Ready;
    const bool unsel = MakeUnselectable(b.actor);    // v0.18.22 (S8)
    Log("WalkBodies: Player " + std::to_string(slot + 1) + ": " + info->name + " body " + eb.NameWithNumber(b.actor) +
        (b.haveAnims ? " (walk/run/idle)" : " (NO walk animation)") + (unsel ? "; not selectable (its Talk/use is off)" : "; no selection module on"));
}

// Copy of the level's own stunt actor (template = its archetype); the original stays for the game's scenes.
AActor* WalkBodies::SpawnSquadCopy(const char* tag, const FVector& at, const FRotator& rot, AActor* src) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* actorClass = eb.FindClass("Actor");
    TArray<UObject*>* objs = eb.GObjects();
    if (!actorClass || !objs) return nullptr;
    const std::string want = Lower(tag);
    ClassScan actors(actorClass);   // v0.21.196
    for (int32_t i = 0; i < objs->Count && !src; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !actors.Is(o) || eb.IsPendingKill(o) || IsOurBody(o)) continue;
        if (strncmp(eb.Name(o), "Default__", 9) == 0 || Field<UObject*>(o, Actor_WorldInfo) == nullptr) continue;
        if (Lower(eb.FNameToString(eb.TagOf(static_cast<AActor*>(o)))) == want) src = static_cast<AActor*>(o);
    }
    if (!src) return nullptr;
    UObject* arch = Field<UObject*>(src, Object_ObjectArchetype);
    if (!arch || strncmp(eb.Name(arch), "Default__", 9) == 0) arch = nullptr;
    Parms::ActorSpawn p{};
    p.SpawnClass = eb.ClassOf(src);
    p.SpawnLocation = { at.X, at.Y, at.Z };
    p.SpawnRotation = { rot.Pitch, rot.Yaw, rot.Roll };
    p.ActorTemplate = arch;
    p.bNoCollisionFail = 1;
    eb.Call(eb.PlayerPawn(), "Spawn", "Actor", &p);
    AActor* a = static_cast<AActor*>(p.ReturnValue);
    if (!a) return nullptr;
    // The template's tag ("hench_garrus") would let Kismet and our own lookups find the copy.
    Field<FNameRaw>(a, Actor_Tag) = Field<FNameRaw>(eb.ClassOf(a), Object_Name);
    Parms::SetCollision sc{ 0u, 0u, 0u };
    eb.Call(a, "SetCollision", "Actor", &sc);
    return a;
}

// Our Shepard's class and archetype, our appearance IDs and morph head, then UpdateAppearance: the parts
// of SFXGame.SpawnNewPlayerPawn that build the look, without its Possess / LoadPlayer / plot updates.
AActor* WalkBodies::SpawnShepardCopy(const FVector& at, const FRotator& rot) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me || !eb.IsA(me, "SFXPawn_Player")) return nullptr;
    UObject* arch = Field<UObject*>(me, Object_ObjectArchetype);
    if (!arch || strncmp(eb.Name(arch), "Default__", 9) == 0) arch = nullptr;
    Parms::ActorSpawn p{};
    p.SpawnClass = eb.ClassOf(me);
    p.SpawnLocation = { at.X, at.Y, at.Z + m_shepardZ };
    p.SpawnRotation = { rot.Pitch, rot.Yaw, rot.Roll };
    p.ActorTemplate = arch;
    p.bNoCollisionFail = 1;
    eb.Call(me, "Spawn", "Actor", &p);
    APawn* copy = static_cast<APawn*>(p.ReturnValue);
    if (eb.PlayerPawn() != me) Log("WalkBodies: WARNING spawning a Shepard copy changed our pawn to " + eb.NameWithNumber(eb.PlayerPawn()));
    if (!copy || !eb.IsA(copy, "SFXPawn_Player")) return copy;
    memcpy(reinterpret_cast<uint8_t*>(copy) + SFXPawnPlayer_AppearanceIDs, reinterpret_cast<const uint8_t*>(me) + SFXPawnPlayer_AppearanceIDs,
           sizeof(int32_t) * SFXPawnPlayer_AppearanceIDCount);
    uint32_t& flags = Field<uint32_t>(copy, SFXPawnPlayer_Flags1560);
    flags = (flags & ~SFXPawnPlayer_bUseCasualAppearance) | (Field<uint32_t>(me, SFXPawnPlayer_Flags1560) & SFXPawnPlayer_bUseCasualAppearance);
    Field<uint8_t>(copy, SFXPawnPlayer_CombatAppearance) = Field<uint8_t>(me, SFXPawnPlayer_CombatAppearance);
    Field<uint8_t>(copy, SFXPawnParty_ForcedHelmetState) = Field<uint8_t>(me, SFXPawnParty_ForcedHelmetState);   // v0.21.263 (E235-1): read by UpdateAppearance
    UObject* morph = Field<UObject*>(me, BioPawn_MorphHead);
    bool morphOk = true;
    if (morph) {
        Parms::EnqueueExistingMorphHead m{ morph };
        morphOk = eb.Call(copy, "EnqueueExistingMorphHead", "SFXPawn_Player", &m);
    }
    const bool appOk = eb.Call(copy, "UpdateAppearance", "SFXPawn_Player", nullptr);
    Field<FNameRaw>(copy, Actor_Tag) = Field<FNameRaw>(eb.ClassOf(copy), Object_Name);   // not 'Player'
    Parms::SetCollision sc{ 0u, 0u, 0u };
    eb.Call(copy, "SetCollision", "Actor", &sc);
    AController* c = eb.ControllerOf(copy);
    if (c) eb.SetAIEnabled(copy, false);
    Log("WalkBodies: Shepard copy " + eb.NameWithNumber(copy) + ": template " + (arch ? eb.FullPath(arch, 16) : std::string("class default")) +
        ", morph head " + (morph ? (morphOk ? "copied" : "call FAILED") : "none on our Shepard (face copied from our head mesh below)") +
        ", UpdateAppearance " + (appOk ? "ok" : "FAILED") + ", Kismet's helmet state " +
        std::to_string(static_cast<int>(Field<uint8_t>(copy, SFXPawnParty_ForcedHelmetState))) + ", controller " + (c ? eb.Name(eb.ClassOf(c)) : "none"));
    MatchShepardCopy(copy, "at spawn");
    return copy;
}

// v0.13.0 (stage 9 §6, Cowork D15: on BioP_CitHub the Shepard copy moved with the player but wasn't animated,
// and had the default face because our Shepard has no MorphHead object there). The template is our own
// Shepard's archetype (a client loaded the host's save, so that is the host's Shepard), but the walk/run/idle
// sets a hub adds at run time aren't in the archetype: give the copy every AnimSet our Shepard's body has
// (BioPawn.AddAnimSet, the game's own call). Without a morph head, copy our head mesh and its materials.
// Run at spawn and again 1.5 s later (the appearance update can finish after the spawn frame).
void WalkBodies::MatchShepardCopy(APawn* copy, const char* when) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!copy || !me || eb.IsPendingKill(copy) || !eb.IsA(copy, "BioPawn") || !eb.IsA(me, "BioPawn")) return;
    UObject* myMesh = Field<UObject*>(me, Pawn_Mesh);
    UObject* cpMesh = Field<UObject*>(copy, Pawn_Mesh);
    int added = 0, had = 0;
    std::string names;
    if (myMesh && cpMesh) {
        auto& mine = Field<TArray<UObject*>>(myMesh, SkelComp_AnimSets);
        for (int i = 0; mine.Data && i < std::min(mine.Count, 64); ++i) {
            UObject* set = mine.Data[i];
            if (!set || eb.IsPendingKill(set)) continue;
            auto& theirs = Field<TArray<UObject*>>(cpMesh, SkelComp_AnimSets);
            bool present = false;
            for (int j = 0; theirs.Data && j < std::min(theirs.Count, 128) && !present; ++j) present = theirs.Data[j] == set;
            if (present) { ++had; continue; }
            Parms::AddAnimSet a{ set };
            if (eb.Call(copy, "AddAnimSet", "BioPawn", &a)) {
                ++added;
                if (added <= 6) names += std::string(names.empty() ? "" : ", ") + eb.Name(set);
            }
        }
        if (added) eb.Call(cpMesh, "UpdateAnimations", "SkeletalMeshComponent", nullptr);
    }
    std::string face = "morph head";
    if (!Field<UObject*>(me, BioPawn_MorphHead)) {
        // The mesh (a morphed head is its own mesh) and the materials of one of our head components.
        auto copyPart = [&](size_t field, const char* label) -> std::string {
            UObject* mine = Field<UObject*>(me, field);
            UObject* theirs = Field<UObject*>(copy, field);
            UObject* mesh = mine ? Field<UObject*>(mine, SkelComp_SkeletalMesh) : nullptr;
            if (!theirs || !mesh) return std::string(label) + " none";
            if (Field<UObject*>(theirs, SkelComp_SkeletalMesh) != mesh) {
                Parms::SetSkeletalMesh sm{ mesh, 0u, 0u };
                eb.Call(theirs, "SetSkeletalMesh", "SkeletalMeshComponent", &sm);
            }
            int mats = 0;
            auto& src = Field<TArray<UObject*>>(mine, MeshComp_Materials);
            for (int i = 0; src.Data && i < std::min(src.Count, 16); ++i) {
                if (!src.Data[i]) continue;
                Parms::SetMaterial m{ i, src.Data[i] };
                if (eb.Call(theirs, "SetMaterial", "MeshComponent", &m)) ++mats;
            }
            return std::string(label) + " " + eb.Name(mesh) + " + " + std::to_string(mats) + " materials";
        };
        face = copyPart(BioPawn_HeadMesh, "head") + ", " + copyPart(BioPawn_HairMesh, "hair") + " copied";
    }
    Log("WalkBodies: Shepard copy " + eb.NameWithNumber(copy) + " (" + when + "): " + std::to_string(added) + " anim sets added" +
        (names.empty() ? "" : " (" + names + (added > 6 ? ", ..." : "") + ")") + ", " + std::to_string(had) + " already there; face: " + face);
}

// Walk/run/idle state from ground speed, with hysteresis so it doesn't flicker at the thresholds.
static int NextAnimState(int cur, float speed) {
    int want = cur < 0 ? 0 : cur;
    if (cur <= 0 && speed > 40.0f) want = speed > 330.0f ? 2 : 1;
    else if (cur == 1 && (speed < 15.0f || speed > 360.0f)) want = speed < 15.0f ? 0 : 2;
    else if (cur == 2 && speed < 300.0f) want = speed < 15.0f ? 0 : 1;
    return want;
}

// v0.18.15 (WORKLIST_2026-10-25 L4.2, the user: Liara's and EDI's bodies T-pose when idle on the Citadel and the Normandy):
// the female walk set biog_hmf_ex_a.HMF_EX_Pistol has EX_Walk, EX_Run, stand starts and stops and an additive EX_IdleOffset,
// but no EX_Idle (E:\ME LE 3 DUMP\BioH_Liara_00_Explore.txt), so idle stopped the walk and showed the bind pose. Without
// EX_Idle the idle is the first frame of a stand start (standing still, weapon down), held at rate 0. Logs what it found.
void WalkBodies::FallBackIdle(Body& b, UObject* comp) {
    EngineBridge& eb = EngineBridge::Get();
    b.idleFrozen = false;
    if (b.haveIdle || !comp) return;
    std::vector<std::pair<std::string, FNameRaw>> seqNames;   // every sequence of its sets, lower case
    auto& sets = Field<TArray<UObject*>>(comp, SkelComp_AnimSets);
    for (int i = 0; sets.Data && i < std::min(sets.Count, 64); ++i) {
        if (!sets.Data[i]) continue;
        auto& seqs = Field<TArray<UObject*>>(sets.Data[i], AnimSet_Sequences);
        for (int j = 0; seqs.Data && j < std::min(seqs.Count, 4096); ++j) {
            if (!seqs.Data[j]) continue;
            const FNameRaw name = Field<FNameRaw>(seqs.Data[j], AnimSequence_SequenceName);
            seqNames.emplace_back(Lower(eb.FNameToString(name)), name);
        }
    }
    std::string found;
    int n = 0;
    for (const auto& s : seqNames)
        if (n < 12 && (s.first.find("idle") != std::string::npos || s.first.find("stand") != std::string::npos)) found += (n++ ? ", " : "") + eb.FNameToString(s.second);
    for (const char* want : { "ex_standstartleftsouth", "ex_standstartrightsouth", "ex_standstartleftnorth" }) {
        for (const auto& s : seqNames) if (s.first == want) { b.idle = s.second; b.haveIdle = true; b.idleFrozen = true; break; }
        if (b.haveIdle) break;
    }
    Log("WalkBodies: " + eb.NameWithNumber(b.actor) + " has no EX_Idle (idle-like sequences: " + (found.empty() ? "none" : found) + "); " +
        (b.haveIdle ? "idles on the first frame of " + eb.FNameToString(b.idle) + ", held" : std::string("it stops its walk when idle")));
}

// v0.14.0 (stage 9 F2, Cowork C1 + user: the Citadel copy "did animate from some side to side movement, just not
// walking"): an SFXPawn_Player*NonCombat copy moved with SetLocation only turns in place, whatever its Velocity.
// Play EX_Walk / EX_Run / EX_Idle on its full-body AnimNodeSlot instead, as the stunt bodies do on their sequence
// node. The sets come from its own AnimSets (MatchShepardCopy gave it ours), else the loaded exploration set.
void WalkBodies::SetupShepardSlotAnims(Body& b) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* copy = reinterpret_cast<APawn*>(b.actor);
    UObject* comp = copy && eb.IsA(copy, "BioPawn") ? Field<UObject*>(copy, Pawn_Mesh) : nullptr;
    if (!comp) return;
    auto findSeq = [&](const char* name, FNameRaw& out) {
        auto& sets = Field<TArray<UObject*>>(comp, SkelComp_AnimSets);
        for (int i = 0; sets.Data && i < std::min(sets.Count, 64); ++i) {
            UObject* set = sets.Data[i];
            if (!set) continue;
            auto& seqs = Field<TArray<UObject*>>(set, AnimSet_Sequences);
            for (int j = 0; seqs.Data && j < std::min(seqs.Count, 4096); ++j) {
                UObject* q = seqs.Data[j];
                if (q && Lower(eb.FNameToString(Field<FNameRaw>(q, AnimSequence_SequenceName))) == Lower(name)) {
                    out = Field<FNameRaw>(q, AnimSequence_SequenceName);
                    return true;
                }
            }
        }
        return false;
    };
    if (!findSeq("EX_Walk", b.walk)) {
        UObject* arch = Field<UObject*>(copy, Object_ObjectArchetype);
        const bool female = arch && Lower(eb.FullPath(arch, 16)).find("female") != std::string::npos;
        std::vector<const char*> wanted;
        if (female) wanted = { "my_dyn_hmf_ex_pistol", "g_dyn_hmf_ex_pistol", "hmf_ex_pistol" };
        for (const char* w : { "my_dyn_hmm_ex_pistol", "g_dyn_hmm_ex_pistol", "hmm_ex_pistol" }) wanted.push_back(w);
        UObject* pick = FindAnimSet(wanted);
        if (pick) {
            // v0.18.15 (L4.2; dump findings §2): a female set goes over the male one, whose EX_Idle it lacks
            if (female && Lower(eb.Name(pick)).find("hmf") != std::string::npos) {
                UObject* male = FindAnimSet({ "my_dyn_hmm_ex_pistol" });
                if (male) { Parms::AddAnimSet m{ male }; eb.Call(copy, "AddAnimSet", "BioPawn", &m); }
            }
            Parms::AddAnimSet a{ pick };
            eb.Call(copy, "AddAnimSet", "BioPawn", &a);
            eb.Call(comp, "UpdateAnimations", "SkeletalMeshComponent", nullptr);
            Log("WalkBodies: Shepard copy " + eb.NameWithNumber(copy) + ": added " + eb.Name(pick) + " for walking");
        }
    }
    if (!findSeq("EX_Walk", b.walk)) {
        // Data for the next run: what this copy's sets call their locomotion.
        std::string names;
        int n = 0;
        auto& sets = Field<TArray<UObject*>>(comp, SkelComp_AnimSets);
        for (int i = 0; sets.Data && i < std::min(sets.Count, 64) && n < 20; ++i) {
            if (!sets.Data[i]) continue;
            auto& seqs = Field<TArray<UObject*>>(sets.Data[i], AnimSet_Sequences);
            for (int j = 0; seqs.Data && j < std::min(seqs.Count, 4096) && n < 20; ++j) {
                if (!seqs.Data[j]) continue;
                const std::string s = eb.FNameToString(Field<FNameRaw>(seqs.Data[j], AnimSequence_SequenceName));
                const std::string l = Lower(s);
                if (l.find("walk") == std::string::npos && l.find("run") == std::string::npos && l.find("idle") == std::string::npos) continue;
                names += (n++ ? ", " : "") + s;
            }
        }
        Log("WalkBodies: Shepard copy " + eb.NameWithNumber(copy) + " has no EX_Walk; locomotion-like sequences: " + (names.empty() ? "none" : names));
        return;
    }
    if (!findSeq("EX_Run", b.run)) b.run = b.walk;
    b.haveIdle = findSeq("EX_Idle", b.idle);
    FallBackIdle(b, comp);                           // v0.18.15 (L4.2)
    // The full-body slot of the copy's anim tree (the first slot if none is named so).
    std::vector<UObject*> stack{ Field<UObject*>(comp, SkelComp_Animations) }, seen, slots;
    while (!stack.empty() && seen.size() < 400) {
        UObject* node = stack.back();
        stack.pop_back();
        if (!node || std::find(seen.begin(), seen.end(), node) != seen.end()) continue;
        seen.push_back(node);
        if (eb.IsA(node, "AnimNodeSlot")) slots.push_back(node);
        if (!eb.IsA(node, "AnimNodeBlendBase")) continue;
        auto& kids = Field<TArray<uint8_t>>(node, AnimBlendBase_Children);
        for (int i = std::min(kids.Count, 64) - 1; kids.Data && i >= 0; --i)
            stack.push_back(*reinterpret_cast<UObject**>(kids.Data + static_cast<size_t>(i) * AnimBlendChild_Stride + AnimBlendChild_Anim));
    }
    std::string slotNames;
    for (UObject* s : slots) {
        const std::string n = eb.FNameToString(Field<FNameRaw>(s, AnimNode_NodeName));
        slotNames += (slotNames.empty() ? "" : ", ") + n;
        if (!b.slotNode && Lower(n).find("fullbody") != std::string::npos) b.slotNode = s;
    }
    if (!b.slotNode && !slots.empty()) b.slotNode = slots.front();
    b.animState = -1;
    Log("WalkBodies: Shepard copy " + eb.NameWithNumber(copy) + ": " +
        (b.slotNode ? "walks with EX_Walk/EX_Run" + std::string(b.haveIdle ? "/EX_Idle" : "") + " on slot '" +
                      eb.FNameToString(Field<FNameRaw>(b.slotNode, AnimNode_NodeName)) + "'"
                    : std::string("no AnimNodeSlot in its tree; it keeps sliding")) + " (slots: " + (slotNames.empty() ? "none" : slotNames) + ")");
}

void WalkBodies::UpdateSlotAnim(Body& b, float speed) {
    if (!b.slotNode) return;
    EngineBridge& eb = EngineBridge::Get();
    const int want = NextAnimState(b.animState, speed);
    if (want == b.animState) return;
    b.animState = want;
    if (want == 0 && !b.haveIdle) {
        Parms::StopCustomAnim p{ 0.25f };
        eb.Call(b.slotNode, "StopCustomAnim", "AnimNodeSlot", &p);
        return;
    }
    const float rate = want == 1 ? std::max(0.7f, std::min(1.4f, speed / 200.0f)) : want == 2 ? std::max(0.8f, std::min(1.3f, speed / 450.0f))
                     : b.idleFrozen ? 0.0f : 1.0f;   // v0.18.15 (L4.2): a held standing frame
    Parms::PlayCustomAnim p{ want == 0 ? b.idle : want == 2 ? b.run : b.walk, rate, 0.2f, 0.2f, 1u, 1u, 0.0f, 0.0f };
    eb.Call(b.slotNode, "PlayCustomAnim", "AnimNodeSlot", &p);
}

void WalkBodies::SetupStuntAnims(Body& b) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* comp = eb.IsA(b.actor, "SFXStuntActor") ? Field<UObject*>(b.actor, StuntActor_BodyMesh) : nullptr;
    if (!comp) return;
    auto findSeq = [&](const char* name, FNameRaw& out) {
        auto& sets = Field<TArray<UObject*>>(comp, SkelComp_AnimSets);
        for (int i = 0; sets.Data && i < std::min(sets.Count, 64); ++i) {
            UObject* set = sets.Data[i];
            if (!set) continue;
            auto& seqs = Field<TArray<UObject*>>(set, AnimSet_Sequences);
            for (int j = 0; seqs.Data && j < std::min(seqs.Count, 4096); ++j) {
                UObject* q = seqs.Data[j];
                if (!q) continue;
                const FNameRaw n = Field<FNameRaw>(q, AnimSequence_SequenceName);
                if (Lower(eb.FNameToString(n)) == Lower(name)) { out = n; return true; }
            }
        }
        return false;
    };
    // Locomotion: the player's own exploration set is loaded on the Normandy (HMM skeleton; works on
    // every squadmate tried, probe runs 13-16).
    if (!findSeq("EX_Walk", b.walk)) {
        // v0.10.0 (stage 6): female squadmates walk with the female set when one is loaded (a female
        // Shepard's own, or a squadmate's explore level: biog_hmf_ex_a.HMF_EX_Pistol, a forced export that
        // can't be loaded by name); else the male set as before.
        const SquadmateID id = static_cast<SquadmateID>(b.squad);
        const bool female = id == SquadmateID::Liara || id == SquadmateID::Tali || id == SquadmateID::EDI || id == SquadmateID::Ashley;
        std::vector<const char*> wanted;
        if (female) wanted = { "my_dyn_hmf_ex_pistol", "g_dyn_hmf_ex_pistol", "hmf_ex_pistol" };
        for (const char* w : { "my_dyn_hmm_ex_pistol", "g_dyn_hmm_ex_pistol", "hmm_ex_pistol" }) wanted.push_back(w);
        TArray<UObject*>* objs = eb.GObjects();
        UObject* pick = nullptr;
        auto findSet = [&](const std::vector<const char*>& names) { if (!pick) pick = FindAnimSet(names); };
        // v0.18.2 (Cowork Y5: Liara walked with the male set, more visible now that a player is the body): no female set is
        // loaded on the ship. The squadmate explore packages carry biog_hmf_ex_a.HMF_EX_Pistol (a forced export), so load one
        // once with the game's own SFXGame.LoadPackage (a DynamicLoadObject of a missing object loads nothing: 000068).
        if (female) {
            findSet({ "my_dyn_hmf_ex_pistol", "g_dyn_hmf_ex_pistol", "hmf_ex_pistol" });
            // v0.18.17 (WORKLIST_2026-10-25b M8, 000304: the body after a rejoin walked with the male set): a set this load
            // brought in goes again once no body holds it (garbage collected); a load that found it may run again, one that
            // didn't is not retried in this world
            if (!pick && m_femaleSetFound) Log("WalkBodies: the female walk set loaded for an earlier body is gone; loading it again");
            if (!pick && (!m_femaleSetTried || m_femaleSetFound)) {
                m_femaleSetTried = true;
                const char* pkg = id == SquadmateID::Tali ? "BioH_Tali_00_Explore" : id == SquadmateID::EDI ? "BioH_EDI_00_Explore" : "BioH_Liara_00_Explore";
                UObject* game = nullptr;                     // static native: any SFXGame object will do, the class default too
                UClass* gameClass = eb.FindClass("SFXGame");
                ClassScan games(gameClass);   // v0.21.196
                for (int32_t i = 0; objs && gameClass && i < objs->Count; ++i) {
                    UObject* o = objs->Data[i];
                    if (!o || !games.Is(o) || eb.IsPendingKill(o)) continue;
                    game = o;
                    if (strncmp(eb.Name(o), "Default__", 9) != 0) break;   // prefer the live game info
                }
                const std::string name(pkg);
                std::wstring w(name.begin(), name.end());
                std::vector<wchar_t> buf(w.begin(), w.end());
                buf.push_back(L'\0');
                Parms::LoadPackageParms p{ { buf.data(), static_cast<int32_t>(buf.size()), static_cast<int32_t>(buf.size()) } };
                const double t0 = EngineBridge::NowMs();
                const bool called = game && eb.Call(game, "LoadPackage", "SFXGame", &p);
                findSet({ "hmf_ex_pistol" });
                m_femaleSetFound = pick != nullptr;
                Log(std::string("WalkBodies: SFXGame.LoadPackage(") + pkg + ") for the female walk set (" +
                    std::to_string(static_cast<int>(EngineBridge::NowMs() - t0)) + " ms): " +
                    (!called ? "call FAILED" : pick ? eb.FullPath(pick, 8) : "HMF_EX_Pistol still not found"));
            }
        }
        if (!pick) findSet(wanted);
        if (!pick) {                                 // v0.21.261 (E219-1): the walk set of the Shepard who walks here
            APawn* shep = eb.PlayerPawn();
            UObject* mesh = shep && eb.IsA(shep, "BioPawn") ? Field<UObject*>(shep, Pawn_Mesh) : nullptr;
            if (mesh) {
                auto& his = Field<TArray<UObject*>>(mesh, SkelComp_AnimSets);
                for (int i = 0; his.Data && i < std::min(his.Count, 64) && !pick; ++i)
                    if (his.Data[i] && !eb.IsPendingKill(his.Data[i]) && SetWalks(his.Data[i])) pick = his.Data[i];
            }
            Log("WalkBodies: " + eb.NameWithNumber(b.actor) + ": no walk set by name here; Shepard's own: " + (pick ? eb.FullPath(pick, 8) : std::string("none either")));
        }
        auto& sets = Field<TArray<UObject*>>(comp, SkelComp_AnimSets);
        // v0.18.15 (WORKLIST_2026-10-25 L4.2; docs/research/ME3_DUMP_FINDINGS_2026-10-25.md §2): the game layers the female set
        // over the male one (Liara's explore pawn: [..., MY_DYN_HMM_EX_Player_Pistol, HMF_EX_Pistol]): female walk and run, the
        // male EX_Idle. The male set goes in before the female one, and a set holding EX_Idle is never replaced.
        auto inSets = [&](UObject* s) { for (int i = 0; sets.Data && i < sets.Count; ++i) if (sets.Data[i] == s) return true; return false; };
        auto hasIdle = [&](UObject* set) {
            auto& seqs = Field<TArray<UObject*>>(set, AnimSet_Sequences);
            for (int j = 0; set && seqs.Data && j < std::min(seqs.Count, 4096); ++j)
                if (seqs.Data[j] && Lower(eb.FNameToString(Field<FNameRaw>(seqs.Data[j], AnimSequence_SequenceName))) == "ex_idle") return true;
            return false;
        };
        if (pick && female && Lower(eb.Name(pick)).find("hmf") != std::string::npos) {
            UObject* male = FindAnimSet({ "my_dyn_hmm_ex_pistol", "g_dyn_hmm_ex_pistol", "hmm_ex_pistol" });
            if (male && !inSets(male) && sets.Data && sets.Count + 1 < sets.Max) {
                sets.Data[sets.Count++] = male;
                Log("WalkBodies: " + eb.NameWithNumber(b.actor) + ": " + eb.Name(male) + " under the female set (its EX_Idle)");
            }
        }
        // No engine allocations: append into existing slack, else replace the last set (our own copy) unless it holds the idle.
        if (pick && sets.Data && sets.Count < sets.Max) sets.Data[sets.Count++] = pick;
        else if (pick && sets.Data && sets.Count > 0 && !hasIdle(sets.Data[sets.Count - 1])) sets.Data[sets.Count - 1] = pick;
        else if (pick && sets.Data && sets.Count > 0) {
            Log("WalkBodies: " + eb.NameWithNumber(b.actor) + ": no room for " + eb.Name(pick) + " without dropping its idle; it keeps its own sets");
            pick = nullptr;
        }
        // v0.21.16 (crash 2): a slot stays free for a scene's set (MirrorAnim only appends): with a full array one of the body's
        // own sets goes for good, never a walk set or one holding EX_Idle. A set taken out here is never put back.
        if (pick && sets.Data && sets.Count >= sets.Max && sets.Count > 1) {
            auto hasSeq = [&](UObject* set, const char* want) {
                auto& seqs = Field<TArray<UObject*>>(set, AnimSet_Sequences);
                for (int j = 0; set && seqs.Data && j < std::min(seqs.Count, 4096); ++j)
                    if (seqs.Data[j] && Lower(eb.FNameToString(Field<FNameRaw>(seqs.Data[j], AnimSequence_SequenceName))) == want) return true;
                return false;
            };
            for (int i = 0; i < sets.Count; ++i) {
                UObject* s = sets.Data[i];
                if (!s || s == pick || eb.IsPendingKill(s) || hasSeq(s, "ex_idle") || hasSeq(s, "ex_walk") || hasSeq(s, "ex_run")) continue;
                const std::string gone = eb.Name(s);
                for (int k = i; k + 1 < sets.Count; ++k) sets.Data[k] = sets.Data[k + 1];
                --sets.Count;
                Log("WalkBodies: " + eb.NameWithNumber(b.actor) + ": its set " + gone + " makes room for a scene's set (the array was full)");
                break;
            }
        }
        if (pick) {
            DropDeadSets(eb, comp);
            eb.Call(comp, "UpdateAnimations", "SkeletalMeshComponent", nullptr);
            Log("WalkBodies: " + eb.NameWithNumber(b.actor) + " walks with " + eb.FullPath(pick, 8) + (female && Lower(eb.Name(pick)).find("hmf") == std::string::npos ? " (no female set loaded here)" : ""));
        }
        if (!findSeq("EX_Walk", b.walk)) {
            Log("WalkBodies: " + eb.NameWithNumber(b.actor) + " has no EX_Walk in its " + std::to_string(sets.Count) + " sets");
            return;
        }
    }
    if (!findSeq("EX_Run", b.run)) b.run = b.walk;
    b.haveIdle = findSeq("EX_Idle", b.idle);
    FallBackIdle(b, comp);                           // v0.18.15 (L4.2)
    // The stunt tree: BioAnimNodeBlendStuntActor, child 0 = the 'MatineeAnim' sequence node (run 13).
    std::vector<UObject*> stack{ Field<UObject*>(comp, SkelComp_Animations) };
    std::vector<UObject*> seen;
    while (!stack.empty() && seen.size() < 300 && !(b.seqNode && b.stuntBlend)) {
        UObject* node = stack.back();
        stack.pop_back();
        if (!node || std::find(seen.begin(), seen.end(), node) != seen.end()) continue;
        seen.push_back(node);
        if (!b.seqNode && eb.IsA(node, "AnimNodeSequence")) b.seqNode = node;
        if (!b.stuntBlend && eb.IsA(node, "BioAnimNodeBlendStuntActor")) b.stuntBlend = node;
        if (!eb.IsA(node, "AnimNodeBlendBase")) continue;
        auto& kids = Field<TArray<uint8_t>>(node, AnimBlendBase_Children);
        for (int i = std::min(kids.Count, 64) - 1; kids.Data && i >= 0; --i)   // reversed: child 0 is visited first
            stack.push_back(*reinterpret_cast<UObject**>(kids.Data + static_cast<size_t>(i) * AnimBlendChild_Stride + AnimBlendChild_Anim));
    }
    b.haveAnims = b.seqNode != nullptr;
    b.animState = -1;
    UpdateStuntAnim(b, 0.0f);
}

void WalkBodies::UpdateStuntAnim(Body& b, float speed) {
    if (!b.haveAnims) return;
    EngineBridge& eb = EngineBridge::Get();
    if (b.animState == 1) Field<float>(b.seqNode, AnimNodeSequence_Rate) = std::max(0.6f, std::min(1.5f, speed / 200.0f));
    if (b.animState == 2) Field<float>(b.seqNode, AnimNodeSequence_Rate) = std::max(0.7f, std::min(1.4f, speed / 450.0f));
    const int want = NextAnimState(b.animState, speed);         // hysteresis, as BodyProbe::UpdateFollowAnim
    if (want == b.animState) return;
    b.animState = want;
    if (want == 0 && !b.haveIdle) {
        if (b.stuntBlend) { Parms::SetActiveChild ac{ 1, 0.3f }; eb.Call(b.stuntBlend, "SetActiveChild", "AnimNodeBlendList", &ac); }
        eb.Call(b.seqNode, "StopAnim", "AnimNodeSequence", nullptr);
        return;
    }
    Parms::AnimSeqSetAnim sa{ want == 0 ? b.idle : want == 2 ? b.run : b.walk };
    if (b.actor && eb.IsLiveObject(b.actor)) DropDeadSets(eb, Field<UObject*>(b.actor, StuntActor_BodyMesh));   // v0.21.16: SetAnim walks every set
    eb.Call(b.seqNode, "SetAnim", "AnimNodeSequence", &sa);
    Parms::AnimSeqPlayAnim pa{ 1u, want == 0 && b.idleFrozen ? 0.0f : 1.0f, 0.0f };   // v0.18.15 (L4.2): a held standing frame
    eb.Call(b.seqNode, "PlayAnim", "AnimNodeSequence", &pa);
    if (b.stuntBlend) { Parms::SetActiveChild ac{ 0, 0.2f }; eb.Call(b.stuntBlend, "SetActiveChild", "AnimNodeBlendList", &ac); }
}

void WalkBodies::SetHidden(Body& b, bool hidden) {
    b.hidden = hidden;
    Parms::SetHidden sh{ hidden ? 1u : 0u };
    EngineBridge::Get().Call(b.actor, "SetHidden", "Actor", &sh);
}

void WalkBodies::DriveBody(uint8_t slot, Body& b, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if ((b.kind == Kind::Shepard || b.asShepard) && !b.matched && b.bornMs > 0 && now - b.bornMs > 1500.0) {
        b.matched = true;                            // v0.13.0 (stage 9 §6)
        MatchShepardCopy(reinterpret_cast<APawn*>(b.actor), "1.5 s after spawn");
        SetupShepardSlotAnims(b);                    // v0.14.0 (stage 9 F2)
    }
    // v0.18.22 (S8): our own body too (S8 was the client's own Kaidan); a scene or Kismet may make it selectable again
    if (now - b.selectCheckMs > 2000.0) {
        b.selectCheckMs = now;
        if (MakeUnselectable(b.actor) && m_selectLogs++ < 20)
            Log("WalkBodies: Player " + std::to_string(slot + 1) + "'s body " + eb.NameWithNumber(b.actor) + " is selectable; switched off");
    }
    TransformSample s;
    if (!SampleFor(slot, s)) return;
    if (slot == NetManager::Get().MySlot()) {        // v0.18.1 (P5.3): on our own Shepard; SelfTick shows/hides it
        if (b.hidden || m_sceneHold || m_followHold || m_smActive) return;   // v0.18.59: a matinee drives it (matswap); v0.18.63: the probe; v0.18.68: our scene
        const FVector own(s.pos[0], s.pos[1], s.pos[2] + m_stuntZ);
        eb.ApplyPuppetTransform(reinterpret_cast<APawn*>(b.actor), own, FRotator(0, s.yaw, 0), FVector(s.vel[0], s.vel[1], s.vel[2]));
        UpdateStuntAnim(b, std::sqrt(s.vel[0] * s.vel[0] + s.vel[1] * s.vel[1]));
        return;
    }
    // v0.18.2 (P6.4, 12 Oct design note): while our game plays a conversation or cutscene, other players' bodies hide; in
    // the host's hub scene, the bodies of the players in it hide on every machine (their squadmate's real stunt actor
    // may be the one playing it; their Shepards stand on the stage).
    // v0.18.53 (3 Nov session X3: the host's Shepard hidden 83 s in Huerta while the client kept walking with the banner): the
    // scene's bodies hide only where the scene plays; a client that keeps walking still sees them
    // v0.21.52 (me3-qa 002136/002145/002150: a client watching the host's Liara talk saw no Shepard, and its own Garrus body in Liara's
    // place): on a client, the host's Shepard copy stands where the host's Shepard stands in the talk; it hides for the scene only
    // while our own game runs the conversation (then our Shepard, the scene's Player, plays the part)
    const bool hostCopyPlays = slot == 0 && NetManager::Get().IsClient() && CutsceneWatch::Get().HubWatching() &&
                               !CutsceneWatch::LocalSceneRunning() && !WorldSync::Get().LocalConversationRunning();
    const bool sceneHide = CutsceneWatch::LocalSceneRunning() ||
                           (CutsceneWatch::Get().HubSceneWatchedHere() && (CutsceneWatch::Get().HubSceneMask() & (1u << slot)) != 0 && !hostCopyPlays);
    if (sceneHide != b.sceneHidden) {
        b.sceneHidden = sceneHide;
        if (sceneHide && !b.hidden) SetHidden(b, true);
        Log("WalkBodies: Player " + std::to_string(slot + 1) + "'s body " + (sceneHide ? "hidden for a conversation or cutscene" : "back after the scene"));
        if (!sceneHide) { b.hideSinceMs = 0; b.showSinceMs = now - 1000.0; }   // the deck test decides at once
    }
    if (sceneHide) return;
    const FVector target(s.pos[0], s.pos[1], s.pos[2] + ((b.kind == Kind::Squad && !b.asShepard) ? m_stuntZ : m_shepardZ));
    // v0.11.0 (two-PC: the host's body flickered hidden/visible, its height jumping -553/398/-2074 units
    // within a second): hide only after it has looked like another deck for 1 s, show after 0.5 s back.
    bool wantHide = false;
    float dz = 0;
    if (APawn* me = eb.PlayerPawn()) {
        const FVector d = target - eb.Location(me);
        dz = d.Z;
        // v0.21.48 (me3-qa 002082, V2116-c: the client's Kaidan vanished from the host's screen at the Flux pass-out, "-537 units
        // above/below us", until the claim's release): a body playing its player's own scene (BodyAnim) goes where that scene
        // takes it; the deck test would hide it mid-scene. Only the far test applies then.
        const bool deck = std::fabs(d.Z) > (MissionWalk() ? std::max(m_deckDz, 2000.0f) : m_deckDz) && !b.animHold;   // v0.21.253 (E195-2)
        wantHide = deck || std::sqrt(d.X * d.X + d.Y * d.Y) > m_farDist;
    }
    if (wantHide) { b.showSinceMs = 0; if (b.hideSinceMs <= 0) b.hideSinceMs = now; }
    else { b.hideSinceMs = 0; if (b.showSinceMs <= 0) b.showSinceMs = now; }
    bool hide = b.hidden;
    if (!b.hidden && wantHide && now - b.hideSinceMs >= 1000.0) hide = true;
    if (b.hidden && !wantHide && now - b.showSinceMs >= 500.0) hide = false;
    if (hide != b.hidden) {
        SetHidden(b, hide);
        char line[200];
        snprintf(line, sizeof(line), "WalkBodies: Player %d's body %s (%.0f units above/below us; their Z %.0f, ours %.0f)", slot + 1,
                 hide ? "hidden: another deck or far away" : "visible again", dz, s.pos[2], eb.PlayerPawn() ? eb.Location(eb.PlayerPawn()).Z : 0.0f);
        // R4 (WORKLIST_2026-10-22b): on BioP_CitHub the areas (Presidium Commons, Purgatory, the Docks, ...) are streaming
        // levels: name the ones showing here
        const std::string area = HubAreaHere();
        Log(std::string(line) + (area.empty() ? "" : "; our area " + area));
    }
    if (hide) return;                                // moved again (teleported) when it shows
    eb.ApplyPuppetTransform(reinterpret_cast<APawn*>(b.actor), target, FRotator(0, s.yaw, 0), FVector(s.vel[0], s.vel[1], s.vel[2]));
    const float speed = std::sqrt(s.vel[0] * s.vel[0] + s.vel[1] * s.vel[1]);
    if (b.kind == Kind::Squad && !b.asShepard && b.animHold) RemoteAnimTick(slot, b, now);   // v0.18.68 (X2): its player's scene
    else if (b.kind == Kind::Squad && !b.asShepard) UpdateStuntAnim(b, speed);
    else if (b.animHold) CopyAnimTick(slot, b, now);  // v0.21.10 (B4): its player's scene on a Shepard copy
    else UpdateSlotAnim(b, speed);                   // v0.14.0 (F2): Shepard copies
}

bool WalkBodies::MakeUnselectable(AActor* actor) {
    EngineBridge& eb = EngineBridge::Get();
    if (!actor || !eb.IsLiveObject(actor) || eb.IsPendingKill(actor)) return false;
    auto& modules = Field<TArray<UObject*>>(actor, Actor_Modules);
    bool changed = false;
    for (int i = 0; modules.Data && i < std::min(modules.Count, 64); ++i) {
        UObject* sel = modules.Data[i];
        if (!sel || !eb.IsA(sel, "SFXSelectionModule")) continue;
        if (!(Field<uint32_t>(sel, SelectionModule_Flags) & (SelectionModule_bTargetable | SelectionModule_bCombatTargetable))) continue;
        Parms::SetTargetable t{ 0u, 0u };
        eb.Call(sel, "SetTargetable", "SFXSelectionModule", &t);
        Parms::SetTargetable c{ 0u, 0u };
        eb.Call(sel, "SetCombatTargetable", "SFXSelectionModule", &c);
        changed = true;
    }
    return changed;
}

void WalkBodies::DestroyBody(Body& b, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (b.actor && !eb.IsPendingKill(b.actor)) {
        const std::string name = eb.NameWithNumber(b.actor);
        Parms::ActorDestroy p{};
        eb.Call(b.actor, "Destroy", "Actor", &p);
        Log("WalkBodies: removed body " + name + " (" + why + ")" + (p.ReturnValue ? "" : " - Destroy refused"));
    }
    b.actor = nullptr;
    b.state = State::Empty;
}

void WalkBodies::DestroyAll(const char* why) {
    if (EngineBridge::Get().WorldEpoch() != m_epoch) { for (Body& b : m_bodies) b = Body{}; return; }
    for (Body& b : m_bodies) { DestroyBody(b, why); b = Body{}; }
}

// ---------------------------------------------------------------------------
// Probes
// ---------------------------------------------------------------------------
void WalkBodies::FeedTick(double now) {
    if (m_feedSlot < 0) return;
    if (!NetManager::Get().IsSimulated()) { m_feedSlot = -1; Log("WalkBodies: bodyfeed off (no simulated session)"); return; }
    EngineBridge& eb = EngineBridge::Get();
    if (m_feedHold && m_feedSeq > 0) {               // the body stays where it was (deck test)
        TransformSample s = m_feedLast;
        s.sequence = ++m_feedSeq;
        s.senderTimeMs = static_cast<uint32_t>(static_cast<uint64_t>(now));
        s.vel[0] = s.vel[1] = s.vel[2] = 0;
        SquadManager::Get().InjectRemoteSample(static_cast<uint8_t>(m_feedSlot), s);
        return;
    }
    APawn* me = eb.PlayerPawn();
    if (!me) return;
    const FVector l = eb.Location(me), v = eb.Velocity(me);
    const FRotator r = eb.Rotation(me);
    const double yaw = r.Yaw * (6.283185307179586 / 65536.0);
    const double fx = std::cos(yaw), fy = std::sin(yaw), rx = -fy, ry = fx;
    TransformSample s;
    s.sequence = ++m_feedSeq;
    s.senderTimeMs = static_cast<uint32_t>(static_cast<uint64_t>(now));
    s.pos[0] = l.X + static_cast<float>(rx * m_feedRight - fx * m_feedBack);
    s.pos[1] = l.Y + static_cast<float>(ry * m_feedRight - fy * m_feedBack);
    s.pos[2] = l.Z;
    s.vel[0] = v.X; s.vel[1] = v.Y; s.vel[2] = v.Z;
    s.yaw = r.Yaw;
    m_feedLast = s;
    SquadManager::Get().InjectRemoteSample(static_cast<uint8_t>(m_feedSlot), s);
}

void WalkBodies::ProbeFeed(const std::string& args) {
    std::istringstream in(args);
    std::string first;
    in >> first;
    if (first.empty() || first == "off") { m_feedSlot = -1; m_feedHold = false; Log("WalkBodies: bodyfeed off"); return; }
    if (first == "hold") {
        m_feedHold = !m_feedHold;
        Log(std::string("WalkBodies: bodyfeed ") + (m_feedHold ? "holds the body where it is (walk away / take the elevator)" : "follows you again"));
        return;
    }
    const int slot = std::atoi(first.c_str());
    if (slot < 0 || slot >= kMaxPlayers || slot == NetManager::Get().MySlot()) { Log("WalkBodies: bodyfeed <other slot> [right back] | off"); return; }
    if (!NetManager::Get().IsSimulated()) { Log("WalkBodies: bodyfeed needs a simulated session (sim host 1 / sim client 1)"); return; }
    float r = m_feedRight, b = m_feedBack;
    in >> r >> b;
    m_feedRight = r; m_feedBack = b;
    m_feedSlot = slot;
    Log("WalkBodies: bodyfeed: our Shepard's movement is Player " + std::to_string(slot + 1) + "'s, " +
        std::to_string(static_cast<int>(r)) + " right, " + std::to_string(static_cast<int>(b)) + " back");
}

void WalkBodies::ProbeTune(const std::string& args) {
    std::istringstream in(args);
    std::string kv;
    while (in >> kv) {
        const size_t eq = kv.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = Lower(kv.substr(0, eq));
        const float v = static_cast<float>(std::atof(kv.c_str() + eq + 1));
        if (k == "deck") m_deckDz = v;
        else if (k == "far") m_farDist = v;
        else if (k == "z") m_stuntZ = v;
        else if (k == "zs") m_shepardZ = v;
    }
    char line[160];
    snprintf(line, sizeof(line), "WalkBodies: deck %.0f, far %.0f, squadmate z %+.0f, Shepard z %+.0f", m_deckDz, m_farDist, m_stuntZ, m_shepardZ);
    Log(line);
}

void WalkBodies::ProbeStatus() {
    EngineBridge& eb = EngineBridge::Get();
    std::ostringstream o;
    o << "WalkBodies: " << (m_active ? "on" : "off") << " (setting " << (GameState::Get().Settings().walkaroundBodies.load() ? "on" : "off")
      << ", session " << (NetManager::Get().IsActive() ? "yes" : "no") << ", map " << eb.MapName() << ", in mission "
      << (eb.InMission() ? "yes" : "no") << ", host in mission " << (SquadManager::Get().HostInMission() ? "yes" : "no") << ")";
    const std::string area = HubAreaHere();   // v0.18.10 (B11): the Citadel areas (Presidium Commons, Purgatory, ...) showing here
    if (!area.empty()) o << "; our Citadel area " << area;
    Log(o.str());
    const char* states[] = { "empty", "streaming", "ready", "failed" };
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        const Body& b = m_bodies[slot];
        const bool self = slot == NetManager::Get().MySlot();
        const double age = SquadManager::Get().RemoteAgeMs(slot);
        if (b.kind == Kind::None && (self || age > kStaleMs)) continue;
        // v0.18.2 (Cowork Y5: "last transform -1 ms ago" for our own slot): our own body follows our Shepard, not the network.
        char ago[48];
        if (self) snprintf(ago, sizeof(ago), "local (our Shepard)");
        else snprintf(ago, sizeof(ago), "last transform %.0f ms ago", age > 1e8 ? -1.0 : age);
        char line[220];
        snprintf(line, sizeof(line), "WalkBodies:   Player %d: %s, %s, %s%s, %s", slot + 1,
                 b.kind == Kind::Shepard ? "Shepard copy" : b.kind == Kind::Squad ? "squadmate" : "no body",
                 states[static_cast<int>(b.state)], b.actor ? eb.NameWithNumber(b.actor).c_str() : "-", b.hidden ? " (hidden)" : "", ago);
        // v0.18.69 (000767): the full path too (several levels have an SFXStuntActor_0); probes also take "body<n>"
        Log(std::string(line) + (b.actor ? std::string(", ") + eb.FullPath(b.actor, 8) + " (body" + std::to_string(slot + 1) + ")" : std::string()));
    }
}

void WalkBodies::ProbeShepardCopy() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_probeCopy && eb.WorldEpoch() == m_epoch && !eb.IsPendingKill(m_probeCopy)) {
        Parms::ActorDestroy p{};
        eb.Call(m_probeCopy, "Destroy", "Actor", &p);
        Log(std::string("WalkBodies: shepcopy removed") + (p.ReturnValue ? "" : " (Destroy refused)"));
        m_probeCopy = nullptr;
        return;
    }
    APawn* me = eb.PlayerPawn();
    if (!me) return;
    m_epoch = eb.WorldEpoch();
    const FVector l = eb.Location(me);
    FRotator r = eb.Rotation(me);
    const double yaw = r.Yaw * (6.283185307179586 / 65536.0);
    const FVector at(l.X + static_cast<float>(std::cos(yaw) * 150.0), l.Y + static_cast<float>(std::sin(yaw) * 150.0), l.Z);
    r.Yaw += 32768;                                  // face us
    m_probeCopy = SpawnShepardCopy(at, FRotator(0, r.Yaw, 0));
    if (!m_probeCopy) Log("WalkBodies: shepcopy: spawn FAILED");
}

} // namespace ME3Coop
