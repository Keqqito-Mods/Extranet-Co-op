// v0.21.318: grenades in co-op, the engine steps (docs/LE1/DESIGN_grenades_2026-12-22.md).
//
// The game (E:\ME LE 1 Dump\SFXGame.txt): only the player's pawn gets a BioGrenade (BioPawnBehavior #5070, classification 5: SecondaryWeapon),
// so a squadmate's BioActiveGrenade never starts (003758). BioGrenade.MakeProjectile #14034 spawns the BioGrenadeProjectileFrisbee at the
// launcher's socket, sets Instigator and hands it the damage type and the grenade item; SetTargetPoint #14170 sends it off. Explode
// #14111 does the damage and then BioVISGrenade.ApplyGrenadeVisualImpact #15049, which only shows it.
#include "GrenadeLE1.hpp"
#include "ClassScan.hpp"

#include <cmath>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <map>
#include <sstream>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "GameState.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"
#include "AnimRefLE1.hpp"
#include "Stage1Probe.hpp"

namespace ME3Coop {
namespace GrenadeLE1 {

using namespace Sdk;

namespace {

UObject* Launcher(std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = nullptr;
    for (APawn* p : eb.CollectPawns()) {
        if (!eb.IsA(p, "SFXPawn_Player")) continue;
        UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
        UObject* w = beh && eb.IsLiveObject(beh) && eb.IsA(beh, "BioPawnBehavior") ? Field<UObject*>(beh, PawnBehavior_SecondaryWeapon) : nullptr;
        if (w && eb.IsLiveObject(w) && eb.IsA(w, "BioGrenade")) {
            if (p == eb.PlayerPawn()) return w;   // our own Shepard first (a client may also hold the host's body)
            if (!shep) shep = p;
        }
    }
    if (shep) return Field<UObject*>(Field<UObject*>(shep, BioPawn_Behavior), PawnBehavior_SecondaryWeapon);
    why = "no Shepard here has a grenade launcher";
    return nullptr;
}

std::string At(const FVector& v) {
    char b[64];
    snprintf(b, sizeof(b), "(%.0f, %.0f, %.0f)", v.X, v.Y, v.Z);
    return b;
}

} // namespace

UObject* Launch(const FVector& from, const FVector& target, bool copy, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* w = Launcher(how);
    if (!w) return nullptr;
    UObject* item = Field<UObject*>(w, BioGrenade_Item);
    if (!item || !eb.IsLiveObject(item)) { how = eb.NameWithNumber(w) + " has no grenade item"; return nullptr; }   // Explode uses it unchecked
    uint8_t frame[64] = {};                       // ReturnValue, then the function's local
    if (!eb.Call(w, "MakeProjectile", "BioGrenade", frame)) { how = "MakeProjectile not callable"; return nullptr; }
    UObject* g = *reinterpret_cast<UObject**>(frame);
    if (!g || !eb.IsLiveObject(g) || !eb.IsA(g, "BioGrenadeProjectile")) { how = "MakeProjectile gave no grenade"; return nullptr; }
    // v0.21.319 (me1-qa 003773: thrown, it flew on through the level): the game turns the world's collision on only within 50 units of the
    // aim (Tick #14159), so a point under the ground was never met. On from the start: a wall on the way stops it.
    if (!copy) Field<uint32_t>(g, Actor_CollideFlags) |= Actor_bCollideWorld;
    if (copy) {
        Parms::SetCollision sc{ 0u, 0u, 1u };
        eb.Call(g, "SetCollision", "Actor", &sc);
        Field<float>(g, Actor_LifeSpan) = 0.0f;   // ShouldExplode #14108: never by itself
    }
    Parms::SetLocation loc{ { from.X, from.Y, from.Z }, 0 };
    eb.Call(g, "SetLocation", "Actor", &loc);
    Parms::GrenadeTargetPoint tp{ { target.X, target.Y, target.Z } };
    const bool sent = eb.Call(g, "SetTargetPoint", "BioGrenadeProjectile", &tp);
    const FVector v = Field<FVector>(g, Actor_Velocity);
    how = eb.NameWithNumber(g) + (copy ? " (a copy)" : "") + " from " + At(eb.Location(static_cast<AActor*>(g))) + (loc.ReturnValue ? "" : " (SetLocation refused)") +
          " to " + At(target) + (sent ? "" : " (SetTargetPoint FAILED)") + ", velocity " + At(v) + ", life " + std::to_string(static_cast<int>(Field<float>(g, Actor_LifeSpan))) + " s";
    return g;
}

bool Blast(UObject* projectile, const FVector& at, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    std::string why;
    UObject* w = Launcher(why);
    UObject* item = w ? Field<UObject*>(w, BioGrenade_Item) : nullptr;
    bool shown = false;
    if (!item || !eb.IsLiveObject(item)) {
        how = why.empty() ? "no grenade item" : why;
    } else {
        Parms::ObjectReturn set{ nullptr };
        eb.Call(item, "GetVisualImpactSet", "BioItemGrenade", &set);
        UObject* vis = static_cast<UObject*>(set.ReturnValue);
        if (!vis || !eb.IsLiveObject(vis)) {
            how = "the item has no blast look";
        } else {
            Parms::GrenadeVisualImpact v{ { at.X, at.Y, at.Z }, { 0, 0, 1 }, { 0, 0, -1 }, nullptr };
            shown = eb.Call(vis, "ApplyGrenadeVisualImpact", "BioVISGrenade", &v);
            how = eb.NameWithNumber(vis) + (shown ? " shown at " + At(at) : std::string(" FAILED")) + ", effect " +
                  (v.ReturnValue ? eb.NameWithNumber(static_cast<UObject*>(v.ReturnValue)) : std::string("none"));
        }
    }
    if (projectile && eb.IsLiveObject(projectile) && !eb.IsPendingKill(projectile) && eb.IsA(projectile, "BioGrenadeProjectile")) {
        Parms::BoolReturn d{ 0 };
        eb.Call(projectile, "Destroy", "Actor", &d);
    }
    return shown;
}

// ---- v0.21.319: over the wire (GrenadePacket, ME1 protocol 524) ----
namespace {

constexpr double kMoveMs = 100.0;          // host: a flying grenade's place, 10 a second
constexpr double kStillMs = 1000.0;        // host: a resting one, once a second (a player who comes in late gets it too)
constexpr double kCountMs = 5000.0;        // host: the count, also without a change
constexpr double kFindMs = 1500.0;         // host: after our own throw, how long its grenade is looked for
constexpr double kCopyLostMs = 5000.0;     // client: no word of a grenade for so long: its copy goes, with no blast
constexpr double kPressMs = 400.0;         // between two presses of one player
constexpr float kReach = 3000.0f;          // client: aiming at nothing

struct Real { UObject* g = nullptr; int32_t index = 0; uint8_t id = 0, slot = 0; bool stuck = false, rest = false; FVector at, sentAt; double sentMs = 0; };
struct Copy { UObject* g = nullptr; int32_t index = 0; double heardMs = 0; };
std::vector<Real> s_real;                  // host
std::map<uint8_t, Copy> s_copies;          // client
uint8_t s_nextId = 0;
int s_lastCount = -1;
double s_findUntilMs = 0, s_findMs = 0, s_countSentMs = 0, s_pressMs[kMaxPlayers] = {};
struct Pending { bool on = false; FVector aim; double atMs = 0; } s_pending[kMaxPlayers];   // host, v0.21.321: a co-op player's throw, its arm on the way
bool s_shepThrow = false;                  // host: Shepard's own arm swings
void ThrowNow(uint8_t slot, const FVector& aim, double now);
uint64_t s_epoch = 0;
int s_logs = 0;
void Note(const std::string& s) { if (s_logs < 200 && ++s_logs) Log("GrenadeLE1: " + s); }

UObject* Inventory() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* squad = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_PlayerSquad) : nullptr;
    if (!squad || !eb.IsLiveObject(squad) || !eb.IsA(squad, "BioPlayerSquad")) return nullptr;
    Parms::ObjectReturn r{ nullptr };
    eb.Call(squad, "GetInventory", "BioPlayerSquad", &r);
    UObject* inv = static_cast<UObject*>(r.ReturnValue);
    return inv && eb.IsLiveObject(inv) && eb.IsA(inv, "BioInventory") ? inv : nullptr;
}

bool Alive(UObject* g, int32_t index) {
    EngineBridge& eb = EngineBridge::Get();
    return g && eb.IsLiveAt(g, index) && !eb.IsPendingKill(g) && !(Field<uint32_t>(g, Actor_DeleteFlags) & Actor_bDeleteMe);
}

GrenadePacket Make(GrenadeOp op, uint8_t id, uint8_t slot) {
    GrenadePacket p{};
    p.op = op;
    p.id = id;
    p.slot = slot;
    p.left = static_cast<int8_t>(s_lastCount > 100 ? 100 : s_lastCount);
    return p;
}

// v0.21.321 (me1-qa 003802): the throw's arm movement. Shepard's own comes from BioActiveGrenade: his tree's BioAnimNodeBlendCombatAction
// ('CombatActionList') blends to its child 'ThrowGrenade' (CB_Grenade1, 1.13 s, the grenade out at 0.36-0.41 s). Every squadmate's tree and the
// clients' copies of Shepard have the node with the sequence loaded, but nothing switches it there (m_eCombatState 4 alone doesn't,
// 003795). So the child is played and weighted here, as CoverLE1::FollowBlends does while a node's own blend is idle; when the node
// starts a blend of its own (a shot), it goes on from there.
constexpr double kArmMs = 1130.0, kArmInMs = 150.0, kArmOutMs = 200.0;
// v0.21.325: on (seen on both copies, 003830; off in v0.21.324 after 003806 and 003814); probe 'grenade arm off' (each copy)
bool s_armOn = true;
constexpr double kReleaseMs = 380.0;       // host: a co-op player's grenade leaves so long after its arm started
struct Arm { APawn* p = nullptr; int32_t index = 0; UObject* node = nullptr; AnimRefLE1::NodeId id; int child = 0, rest = 0; uint64_t epoch = 0; double atMs = 0; };
std::vector<Arm> s_arms;

float* ChildWeight(UObject* node, int i) {
    auto& ch = Field<TArray<uint8_t>>(node, AnimBlend_Children);
    return ch.Data && i >= 0 && i < ch.Count && ch.Count < 100 ? reinterpret_cast<float*>(ch.Data + i * AnimBlendChild_Size + AnimBlendChild_Weight) : nullptr;
}

// The pawn's CombatActionList node, its ThrowGrenade child and that child's sequence
bool FindThrow(APawn* p, UObject*& node, int& child, UObject*& seq, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
    UObject* root = mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent") ? Field<UObject*>(mesh, SkelMeshComp_Animations) : nullptr;
    std::vector<UObject*> stack{ root }, seen;
    how = "no ThrowGrenade in its anim tree";
    while (!stack.empty() && seen.size() < 1500) {
        UObject* n = stack.back(); stack.pop_back();
        if (!n || !eb.IsLiveObject(n) || !eb.IsA(n, "AnimNodeBlendBase") || std::find(seen.begin(), seen.end(), n) != seen.end()) continue;
        seen.push_back(n);
        const auto& ch = Field<TArray<uint8_t>>(n, AnimBlend_Children);
        if (!ch.Data || ch.Count <= 0 || ch.Count > 100) continue;
        const bool action = eb.IsA(n, "BioAnimNodeBlendCombatAction");
        for (int i = 0; i < ch.Count; ++i) {
            const uint8_t* c = ch.Data + i * AnimBlendChild_Size;
            UObject* anim = *reinterpret_cast<UObject* const*>(c + AnimBlendChild_Anim);
            if (!action) { stack.push_back(anim); continue; }
            if (eb.FNameToString(*reinterpret_cast<const FNameRaw*>(c + AnimBlendChild_Name)) != "ThrowGrenade") continue;
            if (!anim || !eb.IsLiveObject(anim) || !eb.IsA(anim, "AnimNodeSequence")) { how = "its ThrowGrenade is no sequence"; return false; }
            node = n; child = i; seq = anim;
            return true;
        }
    }
    return false;
}

// v0.21.323/324 (me1-qa 003806: every arm given up after one frame; 003814: refused, 0x2 is set at rest too). The node's tick (ME1 image: +0xC07AB0, its blend start +0xBF4C80, the
// blend itself +0xBFCD00) asks every frame at rest for child 0, weight 1, in 0.1 s. That request does nothing while bit 0x1 is set with
// the same values; otherwise it sets 0x2, and only with 0x2 the weights are moved. So with 0x1 and 0x4 set, 0x2 clear and the rest
// request's values in place, the node leaves our weights alone; its own next blend shows as 0x2 or as another target child.
constexpr uint32_t kBlendOn = 0x1u, kBlendMoves = 0x2u, kBlendDirect = 0x4u;
constexpr float kRestBlendTime = 0.1f;

void HoldNode(UObject* node) {
    Field<float>(node, BioBlend_TotalTime) = kRestBlendTime;
    Field<float>(node, BioBlend_TargetWeight) = 1.0f;
    uint32_t& f = Field<uint32_t>(node, BioBlend_Flags);
    f = (f & ~kBlendMoves) | kBlendOn | kBlendDirect;
}

bool StartArm(APawn* p, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    if (!p || !eb.IsLiveObject(p) || !eb.IsA(p, "BioPawn")) { how = "no BioPawn"; return false; }
    for (const Arm& a : s_arms) if (a.p == p) { how = "one is still running"; return false; }
    Arm a;
    UObject* seq = nullptr;
    if (!FindThrow(p, a.node, a.child, seq, how)) return false;
    a.rest = Field<int32_t>(a.node, BioBlend_TargetChild);
    // 0x2 is normal here: at rest each tick ends with the request setting it, and the next one clears it
    if (a.rest != 0) { how = "busy with child " + std::to_string(a.rest); return false; }
    Parms::PlayAnim pa{ 0u, 1.0f, 0.0f };
    if (!eb.Call(seq, "PlayAnim", "AnimNodeSequence", &pa)) { how = "PlayAnim FAILED"; return false; }
    a.p = p; a.index = Field<int32_t>(p, Object_Index);
    a.id = AnimRefLE1::Of(a.node);   // v0.21.344
    a.epoch = eb.WorldEpoch(); a.atMs = EngineBridge::NowMs();
    HoldNode(a.node);
    s_arms.push_back(a);
    how = eb.NameWithNumber(p) + " plays " + eb.FNameToString(Field<FNameRaw>(seq, AnimSeq_Name));
    return true;
}

void ArmTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < s_arms.size();) {
        const Arm a = s_arms[i];
        const bool live = a.epoch == eb.WorldEpoch() && eb.IsLiveAt(a.p, a.index) && AnimRefLE1::Same(a.id);
        const double t = now - a.atMs;
        const uint32_t flags = live ? Field<uint32_t>(a.node, BioBlend_Flags) : 0;
        const int target = live ? Field<int32_t>(a.node, BioBlend_TargetChild) : 0;
        const bool taken = live && ((flags & kBlendMoves) || target != a.rest);
        const bool done = !live || taken || t >= kArmMs;
        float* w = live ? ChildWeight(a.node, a.child) : nullptr;
        float* r = live ? ChildWeight(a.node, a.rest) : nullptr;
        if (w && r && !taken) {   // taken: the node blends on from the weights as they are
            const double k = done ? 0.0 : std::max(0.0, std::min(1.0, std::min(t / kArmInMs, (kArmMs - t) / kArmOutMs)));
            const int count = Field<TArray<uint8_t>>(a.node, AnimBlend_Children).Count;
            for (int c = 0; c < count; ++c) if (float* o = ChildWeight(a.node, c)) *o = 0.0f;   // a shot's child still fading out
            *w = static_cast<float>(k);
            *r = static_cast<float>(1.0 - k);
        }
        if (!done) { ++i; continue; }
        if (live) {
            if (!taken) Field<uint32_t>(a.node, BioBlend_Flags) &= ~kBlendOn;   // at rest again: its own requests count from here
            if (Field<uint8_t>(a.p, BioPawn_GrenadeThrowState) != 3) eb.Call(a.p, "StopThrowGrenade", "BioPawn", nullptr);
            char b[96];
            snprintf(b, sizeof b, taken ? ": its own blend took over after %d ms (flags 0x%X, target %d)" : ": done after %d ms (flags 0x%X, target %d)",
                     static_cast<int>(t), flags, target);
            Note("arm: " + eb.NameWithNumber(a.p) + b);
        }
        s_arms.erase(s_arms.begin() + static_cast<long>(i));
    }
}

// Host: our own Shepard's node turns to its ThrowGrenade child (his throw state leaves 3 only 0.14-0.28 s later, 003806)
struct ShepNode { APawn* p = nullptr; int32_t index = 0; UObject* root = nullptr; UObject* node = nullptr; AnimRefLE1::NodeId id; int child = -1; double triedMs = 0; } s_shepNode;

bool ShepardThrows(APawn* shep, double now) {
    EngineBridge& eb = EngineBridge::Get();
    ShepNode& s = s_shepNode;
    UObject* mesh = Field<UObject*>(shep, Pawn_Mesh);
    UObject* root = mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent") ? Field<UObject*>(mesh, SkelMeshComp_Animations) : nullptr;
    const int32_t index = Field<int32_t>(shep, Object_Index);
    if (s.p != shep || s.index != index || s.root != root || (s.node && !AnimRefLE1::Same(s.id))) { s = ShepNode(); s.p = shep; s.index = index; s.root = root; }
    if (!s.node) {
        if (s.triedMs > 0 && now - s.triedMs < 2000.0) return false;
        s.triedMs = now;
        UObject* seq = nullptr;
        std::string how;
        if (!FindThrow(shep, s.node, s.child, seq, how)) { s.node = nullptr; return false; }
        s.id = AnimRefLE1::Of(s.node);
    }
    return Field<int32_t>(s.node, BioBlend_TargetChild) == s.child;
}

void AnnounceArm(uint8_t slot) {
    if (NetManager::Get().ConnectedClientCount() > 0) NetManager::Get().Broadcast(CH_COMBAT, Make(GrenadeOp::Arm, 0, slot), true);
}

void SendState(Real& r, double now) {
    GrenadePacket p = Make(GrenadeOp::State, r.id, r.slot);
    // v0.21.320 (me1-qa 003789: stopped at a rock without sticking, its velocity kept: the clients' copies flew on and were pulled back):
    // one that hasn't moved since the last word lies still for the clients, whatever its velocity says
    if (r.sentMs > 0 && now - r.sentMs >= kMoveMs * 0.5) {
        const bool rest = (r.at - r.sentAt).Size() < 5.0f;
        if (rest && !r.rest && !r.stuck) Note("grenade #" + std::to_string(r.id) + " lies still at " + At(r.at) + " (not stuck)");
        r.rest = rest;
    }
    r.sentAt = r.at;
    p.stuck = r.stuck || r.rest ? 1 : 0;
    const FVector v = p.stuck ? FVector() : Field<FVector>(r.g, Actor_Velocity);
    p.pos[0] = r.at.X; p.pos[1] = r.at.Y; p.pos[2] = r.at.Z;
    p.vel[0] = v.X; p.vel[1] = v.Y; p.vel[2] = v.Z;
    NetManager::Get().Broadcast(CH_COMBAT, p, true);
    r.sentMs = now;
}

void Track(UObject* g, uint8_t slot, double now) {
    EngineBridge& eb = EngineBridge::Get();
    Real r;
    r.g = g;
    r.index = Field<int32_t>(g, Object_Index);
    r.id = ++s_nextId;
    r.slot = slot;
    r.at = eb.Location(static_cast<AActor*>(g));
    s_real.push_back(r);
    SendState(s_real.back(), now);
    Note("grenade #" + std::to_string(r.id) + " of Player " + std::to_string(slot + 1) + " is out (" + eb.NameWithNumber(g) + "), at " + At(r.at));
}

void HostTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (s_epoch != eb.WorldEpoch() || !eb.WorldSettled()) { s_epoch = eb.WorldEpoch(); s_real.clear(); s_lastCount = -1; s_findUntilMs = 0; s_shepThrow = false; for (Pending& q : s_pending) q.on = false; return; }
    // v0.21.321: our own Shepard's throw begins: the others' copies of him swing the arm too
    if (APawn* shep = PortSquad::Get().LocalShepard(); shep && eb.IsLiveObject(shep) && eb.IsA(shep, "BioPawn")) {
        const bool throws = s_armOn && ShepardThrows(shep, now);
        if (throws && !s_shepThrow) { AnnounceArm(0); Note("our own Shepard throws: his arm is announced"); }
        s_shepThrow = throws;
    }
    for (uint8_t s = 1; s < kMaxPlayers; ++s)
        if (s_pending[s].on && now >= s_pending[s].atMs) { s_pending[s].on = false; ThrowNow(s, s_pending[s].aim, now); }
    UObject* inv = Inventory();
    if (inv) {
        const int have = Field<int32_t>(inv, Inventory_Grenades);
        if (s_lastCount >= 0 && have == s_lastCount - 1) { s_findUntilMs = now + kFindMs; s_findMs = 0; }   // our own Shepard threw one
        if (have != s_lastCount || now - s_countSentMs > kCountMs) {
            s_lastCount = have;
            s_countSentMs = now;
            if (net.ConnectedClientCount() > 0) net.Broadcast(CH_COMBAT, Make(GrenadeOp::Count, 0, 0), true);
        }
    }
    if (now < s_findUntilMs && now - s_findMs > 50.0) {
        s_findMs = now;
        UClass* cls = eb.FindClass("BioGrenadeProjectile");
        TArray<UObject*>* objs = eb.GObjects();
        ClassScan grenades(cls);   // v0.21.365: every 50 ms after a throw
        for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !grenades.Is(o) || strncmp(eb.Name(o), "Default__", 9) == 0 || !Alive(o, i)) continue;
            bool known = false;
            for (const Real& r : s_real) known = known || r.g == o;
            if (known) continue;
            s_findUntilMs = 0;
            Track(o, 0, now);
            break;
        }
    }
    for (size_t i = 0; i < s_real.size();) {
        Real& r = s_real[i];
        if (!Alive(r.g, r.index)) {            // it went off: by a press, by its time, or on what it hit
            GrenadePacket p = Make(GrenadeOp::Blast, r.id, r.slot);
            p.pos[0] = r.at.X; p.pos[1] = r.at.Y; p.pos[2] = r.at.Z;
            net.Broadcast(CH_COMBAT, p, true);
            Note("grenade #" + std::to_string(r.id) + " went off at " + At(r.at));
            s_real.erase(s_real.begin() + static_cast<long>(i));
            continue;
        }
        const bool stuck = eb.IsA(r.g, "BioGrenadeProjectileFrisbee") && (Field<uint32_t>(r.g, GrenadeFrisbee_Flags) & 1u);
        const FVector at = eb.Location(static_cast<AActor*>(r.g));
        const bool moved = (at - r.sentAt).Size() >= 5.0f;
        const bool change = stuck != r.stuck;
        r.at = at;
        r.stuck = stuck;
        if (change) Note("grenade #" + std::to_string(r.id) + (stuck ? " sticks at " : " came loose at ") + At(at));
        if (change || now - r.sentMs > (moved || !(stuck || r.rest) ? kMoveMs : kStillMs)) SendState(r, now);
        ++i;
    }
}

void Refuse(uint8_t slot, const char* why, GrenadeRefusal code) {
    GrenadePacket p = Make(GrenadeOp::Refused, static_cast<uint8_t>(code), slot);
    NetManager::Get().SendToSlot(slot, CH_COMBAT, p, true);
    Note("Player " + std::to_string(slot + 1) + "'s grenade: refused (" + why + ")");
}

// A client's press: its own grenade that is out goes off, else a new one from its squadmate towards its aim
void HostThrow(uint8_t slot, const GrenadePacket& p, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (now - s_pressMs[slot] < kPressMs || s_pending[slot].on) return;
    s_pressMs[slot] = now;
    if (!eb.WorldSettled() || s_epoch != eb.WorldEpoch() || !eb.InMission()) return Refuse(slot, "the host isn't in a mission", GrenadeRefusal::NotNow);
    for (const Real& r : s_real) {
        if (r.slot != slot || !Alive(r.g, r.index)) continue;
        uint8_t frame[64] = {};
        const bool ok = eb.Call(r.g, "Detonate", "BioGrenadeProjectile", frame);
        Note("Player " + std::to_string(slot + 1) + " sets off grenade #" + std::to_string(r.id) + (ok ? "" : ": Detonate FAILED"));
        return;                                 // HostTick sees it gone and tells everyone
    }
    APawn* pawn = PortSquad::Get().PawnForSlot(slot);
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsDownOrDead(pawn)) return Refuse(slot, "no squadmate of theirs is up here", GrenadeRefusal::NotNow);
    UObject* inv = Inventory();
    if (!inv || Field<int32_t>(inv, Inventory_Grenades) < 1) return Refuse(slot, "none left", GrenadeRefusal::NoneLeft);
    // v0.21.321: the arm first, on every screen; the grenade leaves when it lets go (at once if this body can't play it)
    std::string arm;
    const bool swings = s_armOn && StartArm(pawn, arm);
    if (s_armOn) {
        AnnounceArm(slot);
        Note("Player " + std::to_string(slot + 1) + "'s throw: arm: " + arm);
    }
    s_pending[slot].on = true;
    s_pending[slot].aim = FVector(p.pos[0], p.pos[1], p.pos[2]);
    s_pending[slot].atMs = now + (swings ? kReleaseMs : 0.0);
}

void ThrowNow(uint8_t slot, const FVector& aim, double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* pawn = PortSquad::Get().PawnForSlot(slot);
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsDownOrDead(pawn)) return Refuse(slot, "their squadmate went down before it left", GrenadeRefusal::NotNow);
    UObject* inv = Inventory();
    if (!inv || Field<int32_t>(inv, Inventory_Grenades) < 1) return Refuse(slot, "none left", GrenadeRefusal::NoneLeft);
    const FVector me = eb.Location(pawn);
    FVector d = aim - me;
    const float len = d.Size();
    if (len < 1.0f) return Refuse(slot, "no aim", GrenadeRefusal::NotNow);
    const FVector hand(me.X, me.Y, me.Z + 40.0f);
    FVector from(hand.X + d.X / len * 60.0f, hand.Y + d.Y / len * 60.0f, hand.Z);
    Parms::ActorTrace t{};                      // from the squadmate, so it doesn't hit itself: cover right in front
    t.TraceStart = { hand.X, hand.Y, hand.Z };
    t.TraceEnd = { from.X, from.Y, from.Z };
    t.bTraceActors = 1;
    if (eb.Call(pawn, "Trace", "Actor", &t) && t.ReturnValue) from = hand;
    std::string how;
    UObject* g = Launch(from, aim, false, how);
    if (!g) return Refuse(slot, how.c_str(), GrenadeRefusal::NotNow);
    Field<int32_t>(inv, Inventory_Grenades) -= 1;
    s_lastCount = Field<int32_t>(inv, Inventory_Grenades);
    s_countSentMs = now;
    NetManager::Get().Broadcast(CH_COMBAT, Make(GrenadeOp::Count, 0, 0), true);
    Note("Player " + std::to_string(slot + 1) + "'s " + eb.NameWithNumber(pawn) + " throws: " + how + "; " + std::to_string(s_lastCount) + " left");
    Track(g, slot, now);
}

void ClientCount(const GrenadePacket& p) {
    if (p.left < 0) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* inv = eb.WorldSettled() ? Inventory() : nullptr;
    if (!inv || Field<int32_t>(inv, Inventory_Grenades) == p.left) return;
    Note("our grenades " + std::to_string(Field<int32_t>(inv, Inventory_Grenades)) + " -> the host's " + std::to_string(p.left));
    Field<int32_t>(inv, Inventory_Grenades) = p.left;
}

void ClientPacket(const GrenadePacket& p, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (p.op == GrenadeOp::Refused) {
        GameState::Get().SetStatus(static_cast<GrenadeRefusal>(p.id) == GrenadeRefusal::NoneLeft ? "Grenades: none left for the squad." : "Grenades: not now.");
        Note("the host refused our grenade (" + std::to_string(p.id) + ")");
        return;
    }
    if (!eb.WorldSettled() || s_epoch != eb.WorldEpoch()) return;
    ClientCount(p);
    if (p.op == GrenadeOp::Count) return;
    if (p.op == GrenadeOp::Arm) {               // v0.21.321: that player's throw begins
        if (!s_armOn) return;
        std::string how;
        StartArm(p.slot < kMaxPlayers ? PortSquad::Get().PawnForSlot(p.slot) : nullptr, how);
        Note("arm of Player " + std::to_string(p.slot + 1) + ": " + how);
        return;
    }
    const FVector at(p.pos[0], p.pos[1], p.pos[2]), vel(p.vel[0], p.vel[1], p.vel[2]);
    Copy& c = s_copies[p.id];
    if (p.op == GrenadeOp::Blast) {
        std::string how;
        Blast(Alive(c.g, c.index) ? c.g : nullptr, at, how);
        s_copies.erase(p.id);
        Note("grenade #" + std::to_string(p.id) + " of Player " + std::to_string(p.slot + 1) + " went off: " + how);
        return;
    }
    c.heardMs = now;
    if (!Alive(c.g, c.index)) {
        std::string how;
        const bool still = vel.Size() < 1.0f;
        c.g = Launch(at, still ? FVector(at.X, at.Y, at.Z - 10.0f) : at + vel, true, how);
        c.index = c.g ? Field<int32_t>(c.g, Object_Index) : 0;
        Note("grenade #" + std::to_string(p.id) + " of Player " + std::to_string(p.slot + 1) + ": " + how);
        if (!c.g) return;
    }
    Field<FVector>(c.g, Actor_Velocity) = p.stuck ? FVector() : vel;
    if (p.stuck || (eb.Location(static_cast<AActor*>(c.g)) - at).Size() > 80.0f) {
        Parms::SetLocation loc{ { at.X, at.Y, at.Z }, 0 };
        eb.Call(c.g, "SetLocation", "Actor", &loc);
    }
}

void DropCopy(Copy& c) {
    if (!Alive(c.g, c.index)) return;
    Parms::BoolReturn d{ 0 };
    EngineBridge::Get().Call(c.g, "Destroy", "Actor", &d);
}

void ClientTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (s_epoch != eb.WorldEpoch() || !eb.WorldSettled()) { s_epoch = eb.WorldEpoch(); s_copies.clear(); return; }
    for (auto it = s_copies.begin(); it != s_copies.end();) {
        if (now - it->second.heardMs < kCopyLostMs) { ++it; continue; }
        Note("grenade #" + std::to_string(it->first) + ": no word from the host for 5 s; its copy goes");
        DropCopy(it->second);
        it = s_copies.erase(it);
    }
}

} // namespace

bool RequestThrow(const char* how) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!net.IsClient() || !net.IsHandshaken()) return false;
    APawn* me = PortSquad::Get().PossessedPawn();
    if (!me || !eb.IsLiveObject(me) || !eb.IsA(me, "BioPawn") || eb.IsDownOrDead(me)) return false;
    // v0.21.320 (me1-qa 003785): SFXGameModeDefault.UseGrenade's own order (#26519): nothing where combat is off or while storming; the
    // weapon away: this press draws it, the next one throws
    UObject* pc = eb.PC();
    UObject* input = pc ? Field<UObject*>(pc, PlayerController_PlayerInput) : nullptr;
    Parms::BoolReturn on{ 0 };
    if (!input || !eb.IsLiveObject(input) || !eb.IsA(input, "BioPlayerInput") || !eb.Call(input, "IsCombatEnabled", "BioPlayerInput", &on) || !on.ReturnValue) {
        Note(std::string(how) + ": combat is off here; nothing asked");
        return false;
    }
    if (eb.IsA(pc, "BioPlayerController") && (Field<uint32_t>(pc, BioPC_Flags0BB0) & BioPC_bStorming)) return false;
    Parms::BoolReturn combat{ 0 };
    eb.Call(me, "IsInCombatActionState", "BioPawn", &combat);
    if (!combat.ReturnValue) {
        eb.Call(me, "DrawPrimaryWeapon", "BioPawn", nullptr);
        Note(std::string(how) + ": our weapon was away: drawn (the next press throws)");
        return false;
    }
    FVector cam; FRotator rot; float fov = 70.0f;
    if (!eb.GetCameraPOV(cam, rot, fov)) return false;
    const double k = 3.14159265358979 / 32768.0;
    const double P = static_cast<int16_t>(rot.Pitch & 0xFFFF) * k, Y = rot.Yaw * k;
    const FVector dir(static_cast<float>(std::cos(P) * std::cos(Y)), static_cast<float>(std::cos(P) * std::sin(Y)), static_cast<float>(std::sin(P)));
    FVector to(cam.X + dir.X * kReach, cam.Y + dir.Y * kReach, cam.Z + dir.Z * kReach);
    Parms::ActorTrace t{};                      // from our squadmate, so it doesn't hit itself
    t.TraceStart = { cam.X, cam.Y, cam.Z };
    t.TraceEnd = { cam.X + dir.X * 20000.0f, cam.Y + dir.Y * 20000.0f, cam.Z + dir.Z * 20000.0f };
    t.bTraceActors = 1;
    if (eb.Call(me, "Trace", "Actor", &t) && t.ReturnValue) to = FVector(t.HitLocation.X, t.HitLocation.Y, t.HitLocation.Z);
    GrenadePacket p{};
    p.op = GrenadeOp::Throw;
    p.pos[0] = to.X; p.pos[1] = to.Y; p.pos[2] = to.Z;
    net.SendToHost(CH_COMBAT, p, true);
    Note(std::string(how) + ": asked the host for a grenade towards " + At(to));
    return true;
}

void Tick() {
    NetManager& net = NetManager::Get();
    static bool s_registered = false;
    if (!s_registered) {
        s_registered = true;
        net.RegisterHandler(PacketType::Grenade, [](uint8_t slot, const uint8_t* d, size_t n) {
            if (n != sizeof(GrenadePacket)) return;
            GrenadePacket p;
            memcpy(&p, d, sizeof(p));
            for (int i = 0; i < 3; ++i)
                if (!std::isfinite(p.pos[i]) || !std::isfinite(p.vel[i]) || std::fabs(p.pos[i]) > 1.0e6f || std::fabs(p.vel[i]) > 1.0e5f) return;
            const double at = EngineBridge::NowMs();
            if (NetManager::Get().IsHost()) {
                if (p.op == GrenadeOp::Throw && slot > 0 && slot < kMaxPlayers) HostThrow(slot, p, at);   // the slot is the connection's
            } else if (NetManager::Get().IsClient() && p.op != GrenadeOp::Throw) {
                ClientPacket(p, at);
            }
        });
    }
    const double now = EngineBridge::NowMs();
    ArmTick(now);
    if (net.IsActive() && net.IsHost()) { HostTick(now); return; }
    if (!s_real.empty()) s_real.clear();
    for (Pending& q : s_pending) q.on = false;
    s_lastCount = -1;
    if (net.IsClient() && net.IsHandshaken()) { ClientTick(now); return; }
    if (s_epoch == EngineBridge::Get().WorldEpoch()) for (auto& c : s_copies) DropCopy(c.second);
    s_copies.clear();
}

void Probe(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(arg);
    if (arg == "ask") { if (!RequestThrow("probe")) Log("Probe: grenade ask: not sent (a client playing a squadmate, weapon out)"); return; }
    std::string what, who;
    float units = 800.0f;
    in >> what >> who >> units;
    auto each = [&](auto fn) {
        UClass* cls = eb.FindClass("BioGrenadeProjectile");
        TArray<UObject*>* objs = eb.GObjects();
        for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, cls) || strncmp(eb.Name(o), "Default__", 9) == 0 || eb.IsPendingKill(o) ||
                (Field<uint32_t>(o, Actor_DeleteFlags) & Actor_bDeleteMe)) continue;
            fn(o);
        }
    };
    if (what == "list" || what == "boom") {
        std::vector<UObject*> all;
        each([&](UObject* o) { all.push_back(o); });
        Log("Probe: grenade " + what + ": " + std::to_string(all.size()) + " in the world");
        for (UObject* o : all) {
            const FVector at = eb.Location(static_cast<AActor*>(o));
            const bool copy = Field<float>(o, Actor_LifeSpan) <= 0.0f;
            std::string how = At(at) + ", velocity " + At(Field<FVector>(o, Actor_Velocity)) + ", stuck " +
                (eb.IsA(o, "BioGrenadeProjectileFrisbee") && (Field<uint32_t>(o, GrenadeFrisbee_Flags) & 1u) ? "yes" : "no") + (copy ? ", a copy" : "");
            if (what == "boom" && copy) {
                std::string b;
                Blast(o, at, b);
                how += "; blast: " + b;
            } else if (what == "boom") {          // the game's own, with its damage (BioGrenadeProjectileFrisbee.Detonate #14166)
                uint8_t frame[64] = {};           // its locals
                how += eb.Call(o, "Detonate", "BioGrenadeProjectile", frame) ? "; set off" : "; Detonate FAILED";
            }
            Log("Probe: grenade " + what + ":   " + how);
        }
        return;
    }
    if (what == "arm" && (who == "on" || who == "off")) {
        s_armOn = who == "on";
        Log("Probe: grenade arm: the throwing arm movement is " + who + " on this copy");
        return;
    }
    if ((what != "throw" && what != "copy" && what != "arm") || who.empty()) {
        Log("Probe: grenade [info] | ask | throw <pawn> [units] | copy <pawn> [units] | arm <pawn>|on|off | boom | list");
        return;
    }
    APawn* p = Stage1Probe::Get().FindPawn(who);
    if (!p || !eb.IsLiveObject(p)) { Log("Probe: grenade " + what + ": no pawn '" + who + "'"); return; }
    if (what == "arm") {
        std::string how;
        const bool ok = StartArm(p, how);
        Log("Probe: grenade arm: " + std::string(ok ? "" : "nothing: ") + how);
        return;
    }
    const float yaw = static_cast<float>(eb.Rotation(p).Yaw) * 3.14159265f / 32768.0f;
    const FVector me = eb.Location(p);
    const FVector dir(std::cos(yaw), std::sin(yaw), 0.0f);
    const FVector from(me.X + dir.X * 60.0f, me.Y + dir.Y * 60.0f, me.Z + 40.0f);
    const FVector to(me.X + dir.X * units, me.Y + dir.Y * units, me.Z - 40.0f);
    std::string how;
    UObject* g = Launch(from, to, what == "copy", how);
    Log("Probe: grenade " + what + ": for " + eb.NameWithNumber(p) + ": " + (g ? "" : "nothing: ") + how);
}

} // namespace GrenadeLE1
} // namespace ME3Coop
