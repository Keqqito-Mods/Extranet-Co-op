#include "PortProbe.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <vector>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Network/PacketInject.hpp"
#include "Util/InstallInfo.hpp"
#include "Util/KeyNames.hpp"
#include "Util/Validation.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"
#include "PortBorrow.hpp"
#include "PortCombat.hpp"
#include "PortGame.hpp"
#include "PortHud.hpp"
#include "PortKismet.hpp"
#include "PortPlot.hpp"
#include "PortRanks.hpp"
#include "PortRegen.hpp"
#include "PortHelm.hpp"
#include "PortLoot.hpp"
#include "PortIntro.hpp"
#include "PortCastFx.hpp"
#include "PortReact.hpp"
#include "PortScenes.hpp"
#include "PortCensus.hpp"
#include "PortRevive.hpp"
#include "PortSave.hpp"
#include "PortRejoin.hpp"
#include "PortSolo.hpp"
#include "PortSquad.hpp"
#include "PortTalk.hpp"
#include "PortWorld.hpp"
#include "OpNet.hpp"
#include "StateNet.hpp"
#include "StuckWatch.hpp"

namespace ME3Coop {

static std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

PortProbe& PortProbe::Get() {
    static PortProbe instance;
    return instance;
}

// The nearest live pawn hostile to our pawn (5000 units at most), for the single-PC tests.
static APawn* NearestHostile() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me) return nullptr;
    APawn* best = nullptr;
    float bestD = 5000.0f;
    for (APawn* p : eb.CollectPawns()) {
        if (p == me || PortSquad::Get().IsPlayerPawn(p) || !eb.IsA(p, "BioPawn") || eb.IsDownOrDead(p)) continue;
        Sdk::Parms::IsHostile h{ me, 0 };
        if (!eb.Call(p, "IsHostile", "Pawn", &h) || !h.ReturnValue) continue;
        const float d = (eb.Location(p) - eb.Location(me)).Size();
        if (d < bestD) { bestD = d; best = p; }
    }
    return best;
}

template <class T> static void InjectAs(uint8_t slot, const T& p, const char* what) {
    std::vector<uint8_t> bytes(sizeof(T));
    memcpy(bytes.data(), &p, sizeof(T));
    std::string why;
    if (!NetManager::Get().InjectPacket(slot, bytes, why)) Log(std::string("PortProbe: cooptest ") + what + " refused: " + why);
}

// The simulated host's data on a sim client: our own pawns where they stand, health at pct% (matching, puppets and the
// health snaps happen here as with a real host's snapshots).
void PortProbe::InjectSnapshot(float pct, bool quiet) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    PortWorld::Get().OnHostMapAnnounced(eb.MapName());   // the simulated host is on our map (no announcement comes)
    // The host's data = our own pawns where they stand, health at pct%: matching, puppets and health snaps here.
    std::vector<EnemySnapshotEntry> entries;
    for (APawn* p : eb.CollectPawns()) {
        if (p == eb.PlayerPawn() || PortSquad::Get().IsPlayerPawn(p) || !eb.IsA(p, "BioPawn")) continue;
        EnemySnapshotEntry e{};
        e.netID = PortCombat::Get().NetIdOf(p);
        const FVector l = eb.Location(p), v = eb.Velocity(p);
        e.posX = l.X; e.posY = l.Y; e.posZ = l.Z;
        e.velX = v.X; e.velY = v.Y; e.velZ = v.Z;
        e.yaw = eb.Rotation(p).Yaw;
        e.healthMax = eb.GetMaxHealth(p);
        e.health = (e.healthMax > 0 ? e.healthMax : eb.GetHealth(p)) * pct / 100.0f;   // of the maximum: a feed doesn't compound
        e.shields = eb.GetShields(p);
        e.shieldsMax = eb.GetMaxShields(p);
        if (eb.IsDownOrDead(p)) e.flags |= EnemyFlags::Dead;
        entries.push_back(e);
    }
    if (m_ghostId) {   // cooptest ghost: one host enemy we don't have
        EnemySnapshotEntry e{};
        e.netID = m_ghostId;
        e.posX = m_ghostPos[0]; e.posY = m_ghostPos[1]; e.posZ = m_ghostPos[2];
        e.yaw = m_ghostYaw;
        e.health = e.healthMax = 500.0f;
        entries.push_back(e);
    }
    static uint32_t s_seq = 1000;
    const uint32_t seq = ++s_seq;
    const size_t chunks = std::max<size_t>(1, (entries.size() + kMaxEnemiesPerPacket - 1) / kMaxEnemiesPerPacket);
    std::string why;
    for (size_t c = 0; c < chunks; ++c) {   // chunked as the host's PortCombat sends them
        const size_t off = c * kMaxEnemiesPerPacket;
        const size_t n = entries.empty() ? 0 : std::min<size_t>(kMaxEnemiesPerPacket, entries.size() - off);
        EnemySnapshotHeader h{};
        h.sequence = seq;
        h.hostTimeMs = static_cast<uint32_t>(static_cast<uint64_t>(EngineBridge::NowMs()));
        h.chunkIndex = static_cast<uint8_t>(c);
        h.chunkCount = static_cast<uint8_t>(chunks);
        h.count = static_cast<uint8_t>(n);
        std::vector<uint8_t> bytes(sizeof(h) + n * sizeof(EnemySnapshotEntry));
        memcpy(bytes.data(), &h, sizeof(h));
        if (n) memcpy(bytes.data() + sizeof(h), entries.data() + off, n * sizeof(EnemySnapshotEntry));
        if (!net.InjectPacket(0, bytes, why)) break;
    }
    if (!why.empty()) Log("PortProbe: cooptest snapshot refused: " + why);
    else if (!quiet) Log("PortProbe: cooptest snapshot: " + std::to_string(entries.size()) + " pawns at " + std::to_string(static_cast<int>(pct)) + "% health");
}

void PortProbe::InjectHostVitals(bool downed, double secondsLeft) {
    PlayerVitalsPacket p{};
    p.count = 1;
    p.entries[0].playerIndex = 0;
    p.entries[0].downed = downed ? 1 : 0;
    p.entries[0].healthMax = 500.0f;
    p.entries[0].health = downed ? 1.0f : 500.0f;
    p.hostMedigel = 3;
    p.bleedOutTenths = downed ? static_cast<uint16_t>(std::max(1.0, secondsLeft * 10.0)) : 0;
    InjectAs(0, p, "hostdown");
}

// v0.19.11 (Track 3 item 8): the simulated host's CutsceneStateSync (its scene on, its camera, its black screen).
void PortProbe::InjectHostScene(bool on) {
    CutsceneStateSyncPacket p{};
    p.inCinematic = on ? static_cast<uint8_t>(1 | (m_sceneBlack ? kCinematicHostBlackScreen : 0)) : 0;
    if (on) {
        p.camX = m_scenePos[0]; p.camY = m_scenePos[1]; p.camZ = m_scenePos[2];
        p.pitch = m_scenePitch; p.yaw = m_sceneYaw; p.roll = 0;
        p.fov = m_sceneFov;
    }
    InjectAs(0, p, "hostscene");
}

void PortProbe::Tick() {
    const double now = EngineBridge::NowMs();
    NetManager& net = NetManager::Get();
    if (m_sceneUntilMs > 0) {   // v0.19.11: cooptest hostscene
        if (now > m_sceneUntilMs || !net.IsClient() || !net.IsSimulated()) {
            m_sceneUntilMs = 0;
            if (net.IsClient() && net.IsSimulated()) InjectHostScene(false);
            Log("PortProbe: cooptest hostscene ended (the host's scene is over)");
        } else if (now >= m_sceneNextMs) {
            m_sceneNextMs = now + 50.0;
            m_sceneYaw += 60;   // a slow pan, so a mirrored camera visibly moves
            InjectHostScene(true);
        }
    }
    if (m_hostDownUntilMs > 0) {
        if (now > m_hostDownUntilMs || !net.IsClient() || !net.IsSimulated()) {
            m_hostDownUntilMs = 0;
            if (net.IsClient() && net.IsSimulated()) InjectHostVitals(false, 0);
            Log("PortProbe: cooptest hostdown ended (the host is up)");
        } else if (now >= m_hostDownNextMs) {
            m_hostDownNextMs = now + 1000.0;
            InjectHostVitals(true, (m_hostDownUntilMs - now) / 1000.0);
        }
    }
    if (m_feedUntilMs <= 0) return;
    if (now > m_feedUntilMs || !net.IsClient() || !net.IsSimulated()) { m_feedUntilMs = 0; m_ghostId = 0; Log("PortProbe: cooptest feed ended"); return; }
    if (now < m_feedNextMs) return;
    m_feedNextMs = now + 100.0;
    InjectSnapshot(m_feedPct, true);
}

// v0.19.0 single-PC tests of the combat path (NetManager's simulation must be on: `sim host 1` / `sim client 1`).
void PortProbe::RunTest(const std::string& arg) {
    std::istringstream in(arg);
    std::string what;
    in >> what;
    what = Lower(what);
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (what == "mycast") {   // v0.20.8 (ME1 WORKLIST_2026-10-31 item 2): a real client's co-op cast, as Alt+N would
        std::string arg;
        in >> arg;
        if (!net.IsClient() || net.IsSimulated()) { Log("PortProbe: cooptest mycast: needs a connected client"); return; }
        const auto& mine = PortCombat::Get().MyPowers();
        int index = -1;
        if (arg.size() == 1 && arg[0] >= '1' && arg[0] <= '9') index = arg[0] - '1';
        else for (size_t i = 0; i < mine.size(); ++i) if (Lower(mine[i]) == Lower(arg)) index = static_cast<int>(i);
        std::string list;
        for (size_t i = 0; i < mine.size(); ++i) list += (i ? ", " : "") + std::to_string(i + 1) + " " + mine[i];
        Log("PortProbe: cooptest mycast " + arg + ": key " + (index >= 0 ? std::to_string(index + 1) : std::string("none")) + " of [" + list + "]");
        if (index < 0) return;
        PortCombat::Get().RequestPower(index);   // logs `PortCombat: Alt+N <power>: asked the host`, or why not
        Log("PortProbe: cooptest mycast: " + PortCombat::Get().LastPowerResult());
        return;
    }
    // ME1 v0.21.7 (ME1 QA's D10 at END80: the probe's fire never fires the host's gun): on a real host, the nearest hostile within
    // 50 m dies by the host's own lethal TakeDamage (XP, Kismet death events), as if the host's Shepard had shot it
    if (what == "hostkill") {
        if (!net.IsHost() || net.IsSimulated()) { Log("PortProbe: cooptest hostkill: needs a real session's host"); return; }
        APawn* target = NearestHostile();
        if (!target) { Log("PortProbe: cooptest hostkill: no hostile pawn within 50 m"); return; }
        const float h = eb.GetHealth(target), s = eb.GetShields(target);
        const bool ok = eb.ApplyDamage(target, std::max(h, 0.0f) + std::max(s, 0.0f) + 1000.0f, eb.PlayerPawn(), nullptr);
        char line[200];
        snprintf(line, sizeof(line), "PortProbe: cooptest hostkill on %s (%.0f health, %.0f shields): TakeDamage %s, now %s", eb.NameWithNumber(target).c_str(),
                 h, s, ok ? "ok" : "FAILED", eb.IsDownOrDead(target) ? "dead" : "still alive");
        Log(line);
        return;
    }
    if (what == "power" || what == "damage" || what == "kill") {
        if (!net.IsHost() || !net.IsSimulated()) { Log("PortProbe: cooptest " + what + ": needs `sim host 1`"); return; }
        APawn* target = NearestHostile();
        if (what == "power") {
            std::string name;
            in >> name;
            APawn* comp = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(1));
            if (!comp) { Log("PortProbe: cooptest power: Player 2 has no squadmate here (inject claim first)"); return; }
            if (Lower(name) == "any" || name.empty()) {
                name.clear();
                for (const auto& pw : PortGame::PowersOf(comp)) if (!pw.passive && pw.rank >= 1.0f) { name = pw.label; break; }
            }
            PowerCastRequestPacket p{};
            p.playerIndex = 1;
            CopyToField(p.powerName, name);
            p.targetNetID = target ? PortCombat::Get().NetIdOf(target) : 0;
            if (target) { const FVector l = eb.Location(target); p.targetX = l.X; p.targetY = l.Y; p.targetZ = l.Z; }
            Log("PortProbe: cooptest power " + name + " at " + (target ? eb.NameWithNumber(target) : std::string("no target")));
            InjectAs(1, p, "power");
            return;
        }
        if (!target) { Log("PortProbe: cooptest " + what + ": no hostile pawn within 50 m"); return; }
        DamageReportPacket p{};
        p.playerIndex = 1;
        p.victimNetID = PortCombat::Get().NetIdOf(target);
        float h = 50.0f, s = 0.0f;
        in >> h >> s;
        p.healthDamage = what == "kill" ? 0.0f : h;
        p.shieldDamage = what == "kill" ? 0.0f : s;
        p.lethal = what == "kill" ? 1 : 0;
        char line[200];
        snprintf(line, sizeof(line), "PortProbe: cooptest %s on %s (%.0f/%.0f health, %.0f shields)", what.c_str(), eb.NameWithNumber(target).c_str(),
                 eb.GetHealth(target), eb.GetMaxHealth(target), eb.GetShields(target));
        Log(line);
        InjectAs(1, p, what.c_str());
        return;
    }
    if (what == "snapshot" || what == "hurt") {
        if (!net.IsClient() || !net.IsSimulated()) { Log("PortProbe: cooptest " + what + ": needs `sim client 1`"); return; }
        if (what == "hurt") {   // a hit of ours on the nearest mirrored hostile: the next reconcile reports it
            float amount = 30.0f;
            in >> amount;
            APawn* target = NearestHostile();
            if (!target) { Log("PortProbe: cooptest hurt: no hostile pawn within 50 m"); return; }
            const float before = eb.GetHealth(target);
            eb.SetHealth(target, std::max(1.0f, before - amount));
            Log("PortProbe: cooptest hurt " + eb.NameWithNumber(target) + ": " + std::to_string(static_cast<int>(before)) + " -> " +
                std::to_string(static_cast<int>(eb.GetHealth(target))));
            return;
        }
        float pct = 100.0f;
        in >> pct;
        InjectSnapshot(pct, false);
        return;
    }
    if (what == "feed") {   // sim client: the host's snapshots for N seconds, 10 a second (as a real host sends)
        if (!net.IsClient() || !net.IsSimulated()) { Log("PortProbe: cooptest feed: needs `sim client 1`"); return; }
        double secs = 10.0;
        float pct = 100.0f;
        in >> secs >> pct;
        m_feedPct = pct;
        m_feedUntilMs = EngineBridge::NowMs() + secs * 1000.0;
        m_feedNextMs = 0;
        Log("PortProbe: cooptest feed for " + std::to_string(static_cast<int>(secs)) + " s at " + std::to_string(static_cast<int>(pct)) + "% health");
        return;
    }
    if (what == "use") {    // use a pawn or actor as the game's Use does: TriggerEventClass(SeqEvent_Used, our pawn)
        std::string tag, result;
        in >> tag >> result;   // v0.20.77 (ME1): `win` / `fail` = a skill game on that placeable won / failed by our pawn
        const std::string want = Lower(tag);
        AActor* target = nullptr;
        for (APawn* p : eb.CollectPawns())
            if (Lower(eb.FNameToString(eb.TagOf(p))) == want || Lower(eb.NameWithNumber(p)) == want) { target = p; break; }
        // v0.19.40 (me2-qa 000555: with two copies the host's window can't be focused for a real Use press): any live actor
        // by tag, name or full path (e.g. SFXPointOfInterest_1 or BioD_...TheWorld.PersistentLevel.SFXPointOfInterest_1),
        // as the game's Use does with our pawn as the instigator. An exact name/tag wins over a path that only contains it.
        if (!target && !want.empty()) {
            AActor* partial = nullptr;
            if (TArray<UObject*>* objs = eb.GObjects()) {
                for (int32_t i = 0; i < objs->Count && !target; ++i) {
                    UObject* o = objs->Data[i];
                    if (!o || !eb.IsA(o, "Actor") || eb.IsPendingKill(o)) continue;
                    const std::string nm = Lower(eb.NameWithNumber(o));
                    if (nm.rfind("default__", 0) == 0) continue;
                    if (nm == want || Lower(eb.FNameToString(eb.TagOf(static_cast<AActor*>(o)))) == want) { target = static_cast<AActor*>(o); break; }
                    if (want.size() > 3) {
                        // v0.21.184 (me2-qa 003493: '...PersistentLevel.SFXPointOfInterest_1' also matched _10.._19 first): an exact full
                        // path wins at once; a path that only contains the text is the fallback
                        const std::string path = Lower(eb.FullPath(o));
                        if (path == want) { target = static_cast<AActor*>(o); break; }
                        if (!partial && path.find(want) != std::string::npos) partial = static_cast<AActor*>(o);
                    }
                }
            }
            if (!target) target = partial;
        }
        UClass* used = eb.FindClass("SeqEvent_Used");
        if (!target || !used || !eb.PlayerPawn()) { Log("PortProbe: cooptest use <tag|name|path>: no such actor here"); return; }
        Log("PortProbe: cooptest use: " + eb.FullPath(target) + " (" + eb.NameWithNumber(eb.ClassOf(target)) + ")");
#if ME_GAME == 1
        // v0.20.77 (ME1 QA's E89-2): a decryption/bypass won or failed, as the skill game's end calls it on the placeable:
        // BioArtPlaceable.OnSkillGameSucceeded / OnSkillGameCanceled(our pawn) fire its SkillGameSuccess / Failed events
        if (result == "win" || result == "fail") {
            if (!eb.IsA(target, "BioArtPlaceable")) { Log("PortProbe: cooptest use ... " + result + ": " + eb.NameWithNumber(target) + " is no BioArtPlaceable"); return; }
            Sdk::Parms::SkillGameResult r{ eb.PlayerPawn() };
            const char* fn = result == "win" ? "OnSkillGameSucceeded" : "OnSkillGameCanceled";
            const bool c = eb.Call(target, fn, "BioArtPlaceable", &r);
            Log(std::string("PortProbe: cooptest use ") + eb.NameWithNumber(target) + " " + result + ": " + fn + (c ? " called" : " NOT found"));
            return;
        }
#endif
        Sdk::Parms::TriggerEventClass t{};
        t.InEventClass = used;
        t.InInstigator = eb.PlayerPawn();
        t.ActivateIndex = -1;
        const bool called = eb.Call(target, "TriggerEventClass", "Actor", &t);
        std::string how = "TriggerEventClass(SeqEvent_Used) " + (called ? "returned " + std::to_string(t.ReturnValue) : std::string("NOT found"));
        // v0.21.190 (me2-qa 003596: POI_Shuttle returned 0 at 138 units after SetTargetable): when the use fires nothing, each
        // Used event of the target says why (enabled, its sequence, counts, re-trigger, distance), and the use modules their
        // state (ME2). 'cooptest use <x> force' then fires each through CheckActivate itself (switched on for that call).
        if (called && t.ReturnValue == 0) {
            const auto& evs = Field<TArray<UObject*>>(target, Sdk::Actor_GeneratedEvents);
            const FVector d = eb.Location(target) - eb.Location(eb.PlayerPawn());
            const float dist = std::sqrt(d.X * d.X + d.Y * d.Y + d.Z * d.Z);
            int nUsed = 0, nForced = 0;
            for (int32_t i = 0; i < evs.Count && i < 64; ++i) {
                UObject* ev = evs.Data[i];
                if (!ev || !eb.IsLiveObject(ev) || !eb.IsA(ev, "SeqEvent_Used")) continue;
                ++nUsed;
                UObject* seq = Field<UObject*>(ev, Sdk::SeqObj_ParentSequence);
                const bool seqOn = seq && eb.IsLiveObject(seq) && (Field<uint32_t>(seq, Sdk::Sequence_Flags) & Sdk::Sequence_bEnabled);
                uint32_t& flags = Field<uint32_t>(ev, Sdk::SeqEvent_Flags);
                const bool on = (flags & Sdk::SeqEvent_bEnabled) != 0;
                char line[400];
                snprintf(line, sizeof(line), "PortProbe: cooptest use: %s: enabled %d, sequence %s %s, fired %d of %d (0 = no limit), "
                         "re-trigger %.2f s (last at %.2f), who %u, distance %.0f (InteractDistance %.0f), aim %d",
                         eb.FullPath(ev).c_str(), on ? 1 : 0, seq ? eb.NameWithNumber(seq).c_str() : "-", seqOn ? "on" : "OFF",
                         Field<int32_t>(ev, Sdk::SeqEvent_TriggerCount), Field<int32_t>(ev, Sdk::SeqEvent_MaxTriggerCount),
                         Field<float>(ev, Sdk::SeqEvent_ReTriggerDelay), Field<float>(ev, Sdk::SeqEvent_ActivationTime),
                         static_cast<unsigned>(Field<uint8_t>(ev, Sdk::SeqEvent_WhoTriggers)), dist,
                         Field<float>(ev, Sdk::SeqEventUsed_InteractDistance),
                         (Field<uint32_t>(ev, Sdk::SeqEventUsed_Flags) & Sdk::SeqEventUsed_bAimToInteract) ? 1 : 0);
                Log(line);
                if (result == "force") {
                    if (!on) flags |= Sdk::SeqEvent_bEnabled;
                    const bool f = PortGame::ActivateEvent(ev, target, eb.PlayerPawn(), nullptr, 0);
                    if (!on) flags &= ~Sdk::SeqEvent_bEnabled;
                    if (f) ++nForced;
                    Log(std::string("PortProbe: cooptest use force: CheckActivate ") + (f ? "fired " : "refused ") + eb.NameWithNumber(ev));
                }
            }
            how += ", " + std::to_string(nUsed) + " Used event(s) on it";
            if (result == "force") how += ", " + std::to_string(nForced) + " forced";
#if ME_GAME == 2
            const auto& mods = Field<TArray<UObject*>>(target, Sdk::Actor_Modules);
            for (int32_t i = 0; i < mods.Count && i < 16; ++i) {
                UObject* m = mods.Data[i];
                if (!m || !eb.IsLiveObject(m) || !eb.IsA(m, "SFXSimpleUseModule")) continue;
                char line[200];
                snprintf(line, sizeof(line), "PortProbe: cooptest use: %s targetable %d, use range %.0f",
                         eb.NameWithNumber(m).c_str(), (Field<uint32_t>(m, Sdk::SelectionModule_Flags) & Sdk::SelectionModule_bTargetable) ? 1 : 0,
                         Field<float>(m, Sdk::SimpleUse_UseRange));
                Log(line);
            }
#endif
        }
        // An NPC: the game's Use then asks its AI to start what talking to it starts (BioAiController.PlayerActivate fires
        // the pawn's BioSeqEvt_OnPlayerActivate events).
        AController* ai = eb.IsA(target, "Pawn") ? eb.ControllerOf(static_cast<APawn*>(target)) : nullptr;
        if (ai && eb.IsA(ai, "BioAiController")) {
            Sdk::Parms::PlayerActivate pa{ eb.PlayerPawn(), 0 };
            const bool c2 = eb.Call(ai, "PlayerActivate", "BioAiController", &pa);
            how += std::string(", PlayerActivate ") + (c2 ? "returned " + std::to_string(pa.ReturnValue) : std::string("NOT found"));
        }
#if ME_GAME == 1
        // v0.20.76 (ME1 QA's 000930, census E89-1): an ME1 placeable's use fires its BioSeqEvt_ArtPlaceableUsed events from its
        // behavior's OnArtPlaceableUsed(User, ToState) event (called natively by the use); the probe calls it the same way
        if (eb.IsA(target, "BioArtPlaceable")) {
            UObject* beh = Field<UObject*>(target, Sdk::ArtPlaceable_Behavior);
            if (beh && eb.IsLiveObject(beh) && eb.IsA(beh, "BioArtPlaceableBehavior")) {
                Sdk::Parms::ArtPlaceableUsed u{ eb.PlayerPawn(), {} };
                const bool c3 = eb.Call(beh, "OnArtPlaceableUsed", "BioArtPlaceableBehavior", &u);
                how += std::string(", OnArtPlaceableUsed ") + (c3 ? "called" : "NOT found");
            } else how += ", no placeable behavior";
        }
#endif
        Log("PortProbe: cooptest use " + eb.NameWithNumber(target) + ": " + how);
        return;
    }
    if (what == "claim" || what == "roster") {   // claim: sim host, Player 2 claims; roster: sim client, the host's roster gives it to us
        std::string which;
        in >> which;
        uint8_t id = PortGame::IdFromName(which);
        if (!id) {   // "any": the first squadmate here a player could take (squad member, else a hub squadmate)
            for (APawn* p : PortGame::SquadMembers()) if (p != eb.PlayerPawn() && PortSquad::Get().Identify(p)) { id = PortSquad::Get().Identify(p); break; }
            if (!id) for (APawn* p : eb.CollectPawns()) if (PortGame::IsHubSquadmate(p) || PortGame::IsHubBody(p)) { id = PortSquad::Get().Identify(p); break; }
        }
        const PortGame::SquadInfo* info = PortGame::Info(id);
        if (!info) { Log("PortProbe: cooptest " + what + ": no squadmate here"); return; }
        if (what == "claim") {
            if (!net.IsHost() || !net.IsSimulated()) { Log("PortProbe: cooptest claim: needs `sim host 1`"); return; }
            SelectSquadmateRequestPacket p{};
            p.requestedSquadmate = static_cast<SquadmateID>(id);
            Log(std::string("PortProbe: cooptest claim: Player 2 claims ") + info->name);
            InjectAs(1, p, "claim");
        } else {
            if (!net.IsClient() || !net.IsSimulated()) { Log("PortProbe: cooptest roster: needs `sim client 1`"); return; }
            // "roster <which> [claim]": the host offers <which> (with "any": every squadmate here) and gives us [claim]
            // (default the same one; another id tests a claim the host's squad here doesn't have).
            std::string claimArg;
            in >> claimArg;
            const uint8_t claim = claimArg.empty() ? id : PortGame::IdFromName(claimArg);
            SquadRosterResponsePacket p{};
            p.inMission = 1;
            if (Lower(which) == "any" || which.empty()) {
                for (APawn* m : PortGame::SquadMembers()) {
                    const uint8_t mid = PortSquad::Get().Identify(m);
                    if (mid && p.availableSquadCount < 8) p.availableSquad[p.availableSquadCount++] = static_cast<SquadmateID>(mid);
                }
            }
            if (p.availableSquadCount == 0) { p.availableSquadCount = 1; p.availableSquad[0] = static_cast<SquadmateID>(id); }
            p.claimedByPlayer[1] = static_cast<SquadmateID>(claim);
            p.slotConnected[0] = p.slotConnected[1] = 1;
            CopyToField(p.playerNames[0], "Host");
            CopyToField(p.playerNames[1], net.LocalName());
            const PortGame::SquadInfo* ci = PortGame::Info(claim);
            Log(std::string("PortProbe: cooptest roster: the host offers ") + std::to_string(p.availableSquadCount) + " and gives us " + (ci ? ci->name : "nobody"));
            InjectAs(0, p, "roster");
        }
        return;
    }
    if (what == "stream") {  // "<package> [off|hide]": stream a level in (visible) or out, as the game's streaming does; hide: loaded, not shown (v0.20.103)
        std::string pkg, off;
        in >> pkg >> off;
        Sdk::FNameRaw n{};
        // v0.19.75 (ME2 000725: a stream at the main menu crashed the game at MassEffect2.exe+0xb17c6): only a level this world lists
        if (Lower(eb.MapName()) == "entrymenu") { Log("PortProbe: cooptest stream: refused at the main menu"); return; }
        if (pkg.empty() || !eb.StreamingLevelName(pkg, n) || !eb.PC()) { Log("PortProbe: cooptest stream <package> [off]: this world (" + eb.MapName() + ") lists no streaming level " + pkg); return; }
        const bool hide = Lower(off) == "hide";
        const bool on = Lower(off) != "off" && !hide;
        Sdk::Parms::UpdateLevelStreaming u{ n, (on || hide) ? 1u : 0u, on ? 1u : 0u, 0u };
        const bool called = eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
        Log("PortProbe: cooptest stream " + pkg + (hide ? " hidden (loaded)" : on ? " in" : " out") + ": " + (called ? "called" : "NOT found") + " (state now " +
            std::to_string(eb.StreamingLevelState(pkg)) + ")");
        return;
    }
#if ME_GAME == 1
    // v0.21.312 (me1-qa 003715: two timing faults of 003707 that a plain run rarely meets). "settle [ms]": the host waits this long (60)
    // before it sends a fired level event; set just before the Mako exit, 900 puts the send after the camp has become a hub.
    // "latescene <ms> <part of the matinee's path>" (v0.21.345; client; "latescene 0" = off): PortScenes::LateSceneTick
    // "holdlate [ms]": a client's story talks found from now on (a new level's) are held this much later than usual (0), so the level
    // starts one by itself first.
    if (what == "latescene") {
        double ms = 0;
        std::string filter;
        if (!(in >> ms)) ms = 0;
        in >> filter;
        PortScenes::Get().ProbeLateScene(std::min(20000.0, std::max(0.0, ms)), ms > 0 ? filter : std::string());
        return;
    }
    if (what == "latetalk") {   // v0.21.412 (E249-1): client: a host talk's start is applied this much after its word (0 = normal), so our body is taken first
        double ms = 0;
        if (!(in >> ms)) ms = 0;
        ms = std::min(20000.0, std::max(0.0, ms));
        PortScenes::Get().ProbeLateTalk(ms);
        Log("PortProbe: cooptest latetalk: " + std::to_string(static_cast<int>(ms)) + " ms (0 = normal)");
        return;
    }
    if (what == "settle" || what == "holdlate") {
        const bool settle = what == "settle";
        const double normal = settle ? 60.0 : 0.0;
        double ms = normal;
        if (!(in >> ms)) ms = normal;   // v0.21.313: from the rest of the line (arg still holds the command's own name, 003724)
        ms = std::min(10000.0, std::max(normal, ms));
        if (settle) PortKismet::Get().ProbeSettle(ms); else PortScenes::Get().ProbeHoldLate(ms);
        Log("PortProbe: cooptest " + what + ": " + std::to_string(static_cast<int>(ms)) + " ms" + (settle ? " (60 = normal)" : " (0 = normal)"));
        return;
    }
#endif
    if (what == "hidepawn") {   // ME2 v0.21.129 (me2-qa, the 15 Dec YMIR mech): our nearest hostile hidden on this copy only (Actor.SetHidden),
        // as a late spawn missed the host's UnHide; PortCombat's ME2 show path should show it 3 s later while the host's is shown
        APawn* target = NearestHostile();
        if (!target) { Log("PortProbe: cooptest hidepawn: no hostile within 5000 units"); return; }
        Sdk::Parms::SetHidden hdn{ 1u };
        const bool called = eb.Call(target, "SetHidden", "Actor", &hdn);
        Log(std::string("PortProbe: cooptest hidepawn ") + eb.Name(target) + ": SetHidden(true) " + (called ? "called" : "NOT found") + "; bHidden now " +
            ((Field<uint32_t>(target, Sdk::Actor_HiddenFlags) & Sdk::Actor_bHidden) ? "1" : "0"));
        return;
    }
    if (what == "enemyfire") {   // sim client: the host's nearest hostile fired N shots at us
        int shots = 3;
        in >> shots;
        APawn* target = NearestHostile();
        if (!net.IsClient() || !net.IsSimulated() || !target) { Log("PortProbe: cooptest enemyfire: needs `sim client 1` and a hostile near"); return; }
        EnemyFirePacket p{};
        p.count = 1;
        p.entries[0].netID = PortCombat::Get().NetIdOf(target);
        p.entries[0].shots = static_cast<uint8_t>(std::max(1, std::min(shots, 32)));
        const FVector at = eb.Location(eb.PlayerPawn());
        p.entries[0].hitX = at.X; p.entries[0].hitY = at.Y; p.entries[0].hitZ = at.Z + 40.0f;
        Log("PortProbe: cooptest enemyfire: " + eb.NameWithNumber(target) + " fires " + std::to_string(p.entries[0].shots) + " at us");
        InjectAs(0, p, "enemyfire");
        return;
    }
    if (what == "kismet") {   // sim client: "<filter> [uses]": the host fired that event once more
        std::string filter, uses;
        in >> filter >> uses;
        if (!net.IsClient() || !net.IsSimulated()) { Log("PortProbe: cooptest kismet: needs `sim client 1`"); return; }
        PortWorld::Get().OnHostMapAnnounced(eb.MapName());
        if (!PortKismet::Get().ProbeHostFire(filter, Lower(uses) == "uses")) Log("PortProbe: cooptest kismet: no event matches '" + filter + "'");
        return;
    }
    if (what == "hostevent") {   // sim client: "<full event path>": the host fired it (R1.3: one in a level not loaded here)
        std::string path;
        in >> path;
        if (!net.IsClient() || !net.IsSimulated() || path.empty()) { Log("PortProbe: cooptest hostevent <path>: needs `sim client 1`"); return; }
        PortWorld::Get().OnHostMapAnnounced(eb.MapName());
        KismetEventPacket p{};
        p.triggerCount = 1;
        CopyToField(p.path, path);
        p.pathHash = Fnv1a32(p.path);
        Log("PortProbe: cooptest hostevent " + path);
        InjectAs(0, p, "hostevent");
        return;
    }
    if (what == "dooropen") {   // v0.20.68 (ME1 QA's O5 scout: an elevator car's closed door blocked the walk in): "<name|nearest> [0|1]"
        std::string name;
        int state = 1;
        in >> name >> state;
        APawn* me = eb.PlayerPawn();
        const FVector here = me ? eb.Location(me) : FVector();
        std::vector<std::pair<float, PortGame::DoorInfo>> nearDoors;
        for (const auto& d : PortGame::Doors()) nearDoors.push_back({ (eb.Location(d.door) - here).Size(), d });
        std::sort(nearDoors.begin(), nearDoors.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        std::string list;
        for (size_t i = 0; i < nearDoors.size() && i < 6; ++i)
            list += (list.empty() ? "" : ", ") + eb.NameWithNumber(nearDoors[i].second.door) + " " + std::to_string(static_cast<int>(nearDoors[i].first)) +
                    " units (state " + std::to_string(nearDoors[i].second.state) + ")";
        Log("PortProbe: cooptest dooropen: nearest doors: " + (list.empty() ? std::string("none") : list));
        AActor* pick = nullptr;
        for (const auto& [dist, d] : nearDoors)
            if (Lower(name) == "nearest" ? true : Lower(eb.NameWithNumber(d.door)) == Lower(name)) { pick = d.door; break; }
        if (!pick) { Log("PortProbe: cooptest dooropen <name|nearest> [0|1]: no door '" + name + "'"); return; }
        const bool ok = PortGame::SetDoorState(pick, static_cast<uint8_t>(state ? 1 : 0));
        Log("PortProbe: cooptest dooropen " + eb.NameWithNumber(pick) + " -> " + (state ? "open" : "closed") + ": " + (ok ? "SetState ok" : "REFUSED"));
        return;
    }
    if (what == "door") {     // sim client: "<door name> <state>": the host's door is in that state
        std::string name;
        int state = 1;
        in >> name >> state;
        if (!net.IsClient() || !net.IsSimulated()) { Log("PortProbe: cooptest door: needs `sim client 1`"); return; }
        PortWorld::Get().OnHostMapAnnounced(eb.MapName());
        for (const auto& d : PortGame::Doors()) {
            if (Lower(name) == "any" ? (d.state > 1 || d.state == state) : Lower(eb.NameWithNumber(d.door)) != Lower(name)) continue;
            struct { DoorStateHeader h; DoorStateEntry e; } pkt{};
            pkt.h.count = 1;
            pkt.e.doorNetID = Fnv1a32(eb.FullPath(d.door, 16).c_str());
            pkt.e.state = static_cast<uint8_t>(state);
            std::vector<uint8_t> bytes(sizeof(DoorStateHeader) + sizeof(DoorStateEntry));
            memcpy(bytes.data(), &pkt.h, sizeof(DoorStateHeader));
            memcpy(bytes.data() + sizeof(DoorStateHeader), &pkt.e, sizeof(DoorStateEntry));
            std::string why;
            Log("PortProbe: cooptest door: the host's " + eb.NameWithNumber(d.door) + " is " + std::to_string(state) + " (ours " + std::to_string(d.state) + ")");
            if (!net.InjectPacket(0, bytes, why)) Log("PortProbe: cooptest door refused: " + why);
            return;
        }
        Log("PortProbe: cooptest door: no door '" + name + "' here");
        return;
    }
    if (what == "lend") {   // host / sim host: "<slot> [seconds] [reason]" | "off": lend a squadmate to the story
        std::string rest;
        std::getline(in, rest);
        while (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
        PortBorrow::Get().ProbeLend(rest);
        return;
    }
    if (what == "story") { PortBorrow::Get().ProbeStory(); return; }
    if (what == "hub") {     // v0.19.12 (Track 3 item 3): "[list [filter] | press <filter> | req <filter> | answer yes|no]" hub uses sorted by effect
        std::string rest;
        std::getline(in, rest);
        while (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
        PortKismet::Get().ProbeHub(rest);
        return;
    }
    if (what == "usepress") { PortBorrow::Get().ProbeUsePress(); Log("PortProbe: cooptest usepress: the host's Use counts as pressed now"); return; }   // H1
    if (what == "census") {   // R1.4: fighting pawns, ids, spawner keys; v0.20.70: "hold on|off"
        std::string sub, onoff;
        in >> sub >> onoff;
        if (Lower(sub) == "hold") {
            PortCensus::Get().SetHoldRooms(Lower(onoff) != "off");
            Log(std::string("PortProbe: cooptest census hold ") + (PortCensus::Get().HoldRooms() ? "on: missing host enemies' rooms aren't shown (stand-ins stay)" : "off"));
            return;
        }
        PortCensus::Get().ProbeCensus();
        return;
    }
    if (what == "medigel") {                                             // R5: set the squad's medi-gel to <n>
        float want = 0; in >> want;
        const float before = PortGame::SquadMedigel();
        const bool ok = before >= 0 && PortGame::SpendMedigel(before - want);
        Log("PortProbe: cooptest medigel: " + std::to_string(before) + " -> " + std::to_string(PortGame::SquadMedigel()) + (ok ? "" : " (failed)"));
        return;
    }
    if (what == "gameover") { PortRevive::Get().ProbeGameOver(); return; }   // v0.19.33: host: the co-op death and game over
    if (what == "down") { PortRevive::Get().ProbeDown(); return; }       // R5 (sim host): Shepard down as from a lethal hit
    if (what == "revive") {                                              // R5 (sim host): Player 2 revives him with medi-gel
        ReviveRequestPacket r{};
        r.playerIndex = 1;
        r.method = 1;
        InjectAs(1, r, "revive");
        return;
    }
    if (what == "hostdown") {   // R5 (sim client): the host's vitals say he is down, every second for N s (as a real host)
        if (!net.IsClient() || !net.IsSimulated()) { Log("PortProbe: cooptest hostdown: needs `sim client 1`"); return; }
        double secs = 20; in >> secs;
        m_hostDownUntilMs = EngineBridge::NowMs() + secs * 1000.0;
        m_hostDownNextMs = 0;
        Log("PortProbe: cooptest hostdown for " + std::to_string(static_cast<int>(secs)) + " s");
        return;
    }
    if (what == "askrevive") { PortRevive::Get().RequestRevive("probe, as the overlay button"); return; }   // R5 (sim client)
    if (what == "spawncopy" || what == "ghost") {   // R1.4 (and R2): a copy of the nearest hostile from its archetype
        APawn* src = NearestHostile();
        UObject* arch = src ? Field<UObject*>(src, Sdk::Object_ObjectArchetype) : nullptr;
        if (!src || !arch) { Log("PortProbe: cooptest " + what + ": no hostile with an archetype within 50 m"); return; }
        const FVector at = eb.Location(src) + FVector(250.0f, 0.0f, 0.0f);
        if (what == "spawncopy") {
            std::string how;
            APawn* copy = PortCensus::Get().SpawnCopy(arch, PortGame::ActorTypeOf(src), at, eb.Rotation(src).Yaw, &how);
            // v0.20.67: on its source's side, as a stand-in is (ME1: its squad's faction)
            if (const PortGame::StandInSupport* ss = PortGame::GetStandInSupport(); copy && ss && ss->side && ss->join) {
                const std::string side = ss->side(src);
                how += "; side '" + side + "': " + (side.empty() ? std::string("none") : ss->join(copy, side));
            }
            if (const PortGame::StandInSupport* ss = PortGame::GetStandInSupport(); ss && ss->describe) {
                Log("PortProbe: cooptest spawncopy: the source " + eb.NameWithNumber(src) + ": " + ss->describe(src));
                if (copy) Log("PortProbe: cooptest spawncopy: the copy " + eb.NameWithNumber(copy) + ": " + ss->describe(copy));
            }
            Log("PortProbe: cooptest spawncopy of " + eb.NameWithNumber(src) + " (archetype " + eb.FullPath(arch, 12) + "): " +
                (copy ? eb.NameWithNumber(copy) + ", " : std::string("FAILED, ")) + how);
            return;
        }
        // ghost (sim client): the host has one more of these, 250 units away; its info arrives at once (as the host's
        // answer would). Run `cooptest feed` so the snapshots carry it; after 3 s the census makes a stand-in.
        if (!net.IsClient() || !net.IsSimulated()) { Log("PortProbe: cooptest ghost: needs `sim client 1`"); return; }
        m_ghostId = 0xC0FFEE01u;
        m_ghostPos[0] = at.X; m_ghostPos[1] = at.Y; m_ghostPos[2] = at.Z;
        m_ghostYaw = eb.Rotation(src).Yaw;
        EnemyInfoPacket info{};
        info.netID = m_ghostId;
        info.flags = EnemyInfoFlags::Combat;
        info.x = at.X; info.y = at.Y; info.z = at.Z;
        info.yaw = m_ghostYaw;
        CopyToField(info.cls, eb.Name(eb.ClassOf(src)));
        CopyToField(info.archetype, PortCensus::InfoArchetype(src));   // v0.20.65: as the host sends it
        CopyToField(info.source, "probe ghost");
        Log("PortProbe: cooptest ghost: the host has one more " + std::string(eb.Name(eb.ClassOf(src))) + " (id " + std::to_string(m_ghostId) + ")");
        InjectAs(0, info, "ghost info");
        return;
    }
    if (what == "seqchain") {   // v0.19.128 (O1, ME2): "<op filter>": its sequence chain and the root's nested sequences
        std::string filter;
        in >> filter;
        PortScenes::Get().ProbeChain(filter);
        return;
    }
    if (what == "ops" || what == "fireop" || what == "opstart") {   // R1 scene ops: "[filter]" | "<filter> [input]"
        std::string filter;
        int input = -1;
        in >> filter >> input;
        if (filter == "-") filter.clear();
        if (what == "ops") PortScenes::Get().ProbeList(filter);
        else if (what == "fireop") PortScenes::Get().ProbeFire(filter, input < 0 ? 0 : input);
        else PortScenes::Get().ProbeInjectStart(filter, input);
        return;
    }   // what the story does with each squad member now
    if (what == "talkskip") {   // v0.21.396 (ME2 v0.21.318): n lines of our own running talk skipped in one tick; stops at a wheel with no reply queued ('reply <n>' first), a refusal or the end
        int n = 1;
        in >> n;
        n = std::clamp(n, 1, 30);
        std::string how;
        int done = 0;
        for (; done < n; ++done) {
            PortGame::ConvState c;
            if (!PortGame::ReadConversation(c) || !c.active || c.ended || !c.conv) { how += " no talk runs"; break; }
            if (c.replies.size() >= 2 && c.selected < 0 && Field<int32_t>(c.conv, Sdk::Conversation_DelayedReplyChoice) < 0) { how += " a wheel at entry " + std::to_string(c.entry); break; }
            Sdk::Parms::BoolReturn sk{ 0 };
            const bool called = EngineBridge::Get().Call(c.conv, "SkipNode", "BioConversation", &sk);
            how += " " + std::to_string(c.entry) + (!called ? " FAILED" : sk.ReturnValue ? " ok" : " refused");
            if (!called || !sk.ReturnValue) break;
        }
        PortGame::ConvState c;
        const bool runs = PortGame::ReadConversation(c) && c.active && !c.ended;
        Log("Probe: cooptest talkskip " + std::to_string(n) + ": " + std::to_string(done) + " skipped (entry, answer:" + how + "); now " +
            (runs ? "talk " + std::to_string(c.resRef) + " at entry " + std::to_string(c.entry) : std::string("no talk")));
        return;
    }
    if (what == "vote") {   // sim host: Player 2 votes for reply N (1-based, as the keys) on our open wheel
        int reply = 1;
        in >> reply;
        // v0.20.8 (ME1 WORKLIST_2026-10-31 item 1): on a real client, our own vote (now, or `arm`ed for the next vote)
        if (net.IsClient() && !net.IsSimulated()) {
            std::string mode;
            in >> mode;
            Log("PortProbe: cooptest vote " + std::to_string(reply) + (mode.empty() ? "" : " " + mode) + " (client): " +
                PortTalk::Get().ClientProbeVote(reply, Lower(mode) == "arm"));
            return;
        }
        if (!net.IsHost() || !net.IsSimulated()) { Log("PortProbe: cooptest vote: needs `sim host 1` (or a real client: vote <n> [arm])"); return; }
        DialogueVotePacket p{};
        if (reply < 1 || reply > kMaxDialogueReplies || !PortTalk::Get().OpenVote(p.conversationResRef, p.entry)) {
            Log("PortProbe: cooptest vote: no open vote here (a conversation wheel with 2+ replies, voting on) or reply not 1..6");
            return;
        }
        p.reply = static_cast<uint8_t>(reply - 1);
        Log("PortProbe: cooptest vote: Player 2 votes for reply " + std::to_string(reply));
        InjectAs(1, p, "vote");
        return;
    }
    if (what == "pick") {   // sim client: the host picked reply N at our current wheel
        int reply = 0;
        in >> reply;
        PortGame::ConvState c;
        if (!net.IsClient() || !net.IsSimulated()) { Log("PortProbe: cooptest pick: needs `sim client 1`"); return; }
        if (!PortGame::ReadConversation(c)) { Log("PortProbe: cooptest pick: no conversation here"); return; }
        DialogueChoicePacket p{};
        p.kind = 0;
        p.seq = 777;
        p.conversationResRef = c.resRef;
        p.entry = c.entry;
        p.reply = reply;
        Log("PortProbe: cooptest pick " + std::to_string(reply) + " at entry " + std::to_string(c.entry) + " (" + std::to_string(c.replies.size()) + " on the wheel)");
        InjectAs(0, p, "pick");
        return;
    }
    if (what == "wheel") {  // a wheel pick of ours the way the keys make it (SelectResponse through ProcessEvent)
        UObject* mode = nullptr;
        for (int m = 0; m < 16 && !mode; ++m) if (PortGame::IsConversationMode(m)) mode = PortGame::GameModeObject(m);
        if (!mode) { Log("PortProbe: cooptest wheel: no conversation game mode object"); return; }
        Sdk::Parms::NoParms n{};
        const bool called = eb.Call(mode, "SelectResponse", "SFXGameModeConversation", &n);
        Log("PortProbe: cooptest wheel: SelectResponse on " + eb.NameWithNumber(mode) + (called ? " called" : " NOT found"));
        return;
    }
#if ME_GAME == 1
    if (what == "opening") {   // v0.21.405, host: "on|off"
        std::string v; in >> v;
        PortSave::Get().ProbeOpening(Lower(v) != "off");
        return;
    }
#endif
    if (what == "cantsave") {   // v0.19.9 (D2), host: "on|off": saves for clients are refused as if the game said no
        std::string v; in >> v;
        PortSave::Get().ProbeCantSave(Lower(v) != "off");
        return;
    }
    if (what == "spot") {   // v0.19.9 (D2), host: the last save's spot and the join hold; v0.19.11: "mark" remembers Shepard's spot
        std::string sub;
        in >> sub;
        if (Lower(sub) == "mark") {
            APawn* me = eb.PlayerPawn();
            if (!me) { Log("PortProbe: cooptest spot mark: no player pawn"); return; }
            const FVector at = eb.Location(me);
            m_markPos[0] = at.X; m_markPos[1] = at.Y; m_markPos[2] = at.Z;
            m_markYaw = eb.Rotation(me).Yaw;
            m_markMap = eb.MapName();
            m_markSet = true;
            char b[200];
            snprintf(b, sizeof(b), "PortProbe: cooptest spot mark: %s at (%.0f, %.0f, %.0f) on %s; 'cooptest goto mark' comes back here",
                     eb.NameWithNumber(me).c_str(), at.X, at.Y, at.Z, m_markMap.c_str());
            Log(b);
        }
        PortSave::Get().ProbeSpot();
        return;
    }
    if (what == "camera") { PortWorld::Get().ProbeCamera(); return; }   // v0.19.11 (Track 3 item 8)
    if (what == "blackscreen") {   // v0.19.11: "[show|hide]": our game's black screen handler, its state, Show/Hide
        std::string how;
        in >> how;
        PortWorld::Get().ProbeBlackScreen(Lower(how));
        return;
    }
    if (what == "hostscene") {   // v0.19.11 (sim client): "<s> [black] [up <units>] | off": the host's cutscene with a camera
        std::string tok;
        double secs = 10.0;
        float up = 400.0f;
        m_sceneBlack = false;
        bool off = false;
        while (in >> tok) {
            tok = Lower(tok);
            if (tok == "off") off = true;
            else if (tok == "black") m_sceneBlack = true;
            else if (tok == "up") in >> up;
            else secs = std::atof(tok.c_str());
        }
        if (!net.IsClient() || !net.IsSimulated()) { Log("PortProbe: cooptest hostscene needs 'sim client 1' first"); return; }
        if (off) { m_sceneUntilMs = 1; return; }   // ends on the next tick
        FVector at; FRotator r; float fov = 70.0f;
        if (!eb.GetCameraPOV(at, r, fov)) { Log("PortProbe: cooptest hostscene: no camera of ours to start from"); return; }
        // as the host: our map, then its scene with a camera 'up' units above ours looking down a little
        LevelTransitionPacket lp{};
        CopyToField(lp.mapName, eb.MapName());
        InjectAs(0, lp, "hostscene map");
        m_scenePos[0] = at.X; m_scenePos[1] = at.Y; m_scenePos[2] = at.Z + up;
        m_scenePitch = -6000; m_sceneYaw = r.Yaw; m_sceneFov = fov > 10.0f ? fov : 70.0f;
        m_sceneUntilMs = EngineBridge::NowMs() + std::max(1.0, secs) * 1000.0;
        m_sceneNextMs = 0;
        char b[200];
        snprintf(b, sizeof(b), "PortProbe: cooptest hostscene: %.0f s, the host's camera %.0f units above ours%s (map %s)", std::max(1.0, secs), up,
                 m_sceneBlack ? ", the host's black screen up" : "", eb.MapName().c_str());
        Log(b);
        return;
    }
    if (what == "goto") {   // v0.19.11: "mark": Shepard (our player pawn) back to the spot of 'cooptest spot mark' (P4-7)
        std::string sub;
        in >> sub;
        APawn* me = eb.PlayerPawn();
        if (Lower(sub) != "mark") { Log("PortProbe: cooptest goto mark (after 'cooptest spot mark')"); return; }
        if (!m_markSet) { Log("PortProbe: cooptest goto mark: no mark yet ('cooptest spot mark' first)"); return; }
        if (!me) { Log("PortProbe: cooptest goto mark: no player pawn"); return; }
        if (m_markMap != eb.MapName())
            Log("PortProbe: cooptest goto mark: the mark was made on " + m_markMap + ", this is " + eb.MapName() + "; trying anyway");
        const FVector from = eb.Location(me);
        bool ok = false;
        float upUsed = 0;
        for (float up : { 0.0f, 40.0f, 150.0f }) {   // the mark itself first, then a little higher (encroaching geometry)
            Sdk::Parms::SetLocation loc{ { m_markPos[0], m_markPos[1], m_markPos[2] + up }, 0 };
            if (eb.Call(me, "SetLocation", "Actor", &loc) && loc.ReturnValue) { ok = true; upUsed = up; break; }
        }
        if (ok) {
            if (UObject* pc = eb.PC()) Field<FRotator>(pc, Sdk::Actor_Rotation).Yaw = m_markYaw;   // the view faces as it did
        }
        const FVector to = eb.Location(me);
        char b[220];
        snprintf(b, sizeof(b), "PortProbe: cooptest goto mark: %s (moved %.0f units, now %.0f from the mark%s)",
                 ok ? "OK" : "SetLocation REFUSED", (to - from).Size(),
                 (to - FVector(m_markPos[0], m_markPos[1], m_markPos[2])).Size(), upUsed > 0 ? ", placed a little higher" : "");
        Log(b);
        PortSave::Get().ProbeSpot();
        return;
    }
    if (what == "weapon") {   // v0.19.10 (item 9): "<whose 0-2> list | <weapon class>": that player's weapon packet, as its game sends it
        std::string who, w;
        in >> who >> w;
        if (Lower(who) == "me") {   // our own pawn (host: Shepard; client: the squadmate we control) switches, as the player does it
            APawn* mine = net.IsClient() && PortSquad::Get().PossessedPawn() ? PortSquad::Get().PossessedPawn() : eb.PlayerPawn();
            const bool ok = mine && !w.empty() && eb.EquipWeaponByClass(mine, w);
            Log("PortProbe: cooptest weapon me: " + (mine ? eb.NameWithNumber(mine) : std::string("no pawn")) + (ok ? " switches to " : " has no ") + w);
            return;
        }
        const int whose = who.empty() || !isdigit(static_cast<unsigned char>(who[0])) ? -1 : atoi(who.c_str());
        APawn* pawn = whose == 0 ? PortSquad::Get().LocalShepard() : whose > 0 && whose < kMaxPlayers ? PortSquad::Get().PawnForSlot(static_cast<uint8_t>(whose)) : nullptr;
        if (whose < 0 || whose >= kMaxPlayers || w.empty()) { Log("PortProbe: cooptest weapon <whose 0-2> list | <weapon class>, or weapon me <weapon class>"); return; }
        if (Lower(w) == "list") {
            if (!pawn) pawn = eb.PlayerPawn();
            UObject* inv = pawn ? Field<UObject*>(pawn, Sdk::Pawn_InvManager) : nullptr;
            std::string names;
            UObject* item = inv && !eb.IsPendingKill(inv) ? Field<UObject*>(inv, Sdk::InvManager_InventoryChain) : nullptr;
            for (int guard = 0; item && guard < 32; ++guard, item = Field<UObject*>(item, Sdk::Inventory_Next))
                if (!eb.IsPendingKill(item) && eb.IsA(item, "Weapon")) names += std::string(names.empty() ? "" : ", ") + eb.Name(eb.ClassOf(item));
            Log("PortProbe: cooptest weapon: " + (pawn ? eb.NameWithNumber(pawn) : std::string("no pawn")) + " holds " +
                (pawn ? eb.WeaponClassName(pawn) : std::string("-")) + "; its weapons: " + (names.empty() ? "none" : names));
            return;
        }
        CompanionWeaponPacket p{};
        p.playerIndex = static_cast<uint8_t>(whose);
        CopyToField(p.weaponClass, w);
        if (net.IsHost() && net.IsSimulated() && whose > 0) { Log("PortProbe: cooptest weapon: Player " + std::to_string(whose + 1) + " says its squadmate holds " + w); InjectAs(static_cast<uint8_t>(whose), p, "weapon"); }
        else if (net.IsClient() && net.IsSimulated()) { Log("PortProbe: cooptest weapon: the host says " + std::string(whose == 0 ? "its Shepard" : "Player " + std::to_string(whose + 1) + "'s squadmate") + " holds " + w); InjectAs(0, p, "weapon"); }
        else Log("PortProbe: cooptest weapon: needs `sim host 1` (whose 1-2) or `sim client 1` (whose 0-2)");
        return;
    }
    if (what == "intro") {   // v0.19.13 (Track 3 item 4): "[state | open | hold | ready <2|1|0> | without | confirm [m1 m2] | cancel | screen | launch <tag> [tag] | off]"
        std::string rest;
        std::getline(in, rest);
        PortIntro::Get().Probe(rest);
        return;
    }
    if (what == "react") {   // v0.20.23 (ME1, 000599): "[<tag|name> [code]]": counts, or play a hit reaction on that pawn here
        std::string rest;
        std::getline(in, rest);
        PortReact::Get().Probe(rest);
        return;
    }
    if (what == "loops") {   // v0.19.80 (ME2, ME3 v0.18.28 A2): "[release <pawn name>]" looping matinees playing here
        std::string rest;
        std::getline(in, rest);
        PortScenes::Get().ProbeLoops(rest);
        return;
    }
    if (what == "castfx") {   // v0.19.16 (Track 3 item 5): "<tag> <power> [nearest|<tag>|none] [real|noflag|noswallow] | list | end"
        std::string rest;
        std::getline(in, rest);
        PortCastFx::Get().Probe(rest);
        return;
    }
    if (what == "squadmenu") {   // v0.19.14 (Track 3 item 10): "[show | refresh | rank <power> [1|2] | use <weapon class>]"
        std::string rest;
        std::getline(in, rest);
        PortRanks::Get().Probe(rest);
        return;
    }
    if (what == "helm") {    // v0.19.152: the galaxy map's helm: [state | ask | release]
        std::string rest;
        std::getline(in, rest);
        while (!rest.empty() && rest.front() == ' ') rest.erase(rest.begin());
        PortHelm::Get().Probe(rest);
        return;
    }
    if (what == "loot") {    // v0.19.12 (Track 3 item 1): "[list [all] | take <n> | ask <n> | hide <n> | taken <n>]" pickups through the host
        std::string rest;
        std::getline(in, rest);
        PortLoot::Get().Probe(rest);
        return;
    }
    if (what == "regen") {   // v0.19.10 (Track 3 item 7): "[watch <s> | hurt <n> | set <delay> <refill>]" the slow co-op regen
        std::string rest;
        std::getline(in, rest);
        PortRegen::Get().Probe(rest);
        return;
    }
    Log("PortProbe: cooptest cantsave on|off | spot | castfx <tag> <power> [nearest|<tag>|none] [real|noflag|noswallow] | castfx list|end | squadmenu [open|close|abilities|gear|outfits|outfit [<id>]|loadout [<group> <weapon>]|show|refresh|rank <power> [1|2]|use <weapon class>] | loot [list [all]|take <n>|ask <n>|hide <n>|taken <n>] | hub [list [filter]|press <filter>|req <filter>|answer yes|no] | regen [watch <s>|hurt <n> [watch <s>]|down [watch <s>] (host)|set <delay> <refill>] | weapon <whose> list|<class> | weapon me <class> | power <name|any> | damage <health> [shields] | kill | snapshot [health%] | hurt <amount> | pick <n> | wheel | feed <s> [health%] | use <tag> | vote <n> [arm] (a real client: our vote) | mycast <1..4|power> (a real client) | lend <slot> [s] [why] | lend off | story | ops [filter] | fireop <filter> [input] | opstart <filter> [input] | census | spawncopy | ghost | hostevent <path> | down | gameover | revive | askrevive | hostdown <s> | medigel <n>");
}

void PortProbe::Run(const std::string& line) {
    const size_t sp = line.find(' ');
    const std::string cmd = Lower(line.substr(0, sp));
    std::string arg = sp == std::string::npos ? std::string() : line.substr(sp + 1);
    while (!arg.empty() && (arg.back() == ' ' || arg.back() == '\r')) arg.pop_back();
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();

    if (cmd == "host") {                        // "[port] [password]"
        std::istringstream in(arg);
        int port = GameInfo::kDefaultPort;
        std::string password;
        if (!(in >> port) || port < 1024 || port > 65535) port = GameInfo::kDefaultPort;
        in >> password;
        Log("PortProbe: host on UDP " + std::to_string(port) + " -> " + (net.StartHost(static_cast<uint16_t>(port), password) ? "started" : "FAILED"));
    }
    else if (cmd == "join") {                   // "[ip] [port] [password]" (defaults to 127.0.0.1)
        std::istringstream in(arg);
        std::string ip, password;
        int port = GameInfo::kDefaultPort;
        in >> ip;
        if (!(in >> port) || port < 1024 || port > 65535) port = GameInfo::kDefaultPort;
        in >> password;
        if (ip.empty()) ip = "127.0.0.1";
        if (net.IsActive() && !net.IsSimulated()) { Log("PortProbe: join refused: a session is already active (send leave first)"); return; }
        Log("PortProbe: join " + ip + ":" + std::to_string(port) + " as '" + net.LocalName() + "' -> " +
            (net.Connect(ip, static_cast<uint16_t>(port), password, net.LocalName()) ? "connecting" : "FAILED"));
    }
    else if (cmd == "setting") {                // v0.20.15 (ME1 QA's check B, 000526): "<name> on|off" for shared host settings, before `host`
        std::istringstream in(arg);
        std::string name, word;
        in >> name >> word;
        const std::string w = Lower(word);
        const bool on = w == "on" || w == "true" || w == "yes" || w == "1";
        CoopSettings& c = GameState::Get().Settings();
        struct B { const char* n; std::atomic<bool>* v; } bools[] = { { "steamNetworking", &c.steamNetworking }, { "steamJoinable", &c.steamJoinable },
                                                                     { "dialogueVoting", &c.dialogueVoting }, { "enemyStandIns", &c.enemyStandIns },
                                                                     { "galaxyView", &c.galaxyView },   // v0.19.148 (ME2 QA, P147-2)
                                                                     { "noPauseInCoop", &c.noPauseInCoop },   // v0.21.32 (ME1 QA: the 17 Nov pause-menu crash)
                                                                     { "downedRagdoll", &c.downedRagdoll } };   // ME1 v0.21.225 (me1-qa: DownPoseLE1's row 5)
        std::string now;
        for (auto& s : bools) if (name == s.n) { s.v->store(on); now = s.v->load() ? "on" : "off"; }
        Log("PortProbe: setting " + arg + ": " + (!now.empty() ? "set, now " + now + (net.IsActive() && name.compare(0, 5, "steam") == 0 ? " (a session is running: takes effect at the next host/join)" : "")
                                                                : std::string("unknown (steamNetworking, steamJoinable, dialogueVoting, enemyStandIns, galaxyView, noPauseInCoop, downedRagdoll)")));
    }
    else if (cmd == "padpress") {   // v0.20.67 (ME1 QA: no controller on Runt), as ME3's BodyProbe padpress: "<Back+A|Back+DPadUp|...> [ms]"
        std::istringstream in(arg);
        std::string combo; long ms = 300;
        in >> combo >> ms;
        uint16_t mask = 0;
        bool ok = !combo.empty();
        size_t pos = 0;
        while (ok && pos <= combo.size()) {
            const size_t plus = combo.find('+', pos);
            uint16_t b = 0;
            ok = ParsePadButton(combo.substr(pos, plus == std::string::npos ? std::string::npos : plus - pos), b) && b != 0;
            mask |= b;
            if (plus == std::string::npos) break;
            pos = plus + 1;
        }
        if (!ok || ms < 50 || ms > 10000) { Log("PortProbe: padpress <Back+A|Back+DPadUp|Back+Start|...> [50-10000 ms]"); }
        else {
            Gamepad::Get().Simulate(mask, EngineBridge::NowMs() + static_cast<double>(ms));
            Log("PortProbe: padpress " + combo + ": held " + std::to_string(ms) + " ms (simulated, through the polled pad state)");
        }
    }
    else if (cmd == "leave" || cmd == "stophost") { net.Disconnect(); Log("PortProbe: " + cmd + " done"); }
    else if (cmd == "netstatus") {
        const NetRole role = net.Role();
        Log(std::string("PortProbe: netstatus role=") + (role == NetRole::Host ? "host" : role == NetRole::Client ? "client" : "none") +
            (net.IsSimulated() ? " (simulated)" : "") + " slot=" + std::to_string(net.MySlot()) + " handshaken=" + (net.IsHandshaken() ? "1" : "0") +
            " clients=" + std::to_string(net.ConnectedClientCount()) + " rtt=" + std::to_string(net.RoundTripMs()) + "ms name='" + net.LocalName() +
            "' map='" + eb.MapName() + "' inMission=" + (eb.InMission() ? "1" : "0"));
    }
    else if (cmd == "sim") {                    // "host [n]" | "client [slot]" | "off"
        std::istringstream in(arg);
        std::string mode;
        int n = 1;
        in >> mode >> n;
        mode = Lower(mode);
        std::string why;
        if (mode == "off") net.StopSimulation("probe");
        else if (mode == "host" || mode == "client") {
            if (!net.StartSimulation(mode == "host" ? NetRole::Host : NetRole::Client, static_cast<uint8_t>(n), why)) Log("PortProbe: sim refused: " + why);
        } else Log("PortProbe: sim host [clients] | sim client [slot] | sim off");
    }
    else if (cmd == "inject") {                 // see PacketInject.hpp
        if (arg.empty() || Lower(arg) == "help") { Log(std::string("PortProbe: inject usage:\n") + InjectHelp()); return; }
        InjectSpec spec;
        for (const DlcInfo& d : InstalledDlc()) spec.selfDlc.emplace_back(d.name, d.tocCrc);
        if (APawn* me = eb.PlayerPawn()) {
            const FVector l = eb.Location(me);
            spec.haveSelfPos = true;
            spec.selfPos[0] = l.X; spec.selfPos[1] = l.Y; spec.selfPos[2] = l.Z;
            spec.selfYaw = eb.Rotation(me).Yaw;
        }
        std::string why;
        if (!BuildInjectPacket(arg, spec, why) || !net.InjectPacket(spec.fromSlot, spec.bytes, why)) Log("PortProbe: inject refused: " + why);
    }
    else if (cmd == "claim") {                  // "<name|id|any|none>"
        PortSquad& sq = PortSquad::Get();
        const std::string want = Lower(arg);
        uint8_t pick = 0;
        if (want == "any") {
            for (const auto& s : PortGame::SquadTable()) if (!sq.IsClaimed(s.id) && sq.FindCompanion(s.id)) { pick = s.id; break; }
            if (!pick) { Log("PortProbe: claim any: no unclaimed squadmate in this world"); return; }
        } else if (want != "none" && want != "release") {
            pick = PortGame::IdFromName(want);
            if (!pick) { Log("PortProbe: claim <name|id|any|none>: unknown '" + arg + "'"); return; }
        }
        if (!net.IsClient()) { Log("PortProbe: claim refused: only a client claims squadmates"); return; }
        sq.RequestClaim(pick);
        const PortGame::SquadInfo* info = PortGame::Info(pick);
        Log(std::string("PortProbe: claim ") + (info ? info->name : "release") + " requested");
    }
    else if (cmd == "chat") PortHud::Get().SendChat(arg);
    else if (cmd == "opnet") OpNet::Probe(arg);   // v0.19.119 (census #4): on|off|status|dump <filter>
    else if (cmd == "netsim" || cmd == "fakeclient") NetManager::Get().ProbeNet(cmd, arg);   // ME1 v0.21.151 (automation item 6, me3-code 98a9892e)
    else if (cmd == "stuck") StuckWatch::Probe(arg);   // ME1 v0.21.147 (automation item 2): on|off|status
    else if (cmd == "statenet") StateNet::Probe(arg);   // ME1 v0.21.147 (automation item 1): on|off|status|dump <filter>|diverge
    else if (cmd == "ping") PortHud::Get().Ping("probe");
    else if (cmd == "getsave") PortSave::Get().RequestHostSave(true);
    else if (cmd == "coopload") {               // "<career> <file>": EngineBridge::LoadSaveFile, the way a client loads the host's save
        std::istringstream in(arg);
        std::string career, file;
        in >> career >> file;
        if (file.empty()) { Log("PortProbe: coopload <career> <file.pcsav>|newest"); return; }
        // ME1 v0.21.183 (me1-qa: n19's nightly saves with `savenew`, whose number grows every run): `newest` takes the career folder's
        // most recently written .pcsav
        if (file == "newest") {
            std::error_code ec;
            const std::filesystem::path dir = std::filesystem::path(SaveGameDirectoryW()) / std::filesystem::path(std::wstring(career.begin(), career.end()));
            std::filesystem::file_time_type best{};
            std::string pick;
            for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                if (!it->is_regular_file(ec) || it->path().extension() != ".pcsav") continue;
                const auto t = it->last_write_time(ec);
                if (!ec && (pick.empty() || t > best)) { best = t; pick = it->path().filename().string(); }
            }
            if (pick.empty()) { Log("PortProbe: coopload " + career + " newest: no .pcsav in that career's folder"); return; }
            Log("PortProbe: coopload " + career + " newest: " + pick);
            file = pick;
        }
        Log(std::string("PortProbe: coopload ") + career + "/" + file + " -> " + (eb.LoadSaveFile(career, file) ? "called" : "FAILED"));
    }
    else if (cmd == "coop") {                   // every module's state, one line each
        PortSquad::Get().ProbeStatus();
        PortRegen::Get().Probe("");
        PortBorrow::Get().ProbeInfo();
        PortCombat::Get().ProbeList();
        PortTalk::Get().ProbeInfo();
        PortRanks::Get().ProbeInfo();
        PortScenes::Get().ProbeInfo();
        PortWorld::Get().ProbeDoors();
        PortPlot::Get().ProbeInfo(arg);
        PortKismet::Get().ProbeList("#counts");
    }
    else if (cmd == "coopkismet") PortKismet::Get().ProbeList(arg);   // "[filter]": the events this world has, with counts
    else if (cmd == "coopwatch") { PortKismet::Get().SetWatch(Lower(arg) != "off"); Log("PortProbe: coopwatch " + std::string(Lower(arg) != "off" ? "on" : "off")); }
    else if (cmd == "coopplot") PortPlot::Get().ProbeInfo(arg);        // "[bool|int <index>]"
    else if (cmd == "cooptest") RunTest(arg);
    else if (cmd == "rejoin") PortRejoin::Get().Probe(Lower(arg));   // D34: status|offer|press (client)
    else if (cmd == "solo") PortSolo::Get().Probe(Lower(arg));   // on|off|pause|resume|here|down|getup on|getup off|status (host)
    else if (cmd == "cooptalk" && Lower(arg) == "endstale") PortTalk::Get().ProbeEndStale();   // v0.21.53
    else if (cmd == "help") {
        Log("PortProbe: co-op commands: host [port] [pw], join <ip> [port] [pw], leave, netstatus, sim host [n]|client [slot]|off, "
            "inject <packet> k=v, claim <name|id|any|none>, chat <text>, ping, getsave, coop, coopkismet [filter], coopwatch on|off, "
            "coopplot [bool|int n], cooptest power <name|any> | damage <health> [shields] | kill (sim host: as Player 2), "
            "cooptest snapshot [health%] | hurt <amount> (sim client: as the host's data), cooptest spot [mark] | goto mark | camera | blackscreen [show|hide] | "
            "hostscene <s> [black] [up <units>] | off (v0.19.11), cooptest intro [state|open|hold|ready n|without|confirm|cancel|screen|launch <tag> [tag]|off|notready <s>] (v0.19.13). "
            "Stage 1 probes follow:");
        PortGame::ProbeRun(line);
    }
    else PortGame::ProbeRun(line);
}

} // namespace ME3Coop
