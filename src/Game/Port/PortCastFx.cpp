#include "PortCastFx.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <unordered_map>

#include "Core/Log.hpp"
#include "Core/GameInfo.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "PortCombat.hpp"
#include "PortGame.hpp"
#include "PortHooks.hpp"
#include "PortSquad.hpp"

namespace ME3Coop {

namespace PortHooks {
std::atomic<uint32_t> g_powerCastName{ 0xFFFFFFFFu };
std::atomic<uint32_t> g_onImpactName{ 0xFFFFFFFFu };
std::atomic<uint32_t> g_effectUnapplyName{ 0xFFFFFFFFu };
std::atomic<int> g_fakeScripts{ 0 };
void OnPowerCast(UObject* pawn, void* parms) { PortCastFx::Get().OnPowerCast(pawn, parms); }
bool SwallowFakeImpact(UObject* script, bool unapply, const void* parms) { return PortCastFx::Get().SwallowFakeImpact(script, unapply, parms); }
}

namespace PortGame {
static const CastSupport*& CastSlot() { static const CastSupport* s = nullptr; return s; }
const CastSupport* GetCastSupport() { return CastSlot(); }
void RegisterCastSupport(const CastSupport* support) { CastSlot() = support; }
}

using namespace Sdk;

namespace {
constexpr double kFakeLifeMs = 75000.0;      // a buff's EffectUnapply comes at its end: swallowed until then
constexpr double kReportAfterMs = 3000.0;    // the per-cast line: impacts swallowed so far (and the probe's target)
constexpr double kSendGapMs = 300.0;         // one cast per caster per this (OnPowerCast can come twice for one cast)

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
// Powers whose cast spends or spawns something on this screen even without damage: never replayed.
bool Denied(const std::string& power, std::string& why) {
    const std::string l = Lower(power);
    // v0.20.6: "repair" (ME1's BioRepairScript spends omni-gel in StartPhase, which a fake doesn't swallow; ME1's medi-gel
    // powers MD_Heal / MD_SquadHeal are caught by "heal")
    // v0.19.125 (ME2 O6, 000958: the host's drone cast was refused here, so its copy never had a drone to match): a game that names
    // its pet class (PortGame::CastSupport::petClass, ME2) replays drones; the fake's drone has its AI switched off (TamePets) and
    // PortCombat's orphan rebind can drive it as the host's. ME1 names none and still refuses them.
    const PortGame::CastSupport* cs = PortGame::GetCastSupport();
    const bool pets = cs && cs->petClass;
    for (const char* bad : { "drone", "heal", "unity", "medigel", "ammo", "passive", "requirement", "repair" }) {
        if (pets && strcmp(bad, "drone") == 0) continue;
        if (l.find(bad) != std::string::npos) { why = std::string("not replayed (") + bad + ")"; return true; }
    }
    return false;
}
std::string Num(float f) { char b[32]; snprintf(b, sizeof(b), "%.0f", f); return b; }
}

PortCastFx& PortCastFx::Get() {
    static PortCastFx instance;
    return instance;
}

void PortCastFx::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::PowerCastFx, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        PowerCastFxPacket p; memcpy(&p, d, sizeof(p));
        HandleCast(p);
    });
    // v0.21.144 (ME1 G3): a host enemy's power (a turret's shot) on our copy of that enemy
    NetManager::Get().RegisterHandler(PacketType::EnemyCastFx, [this](uint8_t, const uint8_t* d, size_t n) {
        if (!NetManager::Get().IsClient() || n != sizeof(EnemyCastFxPacket)) return;
        EnemyCastFxPacket p; memcpy(&p, d, sizeof(p));
        HandleEnemyCast(p);
    });
}

bool PortCastFx::Resolve() {
    if (m_resolved) return true;
    if (!PortGame::GetCastSupport()) {
        if (!m_loggedUnsupported) { m_loggedUnsupported = true; Log("PortCastFx: this game has no fake cast (not built); other players' casts aren't shown"); }
        return false;
    }
    const double now = EngineBridge::NowMs();
    if (now < m_nextResolveMs) return false;
    m_nextResolveMs = now + 2000.0;   // a name not in the pools yet costs a whole walk
    EngineBridge& eb = EngineBridge::Get();
    auto one = [&](std::atomic<uint32_t>& slot, const char* s) {
        if (slot.load() != 0xFFFFFFFFu) return;
        FNameRaw n{};
        if (eb.FindName(s, n)) slot.store(n.Index);
    };
    const PortGame::CastSupport* cs = PortGame::GetCastSupport();
    const char* castEvent = cs->castEvent ? cs->castEvent : "OnPowerCast";
    one(PortHooks::g_powerCastName, castEvent);
    one(PortHooks::g_onImpactName, "OnImpact");
    one(PortHooks::g_effectUnapplyName, "EffectUnapply");   // v0.20.6: optional (ME1's power scripts have no EffectUnapply)
    m_resolved = PortHooks::g_powerCastName.load() != 0xFFFFFFFFu && PortHooks::g_onImpactName.load() != 0xFFFFFFFFu &&
                 (PortHooks::g_effectUnapplyName.load() != 0xFFFFFFFFu || cs->scriptPower);
    // v0.20.15 (000524: 833d0f7's FindName missed ME1's names and nothing said so): name what is still missing, once, 20 s on
    static double s_firstTry = 0.0;
    static bool s_missLogged = false;
    if (s_firstTry == 0.0) s_firstTry = now;
    if (!m_resolved && !s_missLogged && now - s_firstTry >= 20000.0) {
        s_missLogged = true;
        std::string miss;
        if (PortHooks::g_powerCastName.load() == 0xFFFFFFFFu) miss += std::string(" ") + castEvent;
        if (PortHooks::g_onImpactName.load() == 0xFFFFFFFFu) miss += " OnImpact";
        if (PortHooks::g_effectUnapplyName.load() == 0xFFFFFFFFu && !cs->scriptPower) miss += " EffectUnapply";
        Log("PortCastFx: OFF: names not found after 20 s:" + miss + " (other players' casts aren't sent or shown)");
    }
    if (m_resolved)
        Log(std::string("PortCastFx: watching ") + (cs->castEvent ? castEvent : "BioPawn.OnPowerCast") + "; fake casts swallow their scripts' OnImpact" +
            (PortHooks::g_effectUnapplyName.load() != 0xFFFFFFFFu ? " / EffectUnapply" : " (no EffectUnapply in this game)"));
    return m_resolved;
}

void PortCastFx::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        if (!m_fakes.empty()) Log("PortCastFx: a new world: " + std::to_string(m_fakes.size()) + " fake cast(s) dropped");
        m_fakes.clear();          // their objects went with the old world
        m_tamed.clear();
        PortHooks::g_fakeScripts.store(0);
        m_lastSent.clear();
        m_probeWoke = nullptr;
    }
    Resolve();
    const double now = EngineBridge::NowMs();
    if (m_probeWoke && now >= m_probeWakeMs) {
        if (PortSquad::Get().IsLivePawn(m_probeWoke) && !NetManager::Get().IsActive()) {
            eb.SetAIEnabled(m_probeWoke, true);
            Log("PortCastFx: probe: " + eb.NameWithNumber(m_probeWoke) + "'s AI back on");
        }
        m_probeWoke = nullptr;
    }
    APawn* mine = PortSquad::Get().PossessedPawn();
    const PortGame::CastSupport* tcs = PortGame::GetCastSupport();
    const bool readsEvent = tcs && tcs->readEvent && !NetManager::Get().IsHost();   // v0.20.13: ME1 clients see the copy's cast event
    for (size_t i = 0; i < m_fakes.size();) {
        Fake& f = m_fakes[i];
        if (!PortSquad::Get().IsLivePawn(f.copy)) { EndFake(i, "the copy is gone"); continue; }
        if (f.copy == mine && !f.own) { EndFake(i, "we control that squadmate now"); continue; }
        if (f.own && f.copy != mine) { EndFake(i, "our squadmate went back"); continue; }
        if (!f.reported && now - f.startMs >= kReportAfterMs) {
            f.reported = true;
            std::string line = "PortCastFx: " + eb.NameWithNumber(f.copy) + "'s " + f.name + " after 3 s: " + std::to_string(f.impacts) +
                               " impact(s) and " + std::to_string(f.unapplies) + " unapply(s) " + (f.swallow ? "swallowed" : "let through (not swallowing)") +
                               (f.selfLet ? " (" + std::to_string(f.selfLet) + " on itself let through: a buff)" : "") +
                               (!readsEvent ? std::string() : f.ran ? std::string("; its cast ran here") : std::string("; no cast event of the copy here (its cast didn't run?)"));
            if (f.target && PortSquad::Get().IsLivePawn(reinterpret_cast<APawn*>(f.target)) && f.targetH >= 0) {
                APawn* t = reinterpret_cast<APawn*>(f.target);
                line += "; target " + eb.NameWithNumber(t) + " health " + Num(f.targetH) + " -> " + Num(eb.GetHealth(t)) + ", shields " +
                        Num(f.targetS) + " -> " + Num(eb.GetShields(t));
            }
            if (LogFor(eb.NameWithNumber(f.copy), f.name)) Log(line);
        }
        if (now >= f.untilMs) { EndFake(i, "over"); continue; }
        ++i;
    }
    TamePets(now);
}

// v0.19.117 (ME2 O6, 000926): a fake cast's script spawns the power's pet with its own AI (the Combat Drone: StartPhase(RELEASE)
// -> SpawnDrone, no OnImpact to swallow). Within 3 s of a fake, a new pawn of the game's pet class within 600 units of the
// fake's caster is switched off (EnableAI(false, 64)): it shows, never fights, so it hurts nothing and reports nothing.
void PortCastFx::TamePets(double now) {
    const PortGame::CastSupport* cs = PortGame::GetCastSupport();
    // v0.19.126 (000962: the host's probe cast is tracked as a fake, and its real drone had its AI switched off): clients only
    if (!cs || !cs->petClass || m_fakes.empty() || now < m_tameNextMs || !NetManager::Get().IsClient()) return;
    m_tameNextMs = now + 200.0;
    EngineBridge& eb = EngineBridge::Get();
    bool recent = false;
    for (const Fake& f : m_fakes) if (now - f.startMs < 3000.0) recent = true;
    if (!recent) return;
    for (APawn* pet : eb.CollectPawns()) {
        if (!eb.IsA(pet, cs->petClass) || std::find(m_tamed.begin(), m_tamed.end(), pet) != m_tamed.end()) continue;
        const Fake* by = nullptr;
        for (const Fake& f : m_fakes) {
            if (now - f.startMs >= 3000.0 || !PortSquad::Get().IsLivePawn(f.copy)) continue;
            const FVector d = eb.Location(pet) - eb.Location(f.copy);
            if (d.SizeSquared() < 600.0f * 600.0f) { by = &f; break; }
        }
        if (!by) continue;
        m_tamed.push_back(pet);
        const bool off = eb.SetAIEnabled(pet, false);
        Log("PortCastFx: " + eb.NameWithNumber(pet) + " came from the fake " + by->name + " on " + eb.NameWithNumber(by->copy) +
            ": its AI " + (off ? "switched off (it shows, never fights here)" : "could NOT be switched off"));
    }
    if (m_tamed.size() > 64) m_tamed.erase(m_tamed.begin(), m_tamed.begin() + 32);
}

void PortCastFx::EndFake(size_t index, const char* why) {
    if (index >= m_fakes.size()) return;
    Fake& f = m_fakes[index];
    if (const PortGame::CastSupport* cs = PortGame::GetCastSupport()) cs->endFakeCast(f.power);
    if (std::string(why) != "over" || f.impacts || f.unapplies)
        Log("PortCastFx: " + f.name + " fake ended (" + why + "); " + std::to_string(f.impacts) + " impact(s), " + std::to_string(f.unapplies) + " unapply(s) " + (f.swallow ? "swallowed" : "let through") +
            (f.selfLet ? " (" + std::to_string(f.selfLet) + " on itself let through: a buff)" : ""));
    m_fakes.erase(m_fakes.begin() + static_cast<long>(index));
    PortHooks::g_fakeScripts.store(static_cast<int>(m_fakes.size()));   // v0.19.17: non-swallowing ones too (counted only)
}

void PortCastFx::EndAll(const char* why) {
    while (!m_fakes.empty()) EndFake(m_fakes.size() - 1, why);
}

void PortCastFx::OnSessionEnded() {
    EndAll("session ended");
    m_lastSent.clear();
}

bool PortCastFx::SwallowFakeImpact(UObject* script, bool unapply, const void* parms) {
    // v0.20.6 (ME1): a fake that couldn't name its script (made at cast time) is found by the script's power
    const PortGame::CastSupport* cs = PortGame::GetCastSupport();
    UObject* scriptPower = nullptr;
    bool askedPower = false;
    for (Fake& f : m_fakes) {
        if (f.script != script) {
            if (f.script || !f.power || !cs || !cs->scriptPower) continue;
            if (!askedPower) { askedPower = true; scriptPower = cs->scriptPower(script); }
            if (!scriptPower || scriptPower != f.power) continue;
        }
        // v0.20.12 (ME1; user decision 1 Nov: buff glows on other screens): an impact of the copy on itself is a buff's
        // (every ME1 script that acts on oImpacted == oCaster is one); it is let through, so its look shows here. The
        // host keeps the copy's health and shields. The first impact of each fake names its caster and impacted actor.
        if (!unapply && parms && cs && cs->impactActors) {
            AActor* caster = nullptr;
            AActor* impacted = nullptr;
            if (cs->impactActors(parms, caster, impacted)) {
                const bool self = caster == reinterpret_cast<AActor*>(f.copy) && impacted == caster;
                if (!f.loggedImpact && LogFor(EngineBridge::Get().NameWithNumber(f.copy), f.name)) {
                    f.loggedImpact = true;
                    EngineBridge& eb = EngineBridge::Get();
                    Log("PortCastFx: " + eb.NameWithNumber(f.copy) + "'s " + f.name + ": OnImpact on " + eb.NameWithNumber(script) + " (" +
                        eb.Name(eb.ClassOf(script)) + "), caster " + (caster ? eb.NameWithNumber(caster) : std::string("none")) + ", impacted " +
                        (impacted ? eb.NameWithNumber(impacted) : std::string("none")) +
                        (self ? ": on itself, let through (a buff: its look shows here)" : f.swallow ? ": swallowed" : ": let through"));
                }
                if (self && f.swallow) {
                    ++f.impacts;
                    ++f.selfLet;
                    return false;
                }
            }
        }
        // v0.19.17 (000401: the probe's `real` / `noswallow` casts always said 0): counted either way, swallowed only if asked
        if (unapply) { ++f.unapplies; if (f.swallow) ++m_stats.unappliesSwallowed; }
        else { ++f.impacts; if (f.swallow) ++m_stats.impactsSwallowed; }
        return f.swallow;
    }
    // v0.20.11 (ME1 000497): a thrown tech power's effect comes from the beacon it spawned (the beacon pawn's own
    // *_Activation cast); while that beacon's thrower has a fake, its impacts are the newest fake's.
    if (cs && cs->scriptBeaconOwner) {
        if (APawn* owner = cs->scriptBeaconOwner(script)) {
            for (auto it = m_fakes.rbegin(); it != m_fakes.rend(); ++it) {
                Fake& f = *it;
                if (f.copy != owner) continue;
                if (unapply) { ++f.unapplies; if (f.swallow) ++m_stats.unappliesSwallowed; }
                else { ++f.impacts; if (f.swallow) ++m_stats.impactsSwallowed; }
                if (m_beaconLogs++ < 10) {
                    EngineBridge& eb = EngineBridge::Get();
                    Log("PortCastFx: " + eb.NameWithNumber(owner) + "'s beacon: " + std::string(unapply ? "EffectUnapply" : "OnImpact") + " on " +
                        eb.NameWithNumber(script) + " (" + eb.Name(eb.ClassOf(script)) + ") counted for its " + f.name + " fake, " +
                        (f.swallow ? "swallowed" : "let through"));
                }
                return f.swallow;
            }
        }
    }
    // v0.19.45 (000593: a fake's damage with 0 impacts swallowed): an impact during a fake that no fake claims is logged with
    // its object's outers, to find where that fake's real impact runs (if none is ever logged, it never reaches ProcessEvent)
    if (m_unmatchedLogs < 12 && !m_fakes.empty() && EngineBridge::NowMs() - m_fakes.back().startMs < 6000.0) {
        ++m_unmatchedLogs;
        EngineBridge& eb = EngineBridge::Get();
        std::string chain;
        UObject* o = script ? Field<UObject*>(script, Object_Outer) : nullptr;
        for (int i = 0; o && i < 4; ++i, o = Field<UObject*>(o, Object_Outer))
            chain += std::string(i ? " <- " : "") + eb.NameWithNumber(o) + " (" + eb.Name(eb.ClassOf(o)) + ")";
        std::string fakes;
        for (const Fake& f : m_fakes)
            fakes += std::string(fakes.empty() ? "" : ", ") + eb.NameWithNumber(f.copy) + "'s " + f.name + " (script " +
                     (f.script ? eb.NameWithNumber(f.script) : std::string("none")) + ")";
        Log(std::string("PortCastFx: ") + (unapply ? "EffectUnapply" : "OnImpact") + " on " + (script ? eb.NameWithNumber(script) : std::string("?")) +
            " (" + (script ? eb.Name(eb.ClassOf(script)) : "?") + ", outers " + (chain.empty() ? "none" : chain) + ") matches no fake; live fakes: " + fakes);
    }
    return false;
}

bool PortCastFx::FakeMayHurt(const APawn* victim, std::string* why) const {
    if (!victim || m_fakes.empty()) return false;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    for (const Fake& f : m_fakes) {
        if (!f.swallow || now - f.startMs > f.guardMs || !f.target || reinterpret_cast<const APawn*>(f.copy) == victim) continue;
        if (f.target == reinterpret_cast<const AActor*>(f.copy)) continue;   // v0.19.46 (me1-code): a buff on itself hurts nobody
        // ME1 v0.21.188 (me1-qa 002250: 'no damage report for BioPawn_17 ... -89 shields: BioPawn_16's AW_Suppression played here 4421
        // ms ago': an enemy krogan's cast at our squadmate covered every enemy within 800 units of it for 6 s, so the client's own hits
        // went unreported): a fake covers its victims only when its caster is a player's side (a squadmate or a Shepard), whose game
        // counts it; an enemy's cast hurts no other enemy for anyone to count
        if (f.copy && eb.IsLiveObject(f.copy) && !PortGame::Identify(f.copy) && !eb.IsA(f.copy, "SFXPawn_Player")) continue;
        bool hit = reinterpret_cast<const AActor*>(victim) == f.target;
        if (!hit && eb.IsLiveObject(f.target)) {
            const FVector d = eb.Location(const_cast<APawn*>(victim)) - eb.Location(f.target);
            hit = d.SizeSquared() < 800.0f * 800.0f;
        }
        if (!hit) continue;
        if (why) *why = eb.NameWithNumber(f.copy) + "'s " + f.name + " played here " + std::to_string(static_cast<int>(now - f.startMs)) + " ms ago";
        return true;
    }
    return false;
}

// ---- Host -----------------------------------------------------------------------------------------------------------
void PortCastFx::OnPowerCast(UObject* pawnObj, void* parms) {
    NetManager& net = NetManager::Get();
    // v0.20.9 (ME1 E26-3/E28-3: no line at all on the host): the first 20 calls of a game's own cast event are logged before
    // any check, with what each check says, so a call that a check drops shows up.
    if (const PortGame::CastSupport* c0 = PortGame::GetCastSupport(); c0 && c0->readEvent) {
        static int s_seen = 0;
        if (s_seen++ < 20) {
            EngineBridge& e0 = EngineBridge::Get();
            Log(std::string("PortCastFx: ") + (c0->castEvent ? c0->castEvent : "OnPowerCast") + " on " +
                (pawnObj ? e0.NameWithNumber(pawnObj) + " (" + e0.Name(e0.ClassOf(pawnObj)) + ")" : std::string("none")) +
                ": host " + (net.IsHost() ? "yes" : "no") + ", clients " + std::to_string(net.ConnectedClientCount()) +
                ", powerSync " + (GameState::Get().Settings().powerSync.load() ? "on" : "off") + ", in a mission " + (e0.InMission() ? "yes" : "no"));
        }
    }
    // v0.20.13 (ME1 000510 E32-1: a fake with no OnImpact at all; did the copy cast?): on a client, the game's cast event
    // (ME1: StartPhase) of a copy that has a fake is logged once per fake, and the 3 s line says whether one came.
    if (!net.IsHost() && !m_fakes.empty()) {
        const PortGame::CastSupport* cc = PortGame::GetCastSupport();
        APawn* who = nullptr;
        FNameRaw nm{};
        AActor* t = nullptr;
        FVector a;
        if (cc && cc->readEvent && cc->readEvent(pawnObj, parms, who, nm, t, a) && who) {
            // v0.20.14 (000517: two of Tali's fakes overlapped and the EMP's event went to the Hacking fake): the fake of
            // the same power first, else the copy's oldest one not seen yet
            EngineBridge& e1 = EngineBridge::Get();
            const std::string evName = e1.FNameToString(nm);
            Fake* pick = nullptr;
            for (Fake& f : m_fakes) if (f.copy == who && !f.ran && f.name == evName) { pick = &f; break; }
            if (!pick) for (Fake& f : m_fakes) if (f.copy == who && !f.ran) { pick = &f; break; }
            for (Fake* fp = pick; fp; fp = nullptr) {
                Fake& f = *fp;
                f.ran = true;
                if (LogFor(e1.NameWithNumber(who), f.name))
                    Log("PortCastFx: " + e1.NameWithNumber(who) + "'s " + f.name + " fake: its cast ran here (" + e1.FNameToString(nm) + " on " +
                        e1.NameWithNumber(pawnObj) + (t ? ", at " + e1.NameWithNumber(t) : std::string(", no target")) + ")");
                break;
            }
        }
        return;
    }
    // v0.21.73 (ME1 D4, me1-qa 001628: 'its event didn't name a BioPawn caster (none)' right after PortGame's StartPhase line
    // named the caster): ME1's readEvent takes each script once (a 4 s de-dupe), and v0.21.15's start check below read it first,
    // so the send's own read always came back empty and no cast of the host's went to the clients since. The event is read
    // once here and both use it.
    bool readOk = false;
    APawn* readWho = nullptr; FNameRaw readName{}; AActor* readTarget = nullptr; FVector readAim;
    const PortGame::CastSupport* c2 = PortGame::GetCastSupport();
#if ME_GAME == 1
    const bool wantRead = net.IsHost();   // ME1: the start check reads every host cast
#else
    const bool wantRead = net.IsHost() && net.ConnectedClientCount() > 0;   // ME2: only the send reads, as before
#endif
    if (wantRead && c2 && c2->readEvent) readOk = c2->readEvent(pawnObj, parms, readWho, readName, readTarget, readAim);
#if ME_GAME == 1
    // v0.21.15 (D4): the host's start check for clients' ordered powers (PortCombat), before the send's own checks
    if (readOk && readWho) PortCombat::Get().NoteCastStarted(readWho, EngineBridge::Get().FNameToString(readName));
#endif
    if (!net.IsHost() || net.ConnectedClientCount() == 0 || !GameState::Get().Settings().powerSync.load()) return;
    const PortGame::CastSupport* cs = PortGame::GetCastSupport();
    EngineBridge& eb = EngineBridge::Get();
    if (!cs || !eb.InMission()) return;
    // v0.20.6 (ME1): the game's own cast event (BioBaseSquad.OnMemberCasting) names the caster, the power and the target
    APawn* pawn = nullptr;
    FNameRaw name{};
    AActor* target = nullptr;
    FVector aim;
    // v0.21.72 (ME1 D4, the 23 Nov session: the host's KF_Barrier at 18:50:00 reached StartPhase here, but no 'sent' line and
    // nothing on the client): every return before the send says why (first 30)
    static int s_dropLogs = 0;
    auto dropped = [&](const std::string& why) {
        if (s_dropLogs < 30 && ++s_dropLogs) Log("PortCastFx: a cast here not sent to the clients: " + why);
    };
    if (cs->readEvent) {
        if (readOk) { pawn = readWho; name = readName; target = readTarget; aim = readAim; }
        if (!readOk || !pawn || !eb.IsA(pawn, "BioPawn")) {
            dropped(std::string("its event didn't name a BioPawn caster (") + (pawn ? eb.NameWithNumber(pawn) : std::string("none")) + ")");
            return;
        }
    } else {
        if (!eb.IsA(pawnObj, "BioPawn")) return;
        pawn = reinterpret_cast<APawn*>(pawnObj);
    }
    uint8_t caster = 0;
    if (pawn != eb.PlayerPawn()) {
        caster = PortSquad::Get().Identify(pawn);
        if (!caster) {   // an enemy's or an NPC's cast: their effects are the host's world
            if (eb.IsA(pawn, "SFXPawn_Player"))
                dropped(eb.NameWithNumber(pawn) + "'s " + eb.FNameToString(name) + ": a Shepard that isn't our player pawn (" +
                        (eb.PlayerPawn() ? eb.NameWithNumber(eb.PlayerPawn()) : std::string("none")) + ") and no squad member");
            else if (GameInfo::kGameId == 1) SendEnemyCast(pawn, eb.FNameToString(name), target, aim);   // v0.21.144 (ME1 G3): shown on the clients' copies
#if ME_GAME == 2
            // v0.21.244 (003676, 004062): an enemy's combat drone (engineers, geth primes) comes from its cast alone, so the clients' copies
            // cast it too (no damage, impacts swallowed); PortCombat gives both drones the same id. Other enemy casts stay the host's.
            else if (UObject* power = *static_cast<UObject**>(parms); power && cs->readCast(power, name, target, aim)) {
                const std::string label = eb.FNameToString(name);
                if (label.rfind("CombatDrone", 0) == 0 && label.find("Attack") == std::string::npos && label.find("Shock") == std::string::npos &&
                    label.find("Death") == std::string::npos)
                    SendEnemyCast(pawn, label, target, aim);
            }
#endif
            return;
        }
    }
    const double now = EngineBridge::NowMs();
    auto last = std::find_if(m_lastSent.begin(), m_lastSent.end(), [&](const LastSent& ls) { return ls.pawn == pawn; });
    if (last == m_lastSent.end()) m_lastSent.push_back({ pawn, now });
    else if (now - last->ms < kSendGapMs) { dropped(eb.NameWithNumber(pawn) + "'s " + eb.FNameToString(name) + ": within 300 ms of its last send"); return; }
    else last->ms = now;
    if (!cs->readEvent) {
        UObject* power = *static_cast<UObject**>(parms);
        if (!cs->readCast(power, name, target, aim)) return;
    }
    PowerCastFxPacket p{};
    p.caster = caster;
    p.cmd = kCastFxStart;
    if (target && target != pawn && eb.IsA(target, "Pawn")) p.targetNetID = PortCombat::Get().NetIdOf(reinterpret_cast<APawn*>(target));
    p.aimX = aim.X; p.aimY = aim.Y; p.aimZ = aim.Z;
    const std::string label = eb.FNameToString(name);
    CopyToField(p.powerName, label);
    // The player who controls that squadmate played the cast itself (or asked us for it): not sent back to it.
    uint8_t except = kSlotNone;
    if (caster) for (uint8_t s = 1; s < kMaxPlayers; ++s) if (PortSquad::Get().ClaimOf(s) == caster) except = s;
    net.Broadcast(CH_COMBAT, p, true, except);
    ++m_stats.sent;
    if (LogFor(eb.NameWithNumber(pawn), label))
        Log("PortCastFx: sent " + eb.NameWithNumber(pawn) + "'s " + label + (target ? " at " + eb.NameWithNumber(target) : std::string()) +
            (except != kSlotNone ? " (not to Player " + std::to_string(except + 1) + ", whose squadmate it is)" : std::string()));
}

// v0.21.144 (ME1 G3, the 25 Nov session: "turrets don't visibly fire on clients"; DECISIONS 324106cf): a host enemy's power (ME1's
// turrets fire TURRET_AntiTank_LR, a power) goes to the clients as EnemyCastFx when the census knows the enemy. Its effects stay
// the host's: the clients' fakes swallow their impacts.
void PortCastFx::SendEnemyCast(APawn* pawn, const std::string& power, AActor* target, const FVector& aim) {
    EngineBridge& eb = EngineBridge::Get();
    const uint32_t id = PortCombat::Get().NetIdOf(pawn);
    const std::string& label = power;
    static int s_logs = 0;
    if (!id) { if (s_logs < 20 && ++s_logs) Log("PortCastFx: " + eb.NameWithNumber(pawn) + "'s " + label + " not sent: no census id"); return; }
    const double now = EngineBridge::NowMs();
    auto last = std::find_if(m_lastSent.begin(), m_lastSent.end(), [&](const LastSent& ls) { return ls.pawn == pawn; });
    if (last == m_lastSent.end()) { if (m_lastSent.size() > 64) m_lastSent.clear(); m_lastSent.push_back({ pawn, now }); }
    else if (now - last->ms < kSendGapMs) return;
    else last->ms = now;
    EnemyCastFxPacket p{};
    p.casterNetID = id;
    FVector at = aim;
    if (target && target != pawn) {
        if (at.X == 0.0f && at.Y == 0.0f && at.Z == 0.0f) at = eb.Location(target);
        // v0.21.145 (001838): a party target has no census id: say which one it is
        if (eb.IsA(target, "Vehicle")) p.flags |= kEnemyCastAtVehicle;
        else if (eb.IsA(target, "Pawn")) {
            APawn* tp = reinterpret_cast<APawn*>(target);
            p.targetNetID = PortCombat::Get().NetIdOf(tp);
            if (!p.targetNetID) {
                if (tp == eb.PlayerPawn()) p.flags |= kEnemyCastAtShepard;
                else if (const uint8_t sid = PortSquad::Get().Identify(tp)) { p.flags |= kEnemyCastAtSquad; p.reserved[0] = sid; }
            }
        }
    }
    p.aimX = at.X; p.aimY = at.Y; p.aimZ = at.Z;
    CopyToField(p.powerName, label);
    NetManager::Get().Broadcast(CH_COMBAT, p, true);
    ++m_stats.sent;
    if (LogFor(eb.NameWithNumber(pawn), label))
        Log("PortCastFx: sent the enemy " + eb.NameWithNumber(pawn) + "'s " + label + " (id " + std::to_string(id) + ")" +
            (target ? " at " + eb.NameWithNumber(target) : std::string()));
}

void PortCastFx::HandleEnemyCast(const EnemyCastFxPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string power = SafeString(p.powerName);
    auto refuse = [&](const std::string& why) {
        ++m_stats.refused;
        if (LogFor("enemy " + std::to_string(p.casterNetID), power)) Log("PortCastFx: the host enemy " + std::to_string(p.casterNetID) + "'s " + power + " not played: " + why);
    };
    if (!PortGame::GetCastSupport()) { Resolve(); return; }
    if (!GameState::Get().Settings().powerSync.load()) return refuse("power sync is off here");
    if (!PortCombat::Get().ClientActive()) return refuse("not in the host's mission here (yet)");
    APawn* copy = PortCombat::Get().PawnByNetId(p.casterNetID);
    if (!copy || !eb.IsLiveObject(copy)) return refuse("no copy of that enemy here");
    if (copy == eb.PlayerPawn() || copy == PortSquad::Get().PossessedPawn()) return refuse("that is our own character");
    // v0.21.145 (001838: no target resolved, so the copy aimed at "the nearest hostile", another turret): the party target the host
    // named, else whichever of our party pawns and vehicles is nearest the host's aim point; never the game's nearest-hostile pick
    PortSquad& sq = PortSquad::Get();
    const FVector aimAt{ p.aimX, p.aimY, p.aimZ };
    const bool hasAim = p.aimX != 0.0f || p.aimY != 0.0f || p.aimZ != 0.0f;
    auto dist2 = [&](AActor* a) { const FVector l = eb.Location(a); const float dx = l.X - aimAt.X, dy = l.Y - aimAt.Y, dz = l.Z - aimAt.Z; return dx * dx + dy * dy + dz * dz; };
    AActor* target = p.targetNetID ? reinterpret_cast<AActor*>(PortCombat::Get().PawnByNetId(p.targetNetID)) : nullptr;
    const char* how = "the host's target";
    if (!target && (p.flags & kEnemyCastAtShepard)) target = reinterpret_cast<AActor*>(sq.LocalShepard());
    if (!target && (p.flags & kEnemyCastAtSquad)) target = reinterpret_cast<AActor*>(sq.FindCompanion(p.reserved[0]));
    if (!target) {
        std::vector<AActor*> cands;
        for (APawn* q : eb.CollectPawns()) if (q && q != copy && eb.IsA(q, "Vehicle")) cands.push_back(reinterpret_cast<AActor*>(q));
        if (!(p.flags & kEnemyCastAtVehicle)) {
            if (APawn* me = eb.PlayerPawn()) cands.push_back(reinterpret_cast<AActor*>(me));
            if (APawn* sh = sq.LocalShepard()) cands.push_back(reinterpret_cast<AActor*>(sh));
            for (uint8_t id = 1; id < 16; ++id) if (APawn* c = sq.FindCompanion(id)) cands.push_back(reinterpret_cast<AActor*>(c));
        }
        float best = 1e30f;
        for (AActor* a : cands) { const float d = hasAim ? dist2(a) : 0.0f; if (!target || d < best) { best = d; target = a; } }
        how = (p.flags & kEnemyCastAtVehicle) ? "the vehicle nearest the host's aim" : "our party pawn nearest the host's aim";
    }
    if (!target) return refuse("no target for it here");
#if ME_GAME == 1
    // ME1 v0.21.258 (me1-qa 003129: the replayed GETH_SiegePulse at our copy of the host's Mako killed that copy, hp -1, the HUD's
    // Mako icon hurt and the game's failure screen asked for; its projectile calls BioSiegePulseScript.OnImpact script to script, past
    // ProcessEvent and bCanBeDamaged): an enemy's power isn't replayed at our copy of the host's vehicle; the host decides its damage
    if (eb.IsA(reinterpret_cast<UObject*>(target), "BioVehicleBase") && !PortGame::IsOwnVehicle(reinterpret_cast<APawn*>(target)))
        return refuse("aimed at " + eb.NameWithNumber(target) + ", our copy of the host's vehicle: its real hit would damage that copy here (the host decides it)");
#endif
    static int s_tLogs = 0;
    if (s_tLogs < 20 && ++s_tLogs)
        Log("PortCastFx: the host enemy " + eb.NameWithNumber(copy) + "'s " + power + " aimed at " + eb.NameWithNumber(target) + " (" + how + ")");
    Play(copy, power, target, false, true, "the host's enemy");
}

// ---- Client ---------------------------------------------------------------------------------------------------------
void PortCastFx::HandleCast(const PowerCastFxPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string power = SafeString(p.powerName);
    auto refuse = [&](const std::string& why) {
        ++m_stats.refused;
        if (LogFor("caster " + std::to_string(p.caster), power)) Log("PortCastFx: the host's " + power + " (caster " + std::to_string(p.caster) + ") not played: " + why);
    };
    if (p.cmd != kCastFxStart) return;
    if (!PortGame::GetCastSupport()) { Resolve(); return; }
    if (!GameState::Get().Settings().powerSync.load()) return refuse("power sync is off here");
    if (!PortCombat::Get().ClientActive()) return refuse("not in the host's mission here (yet)");
    std::string why;
    if (Denied(power, why)) return refuse(why);
    PortSquad& sq = PortSquad::Get();
    APawn* copy = p.caster == 0 ? sq.LocalShepard() : sq.FindCompanion(p.caster);
    if (!copy) return refuse("no copy of that character here");
    if (copy == sq.PossessedPawn() || copy == eb.PlayerPawn()) return refuse("that is our own character");
    AActor* target = p.targetNetID ? reinterpret_cast<AActor*>(PortCombat::Get().PawnByNetId(p.targetNetID)) : nullptr;
    std::string who = p.caster == 0 ? "the host's Shepard" : "the host's squadmate";
    if (p.caster) for (uint8_t s = 1; s < kMaxPlayers; ++s) if (sq.ClaimOf(s) == p.caster) who = sq.PlayerName(s);
    Play(copy, power, target, false, true, who);
}

bool PortCastFx::Play(APawn* copy, const std::string& power, AActor* target, bool noFlag, bool swallow, const std::string& who) {
    EngineBridge& eb = EngineBridge::Get();
    const PortGame::CastSupport* cs = PortGame::GetCastSupport();
    if (!cs) return false;
    static std::unordered_map<std::string, FNameRaw> s_names;   // FindName walks the pools: once per power name
    auto it = s_names.find(power);
    if (it == s_names.end()) {
        FNameRaw n{};
        if (!eb.FindName(power.c_str(), n)) { ++m_stats.refused; Log("PortCastFx: no name '" + power + "' here"); return false; }
        it = s_names.emplace(power, n).first;
    }
    // v0.19.53 (ME2, the 3 Nov session's C4): a cast that came with no target is aimed by the game layer (the nearest hostile)
    std::string aimNote;
    if (!target && cs->aimTargetless) {
        target = cs->aimTargetless(copy, it->second);
        aimNote = target ? "; no target from the host: aimed at " + eb.NameWithNumber(target) + ", the nearest hostile" : std::string();
    }
    UObject* script = nullptr;
    UObject* pw = nullptr;
    std::string how;
    if (!cs->fakeCast(copy, it->second, target, noFlag, script, pw, &how)) {
        ++m_stats.refused;
        if (LogFor(eb.NameWithNumber(copy), power)) Log("PortCastFx: " + eb.NameWithNumber(copy) + " can't play " + power + ": " + how + aimNote);
        return false;
    }
    ++m_stats.played;
    Track(copy, script, pw, power, target, swallow);
    if (LogFor(eb.NameWithNumber(copy), power))
        Log("PortCastFx: " + eb.NameWithNumber(copy) + " plays " + who + "'s " + power + (target ? " at " + eb.NameWithNumber(target) : std::string()) +
            " (" + how + (swallow ? "" : "; impacts not swallowed") + aimNote + ")");
    return true;
}

PortCastFx::Fake* PortCastFx::Track(APawn* copy, UObject* script, UObject* pw, const std::string& power, AActor* target, bool swallow) {
    EngineBridge& eb = EngineBridge::Get();
    float h0 = -1, s0 = -1;
    if (target && eb.IsA(target, "Pawn")) { h0 = eb.GetHealth(reinterpret_cast<APawn*>(target)); s0 = eb.GetShields(reinterpret_cast<APawn*>(target)); }
    const double now = EngineBridge::NowMs();
    Fake* f = nullptr;
    for (Fake& g : m_fakes) if (script ? g.script == script : g.power == pw) { f = &g; break; }   // v0.20.6: ME1 names no script
    if (!f) { m_fakes.push_back(Fake{}); f = &m_fakes.back(); }
    f->copy = copy;
    f->script = script;
    f->power = pw;
    f->name = power;
    f->swallow = swallow;
    f->startMs = now;
    f->untilMs = now + kFakeLifeMs;
    m_unmatchedLogs = 0;                  // v0.19.45: each new fake logs its first unmatched impacts
    f->reported = false;
    f->impacts = f->unapplies = 0;
    f->selfLet = 0;
    f->loggedImpact = false;
    f->ran = false;
    f->target = target;
    f->targetH = h0;
    f->targetS = s0;
    f->own = false;
    f->guardMs = 6000.0;
    PortHooks::g_fakeScripts.store(static_cast<int>(m_fakes.size()));   // v0.19.17: non-swallowing ones too (counted only)
    return f;
}

// v0.19.53 (ME2, the 3 Nov session's C3: "Warp: cast by the host" 27 times and nothing on the player's own screen; the host
// sends a cast to every client but the one whose squadmate it is). The asking client plays the look itself.
void PortCastFx::PlayOwn(APawn* me, const std::string& power, AActor* target) {
    EngineBridge& eb = EngineBridge::Get();
    const PortGame::CastSupport* cs = PortGame::GetCastSupport();
    if (!cs || !cs->ownCast || !me || !GameState::Get().Settings().powerSync.load()) return;
    std::string why;
    if (Denied(power, why)) return;
    FNameRaw n{};
    if (!eb.FindName(power.c_str(), n)) { Log("PortCastFx: our own " + power + ": no such name here"); return; }
    UObject* script = nullptr;
    UObject* pw = nullptr;
    std::string how;
    if (!cs->ownCast(me, n, target, script, pw, &how)) {
        if (LogFor("own", power)) Log("PortCastFx: our own " + power + " can't play here: " + how);
        return;
    }
    Fake* f = Track(me, script, pw, power, target, true);
    f->own = true;
    f->guardMs = 2500.0;   // the projectile's flight: our own shots at that target after it are ours to report
    if (LogFor("own", power))
        Log("PortCastFx: our own " + power + " plays on " + eb.NameWithNumber(me) + (target ? " at " + eb.NameWithNumber(target) : std::string()) +
            " (" + how + "; the host casts the real one)");
}

// ---- Probe ----------------------------------------------------------------------------------------------------------
void PortCastFx::Probe(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string who, power, tgt, mode, force;
    in >> who >> power >> tgt >> mode >> force;
    who = Lower(who);
    if (who.empty() || who == "list") {
        Log("PortCastFx: support " + std::string(PortGame::GetCastSupport() ? "yes" : "no") + ", names " + (m_resolved ? "resolved" : "not resolved") +
            "; sent " + std::to_string(m_stats.sent) + ", played " + std::to_string(m_stats.played) + ", refused " + std::to_string(m_stats.refused) +
            ", swallowed " + std::to_string(m_stats.impactsSwallowed) + " impact(s) / " + std::to_string(m_stats.unappliesSwallowed) + " unapply(s); " +
            std::to_string(m_fakes.size()) + " fake(s) now");
        for (const Fake& f : m_fakes)
            Log("PortCastFx:   " + eb.NameWithNumber(f.copy) + " " + f.name + ": " + std::to_string(f.impacts) + " impact(s), " + std::to_string(f.unapplies) +
                " unapply(s), " + std::to_string(static_cast<int>((f.untilMs - EngineBridge::NowMs()) / 1000.0)) + " s left");
        return;
    }
    if (who == "end") { EndAll("probe"); return; }
    if (power.empty()) { Log("PortCastFx: cooptest castfx <tag> <power> [nearest|<tag>|none] [real [force]|noflag|noswallow] | list | end"); return; }
    auto find = [&](const std::string& want) -> APawn* {
        for (APawn* p : eb.CollectPawns())
            if (Lower(eb.FNameToString(eb.TagOf(p))) == want || Lower(eb.NameWithNumber(p)) == want) return p;
        return nullptr;
    };
    APawn* copy = find(who);
    if (!copy) { Log("PortCastFx: probe: no pawn tagged or named " + who); return; }
    AActor* target = nullptr;
    const std::string t = Lower(tgt);
    if (t == "nearest") {
        float best = 5000.0f;
        for (APawn* p : eb.CollectPawns()) {
            if (p == copy || p == eb.PlayerPawn() || PortSquad::Get().IsPlayerPawn(p) || !eb.IsA(p, "BioPawn") || eb.IsDownOrDead(p)) continue;
            Parms::IsHostile h{ eb.PlayerPawn(), 0 };
            if (!eb.Call(p, "IsHostile", "Pawn", &h) || !h.ReturnValue) continue;
            const float d = (eb.Location(p) - eb.Location(copy)).Size();
            if (d < best) { best = d; target = p; }
        }
        if (!target) Log("PortCastFx: probe: no hostile within 5000 units; casting with no target");
    } else if (!t.empty() && t != "none") {
        target = find(t);
        if (!target) Log("PortCastFx: probe: no target " + t + "; casting with no target");
    }
    const std::string m = Lower(mode);
    // v0.19.123 (O6 research, QA 000951/000952: a party squadmate on the Normandy takes no squad order, so no host drone was ever
    // made in a session): `real force` on the host casts for real in a session (for hubs and tests: its damage would be reported
    // in a fight) and sends the cast to the clients as the game's own OnPowerCast would, so their fakes run
    const bool forced = m == "real" && Lower(force) == "force";
    if (m == "real" && NetManager::Get().IsActive() && !(forced && NetManager::Get().IsHost())) {
        Log("PortCastFx: probe: no real casts in a session (its damage would be reported); on the host, `real force` does it anyway");
        return;
    }
    const bool real = m == "real", noFlag = real || m == "noflag", swallow = !(real || m == "noswallow");
    // Outside a session nothing keeps the AI off: switch it off for the cast, on again 8 s later. In a session the copy
    // must already be a puppet (we never wake a puppet's AI).
    // v0.19.125 (000958: `real force` on the host met a following henchman, AI in FollowingActor, so the cast never ran): the host's
    // own squadmate is no puppet, so `real force` switches its AI off for the cast too, on again 8 s later
    if (!NetManager::Get().IsActive() || (forced && NetManager::Get().IsHost() && !PortSquad::Get().IsPuppet(copy))) {
        eb.SetAIEnabled(copy, false);
        m_probeWoke = copy;
        m_probeWakeMs = EngineBridge::NowMs() + 8000.0;
    }
    Log("PortCastFx: probe: " + eb.NameWithNumber(copy) + " " + power + (target ? " at " + eb.NameWithNumber(target) : std::string(" (no target)")) +
        (real ? ", a real cast" : noFlag ? ", flag off" : "") + (swallow ? "" : ", nothing swallowed"));
    if (!Play(copy, power, target, noFlag, swallow, "the probe") && m_probeWoke == copy) { m_probeWakeMs = EngineBridge::NowMs(); return; }
    if (!forced || !NetManager::Get().IsHost()) return;
    const uint8_t caster = copy == eb.PlayerPawn() ? 0 : PortSquad::Get().Identify(copy);
    if (copy != eb.PlayerPawn() && !caster) { Log("PortCastFx: probe: " + eb.NameWithNumber(copy) + " is no squad member a client knows; nothing sent"); return; }
    PowerCastFxPacket p{};
    p.caster = caster;
    p.cmd = kCastFxStart;
    if (target && target != copy && eb.IsA(target, "Pawn")) p.targetNetID = PortCombat::Get().NetIdOf(reinterpret_cast<APawn*>(target));
    const FVector aim = target ? eb.Location(target) : eb.Location(copy);
    p.aimX = aim.X; p.aimY = aim.Y; p.aimZ = aim.Z;
    CopyToField(p.powerName, power);
    uint8_t except = kSlotNone;
    if (caster) for (uint8_t s = 1; s < kMaxPlayers; ++s) if (PortSquad::Get().ClaimOf(s) == caster) except = s;
    NetManager::Get().Broadcast(CH_COMBAT, p, true, except);
    ++m_stats.sent;
    Log("PortCastFx: probe: sent " + eb.NameWithNumber(copy) + "'s " + power + " to the clients (caster " + std::to_string(caster) + ")");
}

} // namespace ME3Coop
