#include "StateReport.hpp"

#include <cstdio>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "EngineBridge.hpp"
#include "StateNet.hpp"
#include "StuckWatch.hpp"
#include "Util/Validation.hpp"
#include "SdkLayout.hpp"
#include "CombatSync.hpp"
#include "SquadManager.hpp"
#include "CutsceneWatch.hpp"
#include "MissionIntro.hpp"
#include "WorldSync.hpp"
#include "KismetSync.hpp"

namespace ME3Coop {
using namespace Sdk;

namespace {
constexpr double kCycleMs = 2000.0;     // a full pass at most this often (StateNet wants a refresh within kRefreshMs)
constexpr int kPerTick = 6;             // actors reported per tick
constexpr size_t kMaxTargets = 160;

int32_t PerMille(float v, float max) {
    if (v < 0.0f || max <= 0.0f) return -1;
    const float r = v / max;
    return static_cast<int32_t>((r > 1.0f ? 1.0f : r) * 1000.0f + 0.5f);
}
} // namespace

StateReport& StateReport::Get() { static StateReport s; return s; }

void StateReport::Rebuild() {
    m_targets.clear();
    m_next = 0;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    SquadManager& sm = SquadManager::Get();
    // players' bodies, by slot (the same slot is the same player on every screen)
    for (uint8_t s = 0; s < kMaxPlayers; ++s) {
        const bool there = s == 0 || (net.IsHost() ? net.IsSlotReady(s) : (s == net.MySlot() || sm.ClaimOf(s) != SquadmateID::None));
        if (!there) continue;
        APawn* p = sm.PawnForSlot(s);
        // v0.21.34 (me3-qa 001951: "DIVERGE player1 location ... 10304 apart" through the fall lend, the client reporting its
        // Shepard copy's spot at the landing): while the host's story has our squadmate, our PlayerController holds the host's
        // Shepard copy; our body for the comparison is the lent squadmate, as on the host
        if (net.IsClient() && s == net.MySlot() && sm.ClientLent()) p = sm.FindCompanion(sm.ClaimOf(s));
        if (p) m_targets.push_back({p, "player" + std::to_string(s), 0});
    }
    auto isPlayerBody = [&](APawn* p) { for (const Target& t : m_targets) if (t.kind == 0 && t.pawn == p) return true; return false; };
    // unclaimed squadmates (SFXPawn_Henchman); a claimed one is a player body above
    for (APawn* p : eb.CollectPawns()) {
        if (m_targets.size() >= kMaxTargets) break;
        if (!CombatSync::IsFriendly(p) || isPlayerBody(p)) continue;
        const SquadmateID who = sm.IdentifySquadmate(p);
        if (who == SquadmateID::None) continue;
        bool claimed = false;
        for (uint8_t s = 1; s < kMaxPlayers; ++s) if (sm.ClaimOf(s) == who) claimed = true;
        if (claimed) continue;
        m_targets.push_back({p, "squad." + std::to_string(static_cast<int>(who)), 1});
    }
    // the host's enemies and NPCs, by CombatSync's net id (the same id on every screen for a matched pawn)
    // v0.21.142 (me3-qa 003736: "DIVERGE SFXPawn_EDI#5de2e29b present host=1 client=missing" on Lev001): outside a mission CombatSync
    // sends no snapshot, so a client can never have the host's ids; the squad is compared above by name
    if (net.IsHost() && !eb.InMission()) return;
    CombatSync& cs = CombatSync::Get();
    for (auto& [id, pawn] : cs.BuildLocalIndex()) {
        if (m_targets.size() >= kMaxTargets) break;
        if (!pawn || isPlayerBody(pawn)) continue;
        if (net.IsClient() && !cs.HostHas(id)) continue;     // ours only: hidden here by CombatSync, not a host enemy
        char tail[16];
        snprintf(tail, sizeof(tail), "#%08x", id);
        m_targets.push_back({pawn, std::string(eb.Name(eb.ClassOf(pawn))) + tail, 2});
    }
}

void StateReport::ReportOne(const Target& t) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = t.pawn;
    if (!eb.IsLiveObject(p) || eb.IsPendingKill(p)) return;   // gone since the list was built: not reported (Present goes stale)
    // v0.21.88 (me3-qa 003087: "DIVERGE player1 health host=0/0 client=4/274" while that player was down): a client's own
    // squadmate never goes down here (the mod's 1-HP floor; the host's copy is the one down, and our vitals say so), so our body
    // reads as down while the host's vitals say we are
    const bool dead = eb.IsDownOrDead(p) || (t.kind == 0 && NetManager::Get().IsClient() && t.name == "player" + std::to_string(NetManager::Get().MySlot()) &&
                                             SquadManager::Get().MyVitals().downed);
    const std::string& n = t.name;
    if (t.kind != 0) {
        if (dead) { StateNet::Report(n, StateNet::Field::Health, 0, -1); return; }   // a corpse's lifetime differs per screen
        StateNet::Report(n, StateNet::Field::Present, 1);
    }
    const FVector at = eb.Location(p);
    // v0.21.29 (me3-qa 001928: "DIVERGE player0 location ... 484 apart" for the whole of a goto walk, converged on arrival): the two
    // screens sample a moving pawn up to ~2 s apart, so a walk reads as hundreds of units. A location is reported only while the
    // pawn is about still (moved < 60 units/s since our last sample of it); both screens see the move, so both hold their last
    // still position and compare again once it stops. Speed from our own samples (a puppet's Velocity may stay 0).
    const double now = EngineBridge::NowMs();
    auto& last = m_lastAt[n];
    const double dt = now - last.ms;
    const bool still = last.ms > 0 && dt > 0 && dt < 10000.0 && (at - last.at).Size() / (dt / 1000.0) < 60.0;
    last.at = at;
    last.ms = now;
    // v0.21.47 (me3-qa 002076: "DIVERGE player0 location ... 657 apart" 9 s into the container-fall matinee, the host's value its
    // spot before the scene, the client's its copy where the scene left it): no location while a scene plays on this screen,
    // a client's while the host is in a cinematic, or a pawn a matinee moves (PHYS_Interpolating), as the ports do (v0.21.151/152).
    // Both screens then keep their last pre-scene values, which age out together.
    WorldSync& ws = WorldSync::Get();
    const bool sceneHere = ws.LocalCinematic() || ws.LocalConversationRunning() || CutsceneWatch::LocalSceneRunning() ||
                           (NetManager::Get().IsClient() && ws.HostInCinematic()) || Field<uint8_t>(p, Actor_Physics) == PHYS_Interpolating;
    if (still && !sceneHere) StateNet::ReportLocation(n, at.X, at.Y, at.Z);
    StateNet::Report(n, StateNet::Field::Hidden, (Field<uint32_t>(p, Actor_Flags25C) & Actor_bHidden) ? 1 : 0);
    // v0.21.60 (me3-qa 002393: "DIVERGE player0 health host=2/0 client=2/1000"; 11 Dec 01:09 host=200/1000 client=1000/1000): a
    // client's copy of the host's Shepard keeps its own health and shields by design. What its player sees is the list, which
    // shows the host's vitals: compare those.
    const PlayerVitalsEntry* hv = (NetManager::Get().IsClient() && t.kind == 0 && n == "player0") ? SquadManager::Get().HostShepardVitals() : nullptr;
    if (hv) StateNet::Report(n, StateNet::Field::Health, PerMille(hv->health, hv->healthMax), PerMille(hv->shields, hv->shieldsMax));
    else StateNet::Report(n, StateNet::Field::Health, dead ? 0 : PerMille(eb.GetHealth(p), eb.GetMaxHealth(p)),
                          dead ? 0 : PerMille(eb.GetShields(p), eb.GetMaxShields(p)));   // v0.21.88: a downed body's shields are 0 on every screen
    if (t.kind != 0) return;
    // v0.21.61 (me3-qa 002401: "DIVERGE player0 weapon host=none client=shotgun" on the mission failure screen): the game takes a
    // dead Shepard's weapon; a client's copy only lies there with its own. No stance or weapon compare for a dead Shepard.
    if (n == "player0" && (NetManager::Get().IsClient() ? SquadManager::Get().HostShepardDead() : (dead && !SquadManager::Get().HostDowned()))) return;
    StateNet::Report(n, StateNet::Field::Crouch, (Field<uint32_t>(p, Pawn_Flags574) & Pawn_bIsCrouched) ? 1 : 0);
    // v0.21.42 (me3-qa 002025: "DIVERGE player0 cover host=1,8,0 client=1,0,0" for the whole stay in cover): b was the exact
    // ECoverAction (Engine.txt #9620), but a copy on the other screen gets only "aiming/firing" and takes LeanRight or PopUp from
    // it (PuppetFx), so the owner's idle peeks (7-9), blind fire (1, 2, 6), lean side and turns never match. b is now 1 while
    // the pawn leans, pops up or fires blind out of cover (CA_BlindLeft..CA_BlindUp, 1..6), else 0.
    // v0.21.210: the copy gets its player's own action now, so b is the ECoverAction again for 1..6; idle peeks and turns stay 0.
    if (eb.IsA(p, "BioPawn")) {
        const uint8_t action = Field<uint8_t>(p, BioPawn_CoverAction);
        StateNet::Report(n, StateNet::Field::Cover, Field<uint8_t>(p, BioPawn_CoverType), ((action >= 1 && action <= 6) || action == CoverAction_Aimback) ? action : 0);
    }
    // v0.21.24 (me3-qa 001881: player0 weapon host none / client rifle through the arrival scenes and the Grunt talk, converged
    // as the talk ended): scenes and conversations hold or drop weapons on each screen's own Kismet; not compared then, and
    // no weapon is one value (0, "none") on both sides
    // v0.21.235 (U28-1): that was a fault of ours (the client drew Shepard's weapon again in every scene): Shepard's is compared in scenes again
    if (n != "player0" && (WorldSync::Get().LocalCinematic() || WorldSync::Get().LocalConversationRunning() || CutsceneWatch::LocalSceneRunning())) return;
    const std::string weapon = eb.WeaponClassName(p);
    if (weapon.empty()) StateNet::Report(n, StateNet::Field::Weapon, 0);
    else StateNet::ReportText(n, StateNet::Field::Weapon, weapon);
}

void StateReport::ObserveStuck() {
    using StuckWatch::Kind;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    // v0.21.252 (E188-1): the host's plain game mode (9 = a menu, also while a scene's cinematic mode is on); only he reports the name, so
    // it is never compared. MissionIntro::InMapTick reads it
    if (NetManager::Get().IsHost() && eb.InGame()) StateNet::Report("gui.player1", StateNet::Field::Mode, eb.CurrentGameMode());
    // v0.21.26 (me3-qa 001902: "STUCK loading for 57 s" through the client's intro: the chapter save's reload, the squad screen,
    // the covered loadout wait): our own mission intro is a screen of the launch, not a stuck player
    // v0.21.27 (me3-qa 001919: "STUCK menu for 20 s (our mission intro ...; host: cinematic)": a menu while the host is in a scene
    // counts, by StuckWatch's rule for ME2's pre-mission screens): our intro follows the host's launch, so it mirrors the host's
    // mode (same kind and id: never stuck); Menu only while the host's mode is unknown
    if (MissionIntro::Get().ClientIntroBusy()) {
        int32_t host[3] = {0, 0, 0};
        if (StateNet::PeerValue(kSlotHost, "mode.player1", StateNet::Field::Mode, host))
            StuckWatch::Observe(static_cast<Kind>(host[0]), static_cast<uint32_t>(host[1]), "our mission intro, following the host's launch");
        else StuckWatch::Observe(Kind::Menu, 0, "our mission intro (load, squad screen, loadout wait)");
        return;
    }
    if (!eb.InGame() || !me || !eb.WorldSettled()) { StuckWatch::Observe(Kind::Loading, 0, eb.InGame() ? "world settling" : "no world or pawn"); return; }
    if (eb.IsLiveObject(me) && (eb.IsDownOrDead(me) || SquadManager::Get().DownHere())) { StuckWatch::Observe(Kind::Dead, 0, ""); return; }
    const int mode = eb.CurrentGameMode();   // EGameModes: 0 Default, 3/4/5 wheels, 7 Conversation, 8 Cinematic, 9 GUI, 11-13 galaxy
    if (UObject* conv = WorldSync::Get().LocalTalk()) {
        UObject* data = Field<UObject*>(conv, ConvController_ConvData);
        std::string name = data && eb.IsLiveObject(data) ? std::string(eb.Name(data)) : std::string();
        for (char& c : name) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        StuckWatch::Observe(Kind::Conversation, name.empty() ? 0u : Fnv1a32(name.c_str()), "conversation " + (name.empty() ? std::string("?") : name) +
                            ", game mode " + std::to_string(mode));
        return;
    }
    // v0.21.48 (me3-qa 002082: "STUCK cinematic for 20 s (game mode 8, a scene here ...; host: none)" through our own ~80 s Flux
    // drink): a local hub use of ours (KismetSync group 1: drinks, dances, terminals) is our own scene, run here only by design
    if (KismetSync::Get().LocalHubUseRunning()) { StuckWatch::Observe(Kind::None, 0, ""); return; }
    if (mode == 8 || WorldSync::Get().LocalCinematic() || CutsceneWatch::LocalSceneRunning()) {
        StuckWatch::Observe(Kind::Cinematic, 0, "game mode " + std::to_string(mode) + (WorldSync::Get().LocalCinematic() ? ", cinematic mode" : "") +
                            (CutsceneWatch::LocalSceneRunning() ? ", a scene here" : ""));
        return;
    }
    if (mode == 7) { StuckWatch::Observe(Kind::Conversation, 0, "conversation game mode with no conversation"); return; }
    if (mode == 9 || (mode >= 11 && mode <= 13)) { StuckWatch::Observe(Kind::Menu, 0, "game mode " + std::to_string(mode)); return; }
    // v0.21.50 (me3-qa 002136: "STUCK menu for 20 s (spectating the host (no squadmate claimed) ...; host: conversation" while we
    // watched the host's Liara talk, its wheel open ~30 s): watching the host's hub scene follows the host's screen, so it mirrors
    // the host's mode (same kind and id: never stuck while the host isn't); Menu only while the host's mode is unknown
    if (NetManager::Get().IsClient() && CutsceneWatch::Get().HubWatching()) {
        int32_t host[3] = {0, 0, 0};
        if (StateNet::PeerValue(kSlotHost, "mode.player1", StateNet::Field::Mode, host))
            StuckWatch::Observe(static_cast<Kind>(host[0]), static_cast<uint32_t>(host[1]), "watching the host's hub scene");
        else StuckWatch::Observe(Kind::Menu, 0, "watching the host's hub scene (the host's mode unknown)");
        return;
    }
    // v0.21.85 (me3-qa 003070: "STUCK menu for 430 s (the mod's input lock with our claimed squadmate not possessed here (a hub
    // walks it as a body) ...; host: conversation" while the host's Sur'Kesh scenes had Liara lent): while the host's story has our
    // squadmate we watch the host's screen by design, so it mirrors the host's mode, as watching a hub scene does (the lend's own
    // lines say how long it took)
    if (NetManager::Get().IsClient() && SquadManager::Get().ClientLent()) {
        int32_t host[3] = {0, 0, 0};
        if (StateNet::PeerValue(kSlotHost, "mode.player1", StateNet::Field::Mode, host))
            StuckWatch::Observe(static_cast<Kind>(host[0]), static_cast<uint32_t>(host[1]), "our squadmate lent to the host's story");
        else StuckWatch::Observe(Kind::Menu, 0, "our squadmate lent to the host's story (the host's mode unknown)");
        return;
    }
    if (eb.InputLockedByUs()) {
        // a client that claimed nobody watches the host on purpose (not stuck); down/grabbed is the mod's hold
        // v0.21.85 (15 Dec people session note 1: "STUCK menu for 393 s (the mod's input lock ...)" read as the cause while the game
        // sat in movie mode 10): the line names the game mode too
        const std::string gm = ", game mode " + std::to_string(mode);
        if (NetManager::Get().IsClient() && !SquadManager::Get().PossessedPawn() && !SquadManager::Get().MyVitals().downed)
            StuckWatch::Observe(Kind::Menu, 0, (SquadManager::Get().ClaimOf(NetManager::Get().MySlot()) != SquadmateID::None
                ? std::string("the mod's input lock with our claimed squadmate not possessed here")
                : std::string("spectating the host (no squadmate claimed)")) + gm);
        else StuckWatch::Observe(Kind::InputOff, 0, "the mod's input lock (down or grabbed)" + gm);
        return;
    }
    if (UObject* pc = eb.PC()) {
        const uint8_t ignoreMove = Field<uint8_t>(pc, PC_bIgnoreMoveInput);
        const bool cinemaMove = (Field<uint32_t>(pc, PC_Flags77C) & PC_bCinemaDisableInputMove) != 0;
        if (ignoreMove || cinemaMove) {
            StuckWatch::Observe(Kind::OrphanInput, 0, "move input off (IgnoreMoveInput " + std::to_string(ignoreMove) + (cinemaMove ? ", cinema move off" : "") +
                                ") with no scene, conversation or menu; game mode " + std::to_string(mode));
            return;
        }
        // v0.21.36 (automation item 2, open since v0.21.25): a black screen or camera fade left on with no scene, conversation,
        // load or menu (the N3/E1 cases WorldSync lifts at a scene's end; this one says so when nothing lifts it). The game's
        // BioSFHandler_BlackScreen (WorldSync::BlackScreenUp: mode TurnBlackOn/FadeToBlack, alpha > 0.5) or the camera's
        // FadeAmount > 0.9 (the HUD draws at 1 - FadeAmount).
        float alpha = 0.0f;
        int bsMode = -1;
        const bool black = WorldSync::Get().BlackScreenUp(&alpha, &bsMode);
        UObject* cam = Field<UObject*>(pc, PC_PlayerCamera);
        const float fade = (cam && eb.IsLiveObject(cam)) ? Field<float>(cam, Camera_FadeAmount) : 0.0f;
        if (black || fade > 0.9f) {
            char d[160];
            snprintf(d, sizeof(d), "%s (black screen mode %d alpha %.2f, camera fade %.2f) with no scene, conversation or menu; game mode %d",
                     black ? "black screen up" : "camera faded out", bsMode, alpha, fade, mode);
            StuckWatch::Observe(Kind::OrphanFade, 0, d);
            return;
        }
    }
    StuckWatch::Observe(Kind::None, 0, "");
}

// v0.21.46 (me3-qa 9 Dec, automation round: rows A.1/V2113-a and V2115-1, no combat HUD on a client while the host's scene is only
// mirrored there): each change of whether our HUD draws (its bShowHUD and the level's Kismet HUD switch) is logged, with the game
// mode, the host's cinematic state and our own scene/conversation, so a recipe can waitfor it and read when it changed
static void HudWatch() {
    static int s_last = -1;
    static uint64_t s_epoch = 0;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.InGame() || !eb.WorldSettled()) return;
    if (eb.WorldEpoch() != s_epoch) { s_epoch = eb.WorldEpoch(); s_last = -1; }
    UObject* pc = eb.PC();
    UObject* hud = pc && eb.IsLiveObject(pc) ? Field<UObject*>(pc, PC_myHUD) : nullptr;
    if (!hud || !eb.IsLiveObject(hud) || !eb.IsA(hud, "HUD")) return;
    UObject* wi = eb.WorldInfo();
    const bool kismet = !(wi && eb.IsLiveObject(wi) && eb.IsA(wi, "BioWorldInfo")) || (Field<uint32_t>(wi, BioWorldInfo_Flags9C8) & BioWorldInfo_bKismetShowHUD) != 0;
    const bool show = (Field<uint32_t>(hud, HUD_Flags5A4) & HUD_bShowHUD) != 0;
    const int st = (show ? 1 : 0) | (kismet ? 2 : 0);
    if (st == s_last) return;
    const bool first = s_last < 0;
    s_last = st;
    WorldSync& ws = WorldSync::Get();
    const bool local = CutsceneWatch::LocalSceneRunning() || ws.LocalConversationRunning();
    Log(std::string("StateReport: HUD ") + (first ? "at world start: " : "now ") + (st == 3 ? "drawn" : "hidden") + " (bShowHUD " + (show ? "1" : "0") +
        ", Kismet HUD switch " + (kismet ? "1" : "0") + "); game mode " + std::to_string(eb.CurrentGameMode()) +
        ", host in a cinematic " + (ws.HostInCinematic() ? "yes" : "no") + ", our own scene/conversation " + (local ? "yes" : "no") +
        (NetManager::Get().IsClient() && ws.HostInCinematic() && !local ? " (the host's scene is only mirrored here)" : ""));
}

void StateReport::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    // v0.21.25 (automation item 2): our player's state to StuckWatch every tick in a session (also while a world settles)
    // v0.21.85 (me3-qa 003070: "STUCK conversation for 370 s" on Sur'Kesh counted from the CIC talk on the Normandy, the run going on
    // through the load and the mission intro): a new world starts a new run once it has settled (a load's own run keeps its length)
    static uint64_t s_stuckEpoch = 0;
    if (eb.WorldSettled() && eb.WorldEpoch() != s_stuckEpoch) { s_stuckEpoch = eb.WorldEpoch(); StuckWatch::Reset(); }
    if (net.IsActive()) { ObserveStuck(); HudWatch(); }
    StuckWatch::Tick();
    // v0.21.85 (me3-qa 003070: "DIVERGE squad.1 present host=missing client=1" on Sur'Kesh's opening walk): the gate was each
    // screen's own InMission, false on the host there (its Shepard is a NonCombat pawn) but true on a client that plays combat
    // Liara, so only the client reported. Both now report in any pawn section (SquadManager::PawnSection: a mission, or a
    // non-combat section whose squadmates are pawns), which every screen reads the same.
    if (!net.IsActive() || !eb.InGame() || !eb.WorldSettled() || !SquadManager::Get().PawnSection()) { m_targets.clear(); return; }
    const double now = EngineBridge::NowMs();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); m_targets.clear(); m_cycleMs = 0; m_lastAt.clear(); }
    if (m_next >= m_targets.size()) {
        if (now < m_cycleMs) return;
        m_cycleMs = now + kCycleMs;
        Rebuild();
    }
    for (int i = 0; i < kPerTick && m_next < m_targets.size(); ++i) ReportOne(m_targets[m_next++]);
}

} // namespace ME3Coop
