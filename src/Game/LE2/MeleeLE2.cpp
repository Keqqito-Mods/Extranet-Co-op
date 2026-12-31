// MeleeLE2: a melee for co-op players in ME2 (E312-1; the user, 30 Dec: a trial). A squadmate has no melee of its own: the melee key asks
// for the weapon's MeleePowerName (Rifle_Butt, Pistol_Whip), which only Shepard's class gives (SFXCharacterClass_*.txt:
// SFXGameContent_Powers.SFXPower_PlayerMelee / _PlayerMeleePistol). This gives a squadmate both powers as the game gives one
// (SFXPowerManager.AddPower) and then takes them off SFXPowerManager.Powers: the pawn's behaviour still finds them (FindPower reads
// BioPawnBehavior.m_powers, whose BioPower.NewPower keeps the SFXPower alive), while SavePowers, the squad menu and the wheel, which read
// that list, never see them. So nothing of it reaches a save.
// v0.21.335 (protocol 523), the feature (QA RUNT2 000332: the game's own melee key then swings, hits for 70 and the hit is reported and
// applied as a shot is, with the flinch):
//  - a client's own squadmate gets both powers by itself, 3 s after we take it (MeleeTryTick);
//  - its swing (OnPowerCast on our pawn) goes to the host as MeleeAction {1 = Pistol_Whip, 2 = Rifle_Butt; the victim's net id}: only the
//    look, the damage is the report's;
//  - the host plays it on its copy as a fake whose impact PortCastFx swallows (FakeCastLE2 -> MeleeFakeLE2: the copy gets the power too), and
//    that cast's own OnPowerCast sends it to the other clients, whose copies play it the same way.
// Probe: `meleetry add | cast [fake] | status`, on the client (its own squadmate) or the host (every player's squadmate).
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"
#include "Network/NetManager.hpp"
#include "PortCastFx.hpp"
#include "PortCombat.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace PortGame {
using namespace Sdk;

namespace {
struct Watch { APawn* pawn = nullptr; APawn* target = nullptr; double startMs = 0, nextMs = 0; int n = 0; };
Watch s_watch;

constexpr const char* kMeleeNames[2] = { "Pistol_Whip", "Rifle_Butt" };   // MeleeActionPacket.action 1, 2
int MeleeIndex(const std::string& power) {
    for (int i = 0; i < 2; ++i) if (power == kMeleeNames[i]) return i + 1;
    return 0;
}

std::vector<APawn*> MeleePawns() {
    std::vector<APawn*> out;
    if (NetManager::Get().IsClient()) {
        if (APawn* me = PortSquad::Get().PossessedPawn()) out.push_back(me);
        return out;
    }
    for (uint8_t s = 1; s < kMaxPlayers; ++s)
        if (const uint8_t id = PortSquad::Get().ClaimOf(s))
            if (APawn* p = PortSquad::Get().FindCompanion(id)) out.push_back(p);
    return out;
}

UObject* FindBioPower(APawn* p, const FNameRaw& nm) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
    if (!beh || !eb.IsLiveObject(beh)) return nullptr;
    struct { FNameRaw nm; UObject* ReturnValue; } fp{ nm, nullptr };
    return eb.Call(beh, "FindPower", "BioEpicPawnBehavior", &fp) && fp.ReturnValue && eb.IsLiveObject(fp.ReturnValue) ? fp.ReturnValue : nullptr;
}

std::string Give(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pm = Field<UObject*>(p, BioPawn_PowerManager);
    if (!pm || !eb.IsLiveObject(pm)) return "no power manager";
    std::string out;
    struct Kind { const char* cls; const char* power; };
    for (const Kind& k : { Kind{ "SFXPower_PlayerMelee", "Rifle_Butt" }, Kind{ "SFXPower_PlayerMeleePistol", "Pistol_Whip" } }) {
        FNameRaw nm{};
        out += std::string(out.empty() ? "" : "; ") + k.power + ": ";
        if (!eb.FindName(k.power, nm)) { out += "no such name here"; continue; }
        if (FindBioPower(p, nm)) { out += "has it already"; continue; }
        UClass* cls = eb.FindClass(k.cls);
        if (!cls) { out += std::string(k.cls) + " isn't loaded here"; continue; }
        struct { UObject* PowerClass; UObject* ReturnValue; } ap{ reinterpret_cast<UObject*>(cls), nullptr };   // USFXPowerManager_execAddPower_Parms
        if (!eb.Call(pm, "AddPower", "SFXPowerManager", &ap) || !ap.ReturnValue) { out += "AddPower gave none"; continue; }
        TArray<UObject*>& list = Field<TArray<UObject*>>(pm, PowerManager_Powers);
        const bool last = list.Data && list.Count > 0 && list.Data[list.Count - 1] == ap.ReturnValue;
        const bool found = FindBioPower(p, nm) != nullptr;
        if (last && found) --list.Count;   // off the list the saves, the menu and the wheel read; the behaviour keeps it
        out += std::string(found ? "given" : "added, but FindPower doesn't find it") + (last && found ? ", off the saved list" : last ? "" : ", NOT last on the list, left there");
    }
    return out;
}

APawn* Nearest(APawn* me, float reach) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* best = nullptr;
    for (APawn* p : eb.CollectPawns()) {
        if (p == me || !eb.IsA(p, "BioPawn") || eb.IsDownOrDead(p) || eb.IsPendingKill(p) || p == eb.PlayerPawn() || PortSquad::Get().Identify(p)) continue;
        const float d = (eb.Location(p) - eb.Location(me)).Size();
        if (d < reach) { reach = d; best = p; }
    }
    return best;
}

// the AI's own cast path, which animates squadmates (OwnCastLE2, v0.19.54); real, or with the game's fake-cast flag. That flag alone does not
// stop a melee's damage (RUNT2 000332): a fake needs PortCastFx's swallow as well.
bool StartSwing(APawn* p, const FNameRaw& nm, UObject* bp, AActor* target, bool fake, std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
    Field<float>(bp, BioPower_CooldownRemaining) = 0.0f;
    uint32_t& flags = Field<uint32_t>(bp, BioPower_Flags);
    if (fake) flags |= BioPower_bDisableDamageAndEffects; else flags &= ~BioPower_bDisableDamageAndEffects;
    Parms::SetCurrentPower sc{};
    sc.nmPower = nm;
    if (!eb.Call(beh, "SetCurrentPower", "BioEpicPawnBehavior", &sc) || !sc.ReturnValue) { why = "SetCurrentPower said no"; return false; }
    UClass* cls = eb.FindClass("BioActivePower");
    if (!cls) { why = "no BioActivePower class"; return false; }
    Parms::AcquireActive aa{};
    aa.clsActive = cls;
    UObject* active = eb.Call(beh, "AcquireActive", "BioActorBehavior", &aa) ? static_cast<UObject*>(aa.ReturnValue) : nullptr;
    if (!active) { why = "AcquireActive gave none"; return false; }
    Parms::ActiveTargetActor ta{ target };
    eb.Call(active, "SetTargetActor", "BioActivePower", &ta);
    Parms::ActiveTargetLocation tl{};
    if (target) { const FVector l = eb.Location(target); tl.vLocation = { l.X, l.Y, l.Z }; }
    eb.Call(active, "SetTargetLocation", "BioActivePower", &tl);
    Parms::UpdatePowerOrder uo{ 1u, 0u };
    eb.Call(active, "UpdatePowerOrder", "BioActivePower", &uo);
    Parms::StartActiveFromScript st{};
    if (eb.Call(active, "StartActiveFromScript", "BioActive", &st) && st.ReturnValue) return true;
    if (Field<UObject*>(beh, ActorBehavior_CurrentModalActive) == active) Field<UObject*>(beh, ActorBehavior_CurrentModalActive) = nullptr;
    why = "StartActiveFromScript said no";
    return false;
}

std::string Cast(APawn* p, bool fake) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* w = Field<UObject*>(p, Pawn_Weapon);
    UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
    if (!w || !eb.IsLiveObject(w) || !eb.IsA(w, "SFXWeapon") || !beh || !eb.IsLiveObject(beh)) return "no weapon in hand";
    const FNameRaw nm = Field<FNameRaw>(w, Weapon_MeleePowerName);
    UObject* bp = FindBioPower(p, nm);
    const std::string name = eb.FNameToString(nm);
    if (!bp) return "it doesn't have " + name + " (`meleetry add` first)";
    APawn* target = Nearest(p, 300.0f);
    s_watch = Watch{ p, target, EngineBridge::NowMs(), 0, 0 };
    std::string how;
    const bool ok = fake ? PortCastFx::Get().PlayMelee(p, name, target, "the probe") : StartSwing(p, nm, bp, target, false, how);
    if (!ok) return name + ": " + (fake ? "not played (PortCastFx's line says why)" : how);
    return name + (fake ? " (fake)" : " (real)") + " started" + (target ? " at " + eb.NameWithNumber(target) + ", " +
           std::to_string(static_cast<int>((eb.Location(target) - eb.Location(p)).Size())) + " units off" : std::string(", nobody within 300 units"));
}
} // namespace

bool IsMeleePowerLE2(const std::string& power) { return MeleeIndex(power) != 0; }

// FakeCastLE2's way for a melee the copy hasn't got on its list: given to it first, then the swing with the fake-cast flag (the caller
// registers script and power with PortCastFx, which swallows the impact)
bool MeleeFakeLE2(APawn* copy, const FNameRaw& power, AActor* target, UObject*& scriptOut, UObject*& powerOut, std::string* why) {
    EngineBridge& eb = EngineBridge::Get();
    auto fail = [&](const std::string& w) { if (why) *why = w; return false; };
    UObject* beh = Field<UObject*>(copy, BioPawn_Behavior);
    if (!beh || !eb.IsLiveObject(beh)) return fail("the copy has no behaviour");
    if (UObject* act = Field<UObject*>(beh, ActorBehavior_CurrentModalActive)) if (eb.IsLiveObject(act)) return fail("the copy is still busy with a cast");
    UObject* bp = FindBioPower(copy, power);
    std::string gave;
    if (!bp) { gave = Give(copy); bp = FindBioPower(copy, power); }
    if (!bp) return fail("the copy has no such melee: " + gave);
    UObject* script = Field<UObject*>(bp, BioPower_Script);
    if (!script || !eb.IsLiveObject(script)) return fail("the melee has no BioPower script here");   // its impact couldn't be swallowed
    std::string how;
    if (!StartSwing(copy, power, bp, target, true, how)) { Field<uint32_t>(bp, BioPower_Flags) &= ~BioPower_bDisableDamageAndEffects; return fail(how); }
    scriptOut = script;
    powerOut = bp;
    if (why) *why = "a melee, m_bDisableDamageAndEffects" + (gave.empty() ? std::string() : "; " + gave);
    return true;
}

// client: a power our own squadmate cast here (PowerWheelRoute); true = it was a melee, and the host has been told
bool NoteOwnMelee(APawn* me, UObject* sfxPower) {
    EngineBridge& eb = EngineBridge::Get();
    if (!me || !sfxPower || !eb.IsLiveObject(sfxPower) || !eb.IsA(sfxPower, "SFXPower")) return false;
    const std::string name = eb.FNameToString(Field<FNameRaw>(sfxPower, Power_PowerName));
    const int kind = MeleeIndex(name);
    if (!kind) return false;
    if (!NetManager::Get().IsClient() || !PortCombat::Get().ClientActive()) return true;
    MeleeActionPacket p{};
    p.action = static_cast<uint8_t>(kind);
    UObject* old = Field<UObject*>(sfxPower, Power_OldPower);
    UObject* script = old && eb.IsLiveObject(old) ? Field<UObject*>(old, BioPower_Script) : nullptr;
    AActor* t = script && eb.IsLiveObject(script) ? Field<AActor*>(script, PowerScript_TargetToAimAt) : nullptr;
    if (t && (!eb.IsLiveObject(t) || t == me || !eb.IsA(t, "Pawn") || PortSquad::Get().Identify(static_cast<APawn*>(t)))) t = nullptr;
    if (t) p.victimNetID = PortCombat::Get().NetIdOf(static_cast<APawn*>(t));
    NetManager::Get().SendToHost(CH_COMBAT, p, true);
    static int s_logs = 0;
    if (++s_logs <= 12 || s_logs % 25 == 0)
        Log("Melee: our " + name + (t ? " at " + eb.NameWithNumber(t) : std::string()) + " sent to the host (" + std::to_string(s_logs) + ")");
    return true;
}

namespace {
void HostMelee(uint8_t slot, const MeleeActionPacket& p) {
    if (slot == 0 || slot >= kMaxPlayers || p.action < 1 || p.action > 2) return;
    static double s_last[kMaxPlayers] = {};
    const double now = EngineBridge::NowMs();
    if (now - s_last[slot] < 300.0) return;
    s_last[slot] = now;
    EngineBridge& eb = EngineBridge::Get();
    PortSquad& sq = PortSquad::Get();
    const std::string name = kMeleeNames[p.action - 1], who = sq.PlayerName(slot);
    APawn* comp = eb.InMission() ? sq.FindCompanion(sq.ClaimOf(slot)) : nullptr;
    const char* no = !GameState::Get().Settings().powerSync.load() ? "power sync is off" : !comp ? "no squadmate of that player here" :
                     eb.IsDownOrDead(comp) ? "that squadmate is down" : !sq.IsPuppet(comp) ? "that squadmate isn't moved by the player now" : nullptr;
    if (no) {
        static int s_logs = 0;
        if (++s_logs <= 20) Log("Melee: " + who + "'s " + name + " not shown here: " + no);
        return;
    }
    AActor* target = p.victimNetID ? reinterpret_cast<AActor*>(PortCombat::Get().PawnByNetId(p.victimNetID)) : nullptr;
    PortCastFx::Get().PlayMelee(comp, name, target, who);
}

// client: our squadmate has the melee from 3 s after we took it (once a second: a new pawn, a reload)
void KeepMelee(double now) {
    static APawn* s_pawn = nullptr;
    static double s_since = 0, s_next = 0;
    static std::string s_said;
    if (now < s_next) return;
    s_next = now + 1000.0;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = NetManager::Get().IsClient() && eb.InMission() ? PortSquad::Get().PossessedPawn() : nullptr;
    if (me != s_pawn) { s_pawn = me; s_since = now; s_said.clear(); return; }
    if (!me || now - s_since < 3000.0 || !eb.IsLiveObject(me) || !eb.IsA(me, "BioPawn") || eb.IsDownOrDead(me)) return;
    static FNameRaw s_names[2] = {};
    static bool s_have = false;
    if (!s_have && !(s_have = eb.FindName(kMeleeNames[0], s_names[0]) && eb.FindName(kMeleeNames[1], s_names[1]))) { s_next = now + 5000.0; return; }
    if (FindBioPower(me, s_names[0]) && FindBioPower(me, s_names[1])) return;
    const std::string what = Give(me);
    if (what != s_said) { s_said = what; Log("Melee: " + eb.NameWithNumber(me) + ": " + what); }
    if (!FindBioPower(me, s_names[0]) || !FindBioPower(me, s_names[1])) s_next = now + 5000.0;
}
} // namespace

void MeleeTryProbe(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    const std::vector<APawn*> pawns = MeleePawns();
    if (pawns.empty()) { Log("Probe: meleetry: no player's squadmate here"); return; }
    for (APawn* p : pawns) {
        if (!eb.IsLiveObject(p) || !eb.IsA(p, "BioPawn") || eb.IsDownOrDead(p)) { Log("Probe: meleetry: that squadmate is down or gone"); continue; }
        std::string what;
        if (arg == "add") what = Give(p);
        else if (arg.rfind("cast", 0) == 0) what = Cast(p, arg.find("fake") != std::string::npos);
        else {
            UObject* w = Field<UObject*>(p, Pawn_Weapon);
            const bool armed = w && eb.IsLiveObject(w) && eb.IsA(w, "SFXWeapon");
            const FNameRaw nm = armed ? Field<FNameRaw>(w, Weapon_MeleePowerName) : FNameRaw{};
            UObject* pm = Field<UObject*>(p, BioPawn_PowerManager);
            what = armed ? "its weapon asks for " + eb.FNameToString(nm) + ", " + (FindBioPower(p, nm) ? "it has it" : "it does NOT have it") : std::string("no weapon in hand");
            if (pm && eb.IsLiveObject(pm)) what += "; " + std::to_string(Field<TArrayRaw>(pm, PowerManager_Powers).Count) + " powers on the saved list";
        }
        Log("Probe: meleetry " + arg + ": " + eb.NameWithNumber(p) + ": " + what);
    }
}

// 2 s after a cast, ten times a second: does the body move (the swing's lunge), does the target lose health
void MeleeTryTick() {
    static bool s_registered = false;
    if (!s_registered) {
        s_registered = true;
        NetManager::Get().RegisterHandler(PacketType::MeleeAction, [](uint8_t slot, const uint8_t* d, size_t) {
            if (!NetManager::Get().IsHost()) return;
            MeleeActionPacket p; memcpy(&p, d, sizeof(p));
            HostMelee(slot, p);
        });
    }
    KeepMelee(EngineBridge::NowMs());
    if (!s_watch.pawn) return;
    const double now = EngineBridge::NowMs();
    if (now < s_watch.nextMs) return;
    EngineBridge& eb = EngineBridge::Get();
    if (now - s_watch.startMs > 2000.0 || !eb.IsLiveObject(s_watch.pawn)) { s_watch = Watch{}; return; }
    s_watch.nextMs = now + 100.0;
    UObject* beh = Field<UObject*>(s_watch.pawn, BioPawn_Behavior);
    UObject* act = beh && eb.IsLiveObject(beh) ? Field<UObject*>(beh, ActorBehavior_CurrentModalActive) : nullptr;
    std::string t = "no target";
    if (s_watch.target && eb.IsLiveObject(s_watch.target))
        t = "target health " + std::to_string(static_cast<int>(eb.GetHealth(s_watch.target))) + ", shields " + std::to_string(static_cast<int>(eb.GetShields(s_watch.target))) + ", " +
            std::to_string(static_cast<int>((eb.Location(s_watch.target) - eb.Location(s_watch.pawn)).Size())) + " units off";
    Log("Probe: meleetry +" + std::to_string(static_cast<int>(now - s_watch.startMs)) + " ms: " + (act ? "its power is running" : "no power is running") + "; " + t);
}

} // namespace PortGame
} // namespace ME3Coop
