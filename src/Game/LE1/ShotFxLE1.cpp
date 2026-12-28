// v0.21.12 (ME1 D1/D8, the 13-14 Nov session: "Players 2 and 3 can fire, but the host doesn't see it"; the host's fire didn't
// show for the clients either). PortFx's shot sync reads Pawn.ShotCount / FlashLocation and replays with
// Pawn.FlashLocationUpdated, but none of those work in ME1: its weapons count their own shots (ABioWeaponRanged.ShotCount, raised
// by the native TickFire, set back to 0 by FireOn; SFXGame.txt #10718 / #10812) and FlashLocationUpdated draws nothing on a copy
// (me1-qa 001329). This registers PortFx's ShotSupport for ME1:
//   count: the held BioWeaponRanged's ShotCount.
//   aim:   our own pawn's shot goes along the camera's line (GetCameraPOV, traced past our pawn); another pawn's (the host's
//          enemies) from its weapon's muzzle (GetMuzzleLoc) along its controller's rotation. Trace through Actor.Trace on our PC.
//   play:  cosmetic only, never TickFire/FireOn (those fire real traces that deal damage): a tracer per shot
//          (BioWeaponRanged.DoBulletTraceEffect, native, "the bullet trace effect"; up to 3 a call), the muzzle flash
//          (SetMuzzleFlashState TRUE) and the weapon's while-firing effect (GetVisualEffect(5, TRUE).SetPaused(FALSE), as FireOn).
//   stop:  SetMuzzleFlashState FALSE and ReleaseVisualEffect(5), as FireOff.
//   sound: v0.21.383, the muzzle flash effect's oSoundCue through Actor.PlaySound on the pawn, one per replayed message (50-100 ms), as
//          the game's own shot takes it. PlayWeaponSound isn't it (it goes to the local player's HUD).

#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "PortFx.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace ShotFxLE1 {

using namespace Sdk;

namespace {

std::unordered_set<APawn*> s_firing;   // copies whose muzzle flash and while-firing effect we turned on
int s_playLogs = 0;

UObject* RangedWeapon(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsA(pawn, "BioPawn")) return nullptr;
    UObject* w = Field<UObject*>(pawn, Pawn_Weapon);
    if (!w || !eb.IsLiveObject(w) || eb.IsPendingKill(w) || !eb.IsA(w, "BioWeaponRanged")) return nullptr;
    return w;
}

FVector Direction(const FRotator& r) {
    const double k = 6.283185307179586 / 65536.0;
    const double p = r.Pitch * k, y = r.Yaw * k;
    return FVector(static_cast<float>(std::cos(p) * std::cos(y)), static_cast<float>(std::cos(p) * std::sin(y)), static_cast<float>(std::sin(p)));
}

// The first thing on the line from `from` to `to` (actors too); the end point when nothing is hit. `actor` = what was hit.
FVector TraceTo(const FVector& from, const FVector& to, UObject** actor = nullptr) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (actor) *actor = nullptr;
    Parms::ActorTrace t{};
    t.TraceStart = { from.X, from.Y, from.Z };
    t.TraceEnd = { to.X, to.Y, to.Z };
    t.bTraceActors = 1;
    if (!pc || !eb.Call(pc, "Trace", "Actor", &t)) return to;
    if (actor) *actor = static_cast<UObject*>(t.ReturnValue);
    const FVector hit(t.HitLocation.X, t.HitLocation.Y, t.HitLocation.Z);
    return (t.ReturnValue || hit.SizeSquared() > 1.0f) ? hit : to;
}
// v0.21.14 (me1-qa 001415: every hit point the client sent was within ~250 units of its Kaidan, the drone it faced 3351 off): the
// line's first hit that close to the shooter (our hidden Shepard beside it, its own collision, the floor at its feet) is passed
// through, up to 4 times; the first 8 lines are logged with what each try hit
constexpr float kNearShooter = 300.0f;
int s_aimLogs = 0;
FVector TraceFrom(APawn* shooter, FVector start, const FVector& dir, float range, std::string* note) {
    EngineBridge& eb = EngineBridge::Get();
    const FVector at = eb.Location(shooter);
    const FVector end = start + dir * range;
    FVector hit = end;
    for (int i = 0; i < 4; ++i) {
        UObject* a = nullptr;
        hit = TraceTo(start, end, &a);
        const float d = (hit - at).Size();
        if (note) {
            char b[120];
            std::snprintf(b, sizeof b, "%s%s at %.0f from the shooter", i ? "; then " : "", a ? eb.NameWithNumber(a).c_str() : "nothing (the line's end)", d);
            *note += b;
        }
        if (d >= kNearShooter || (hit - end).SizeSquared() < 1.0f) break;
        start = hit + dir * 40.0f;
        hit = end;
    }
    return hit;
}

// v0.21.14 (me1-qa 001417: a single-shot weapon sent only its first burst: FireOn set ShotCount back to 0 and the shot raised it
// to 1 again between two looks, so it never moved): a running total per weapon. A new StartFireTime (FireOn's reset) adds that
// burst's whole ShotCount; otherwise the rise (a drop: counted from 0).
struct WeaponCount { int32_t shots = 0; float start = 0; int32_t total = 0; };
std::unordered_map<UObject*, WeaponCount> s_counts;
int32_t Count(APawn* pawn, UObject** weapon) {
    UObject* w = RangedWeapon(pawn);
    if (weapon) *weapon = w;
    if (!w) return -1;
    const int32_t sc = Field<int32_t>(w, WeaponRanged_ShotCount);
    const float st = Field<float>(w, WeaponRanged_StartFireTime);
    if (s_counts.size() > 256) s_counts.clear();
    auto it = s_counts.find(w);
    if (it == s_counts.end()) { s_counts[w] = WeaponCount{ sc, st, 0 }; return 0; }
    WeaponCount& c = it->second;
    int32_t added = 0;
    if (st != c.start) added = sc;                  // a new burst since the last look: all its shots
    else added = sc >= c.shots ? sc - c.shots : sc;
    if (added < 0 || added > 1000) added = 0;
    c.total += added; c.shots = sc; c.start = st;
    return c.total;
}

bool Aim(APawn* pawn, bool own, FVector& hit) {
    EngineBridge& eb = EngineBridge::Get();
    if (own) {
        FVector cam; FRotator camRot; float fov = 0;
        if (!eb.GetCameraPOV(cam, camRot, fov)) return false;
        // v0.21.14 (001417: the camera's rotation gave hit points high in the air): the aim is our controller's rotation
        // (UE3's GetAdjustedAim starts from it), from the camera's place
        UObject* pc = eb.PC();
        const FRotator rot = pc ? eb.Rotation(reinterpret_cast<AActor*>(pc)) : camRot;
        const FVector dir = Direction(rot);
        // start beside our pawn along the camera's line, so the trace doesn't stop on our own pawn behind the reticle
        const float past = (eb.Location(pawn) - cam).Size() + 60.0f;
        std::string note;
        hit = TraceFrom(pawn, cam + dir * past, dir, 15000.0f, s_aimLogs < 8 ? &note : nullptr);
        if (s_aimLogs < 8) {
            ++s_aimLogs;
            const FVector at = eb.Location(pawn);
            char b[260];
            std::snprintf(b, sizeof b, "ShotFx: our shot's line: camera (%.0f, %.0f, %.0f) pitch %d yaw %d, controller pitch %d yaw %d (used), %s (%.0f, %.0f, %.0f); hit (%.0f, %.0f, %.0f): ",
                          cam.X, cam.Y, cam.Z, camRot.Pitch, camRot.Yaw, rot.Pitch, rot.Yaw, eb.NameWithNumber(pawn).c_str(), at.X, at.Y, at.Z, hit.X, hit.Y, hit.Z);
            Log(b + note);
        }
        return true;
    }
    UObject* w = RangedWeapon(pawn);
    if (!w) return false;
    Parms::MuzzleLoc m{};
    if (!eb.Call(w, "GetMuzzleLoc", "BioWeaponRanged", &m)) return false;
    const FVector muzzle(m.ReturnValue.X, m.ReturnValue.Y, m.ReturnValue.Z);
    if (muzzle.SizeSquared() < 1.0f) return false;
    UObject* ctl = Field<UObject*>(pawn, Pawn_Controller);
    const FRotator rot = ctl && eb.IsLiveObject(ctl) ? eb.Rotation(reinterpret_cast<AActor*>(ctl)) : eb.Rotation(pawn);
    hit = TraceFrom(pawn, muzzle, Direction(rot), 10000.0f, nullptr);
    return true;
}

bool Play(APawn* pawn, int shots, const FVector& hitIn, std::string* what) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* w = RangedWeapon(pawn);
    if (!w) { if (what) *what = "no ranged weapon in hand"; return false; }
    FVector at = hitIn;
    if (at.SizeSquared() < 1.0f) at = eb.Location(pawn) + Direction(eb.Rotation(pawn)) * 2000.0f;   // no hit point: straight ahead
    std::string how;
    if (s_firing.size() > 64) s_firing.clear();   // copies gone without a stop (a load): forget them
    if (s_firing.insert(pawn).second) {
        Parms::MuzzleFlashState mf{ 1u };
        const bool flash = eb.Call(w, "SetMuzzleFlashState", "BioWeaponRanged", &mf);
        bool loop = false;
        if (Field<uint32_t>(w, WeaponRanged_Flags548) & WeaponRanged_bIsMuzzleFlashVFXEnabled) {
            Parms::WeaponVisualEffect ve{ WeaponVfx_WhileFiring, {}, 1u, nullptr };
            if (eb.Call(w, "GetVisualEffect", "BioWeaponRanged", &ve) && ve.ReturnValue && eb.IsLiveObject(static_cast<UObject*>(ve.ReturnValue))) {
                Parms::VisualEffectSetPaused sp{ 0u, 0u, 0u };
                loop = eb.Call(static_cast<UObject*>(ve.ReturnValue), "SetPaused", "BioVisualEffect", &sp);
            }
        }
        how = std::string("muzzle flash ") + (flash ? "on" : "FAILED") + ", while-firing effect " + (loop ? "on" : "none");
    }
    // v0.21.70 (D1, the 23 Nov session: no muzzle flash on the other screen): the per-shot flash is the weapon's MUZZLE_FLASH
    // visual effect (EBioWeaponVisualEffect 1, SFXGame.txt #10987); the while-firing loop above is only for automatic fire
    // (FireOn). Restarted each replayed shot burst, as an effect's spawn (SetState(BVFX_SPAWN, TRUE), as PreTeleport's VFX).
    bool burst = false;
    {
        Parms::WeaponVisualEffect ve{ WeaponVfx_MuzzleFlash, {}, 1u, nullptr };
        if (eb.Call(w, "GetVisualEffect", "BioWeaponRanged", &ve) && ve.ReturnValue && eb.IsLiveObject(static_cast<UObject*>(ve.ReturnValue))) {
            Parms::VisualEffectSetState ss{ 0, {}, 1u, 0u, 0u, 0u };
            burst = eb.Call(static_cast<UObject*>(ve.ReturnValue), "SetState", "BioVisualEffect", &ss);
            // v0.21.383 (L3 of the 27 Dec session)
            UObject* cue = Field<UObject*>(static_cast<UObject*>(ve.ReturnValue), BioVisualEffect_oSoundCue);
            std::string heard = "none on this weapon";
            if (cue && eb.IsLiveObject(cue) && eb.IsA(cue, "SoundCue")) {
                Parms::CueDuration cd{ -1.0f };
                const bool known = eb.Call(cue, "GetCueDuration", "SoundCue", &cd);
                const float len = cd.ReturnValue;
                if (known && std::isfinite(len) && len >= 0.0f && len < 20.0f) {   // a looping cue would never end
                    const FVector from = eb.Location(pawn);
                    Parms::ActorPlaySound ps{ cue, 1u, 0u, 0u, { from.X, from.Y, from.Z }, 0u };
                    heard = eb.Call(pawn, "PlaySound", "Actor", &ps) ? "played " : "FAILED ";
                } else heard = "loops or its length is unknown, not played ";
                char b[24];
                std::snprintf(b, sizeof b, " (%.1f s)", len);
                heard += eb.Name(cue) + std::string(b);
            }
            static std::unordered_set<std::string> s_heard;   // once per sound
            if (s_heard.size() < 60 && s_heard.insert(heard).second) Log("ShotFx: " + eb.NameWithNumber(pawn) + "'s shot sound: " + heard);
        }
    }
    const int tracers = shots < 3 ? shots : 3;
    int drawn = 0;
    for (int i = 0; i < tracers; ++i) {
        Parms::BulletTraceEffect bt{ { at.X, at.Y, at.Z } };
        if (eb.Call(w, "DoBulletTraceEffect", "BioWeaponRanged", &bt)) ++drawn;
    }
    if (what) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%d tracer(s) to (%.0f, %.0f, %.0f)%s", drawn, at.X, at.Y, at.Z, hitIn.SizeSquared() < 1.0f ? " (no hit point: 2000 ahead)" : "");
        *what = buf + std::string(burst ? "; flash burst" : "; no flash effect") + (how.empty() ? std::string() : "; " + how);
    }
    return drawn > 0;
}

void Stop(APawn* pawn) {
    if (!s_firing.erase(pawn)) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* w = RangedWeapon(pawn);
    if (!w) return;
    Parms::MuzzleFlashState mf{ 0u };
    eb.Call(w, "SetMuzzleFlashState", "BioWeaponRanged", &mf);
    Parms::ReleaseWeaponVisualEffect rv{ WeaponVfx_WhileFiring };
    eb.Call(w, "ReleaseVisualEffect", "BioWeaponRanged", &rv);
    if (s_playLogs < 6) { ++s_playLogs; Log("ShotFx: " + eb.NameWithNumber(pawn) + "'s replayed fire stopped (muzzle flash off, while-firing effect released)"); }
}

const PortGame::ShotSupport kShotSupport{ &Count, &Aim, &Play, &Stop };
const bool s_registered = (PortGame::RegisterShotSupport(&kShotSupport), true);

} // namespace

// v0.21.261 (StateNetLE1 firing.player<n>): a copy whose replayed fire plays here now (on from its first shot, off 1.5 s after its last)
bool IsFiring(const APawn* pawn) { return pawn && s_firing.count(const_cast<APawn*>(pawn)) != 0; }
void ResetAimLogs() { s_aimLogs = 0; }   // v0.21.334: the `gun` probe: 8 more lines of our shots

} // namespace ShotFxLE1
} // namespace ME3Coop
