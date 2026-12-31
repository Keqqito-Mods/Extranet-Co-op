#include "ClientCamera.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>

#include "Core/Log.hpp"
#include "GameState.hpp"
#include "SquadManager.hpp"
#include "SyncActions.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr double kSlowFrameMs = 33.4;        // perfwatch: frames longer than this count as hitches
static constexpr int kMaxTraceLines = 600;          // camtrace: ~10 s at 60 fps

ClientCamera& ClientCamera::Get() {
    static ClientCamera instance;
    return instance;
}

bool ClientCamera::Read(const APawn* pawn, CamValues& out) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "BioPawn")) return false;
    out.hookOffset = Field<FVector>(pawn, BioPawn_CameraHookOffset);
    out.armOffset = Field<FVector>(pawn, BioPawn_CameraArmOffset);
    out.hookScale = Field<float>(pawn, BioPawn_CameraHookScale);
    out.armScale = Field<float>(pawn, BioPawn_CameraArmScale);
    return true;
}

void ClientCamera::Write(APawn* pawn, const CamValues& v) {
    Field<FVector>(pawn, BioPawn_CameraHookOffset) = v.hookOffset;
    Field<FVector>(pawn, BioPawn_CameraArmOffset) = v.armOffset;
    Field<float>(pawn, BioPawn_CameraHookScale) = v.hookScale;
    Field<float>(pawn, BioPawn_CameraArmScale) = v.armScale;
}

std::string ClientCamera::Describe(const CamValues& v) {
    char s[200];
    snprintf(s, sizeof(s), "hook x%.2f (%.0f,%.0f,%.0f) arm x%.2f (%.0f,%.0f,%.0f)", v.hookScale, v.hookOffset.X,
             v.hookOffset.Y, v.hookOffset.Z, v.armScale, v.armOffset.X, v.armOffset.Y, v.armOffset.Z);
    return s;
}

APawn* ClientCamera::ViewPawn() const {
    APawn* p = SquadManager::Get().PossessedPawn();
    return p ? p : EngineBridge::Get().PlayerPawn();
}

void ClientCamera::OnSessionEnded() {
    // SquadManager releases possession first; the next Tick restores the squadmate's own values.
    m_traceUntilMs = 0;
}

void ClientCamera::NoteTickCost(double ms) {
    if (m_perfUntilMs <= 0) return;
    m_sumTick += ms;
    m_maxTick = std::max(m_maxTick, ms);
}

// v0.8.1 (Cowork R5: with RotationRate 500000 Garrus's pawn yaw still trailed the controller by ~1,060
// units a frame, max 8,644; Shepard's matches it every frame). The cap isn't the turn rate (henchman
// turn-in-place or rotation interpolation are the likely owners), so while possessed, outside cover and
// custom actions, the pawn's yaw and DesiredRotation are set to the controller's yaw each tick. Our tick
// runs in PlayerTick, before the pawn's physics, which then has nothing left to rotate toward.
void ClientCamera::YawTick() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* comp = SquadManager::Get().PossessedPawn();
    UObject* pc = eb.PC();
    if (!comp || !pc || !GameState::Get().Settings().snapSquadYaw.load() || !eb.IsA(comp, "BioPawn")) { m_yawSnapPawn = nullptr; m_coverSkipLogs = 0; m_coverSkipSinceMs = 0; m_coverSkipLogged = false; return; }
    // v0.10.1 (Cowork fix 2): a CoverType that sticks after leaving cover brings the old lag back with
    // no log line; say so once per cover stay longer than 2 s (capped per world), and when it ends.
    const uint8_t coverType = Field<uint8_t>(comp, BioPawn_CoverType);
    const double now = EngineBridge::NowMs();
    if (coverType != 0) {
        if (m_coverSkipSinceMs <= 0) m_coverSkipSinceMs = now;
        if (!m_coverSkipLogged && now - m_coverSkipSinceMs > 2000.0 && m_coverSkipLogs < 6) {
            m_coverSkipLogged = true;
            ++m_coverSkipLogs;
            Log("ClientCamera: " + eb.NameWithNumber(comp) + " doesn't face where you look: in cover (CoverType " + std::to_string(coverType) +
                ") for 2 s. If you already left cover, CoverType is stuck");
        }
        return;
    }
    if (m_coverSkipLogged) Log("ClientCamera: " + eb.NameWithNumber(comp) + " out of cover after " + std::to_string(static_cast<int>((now - m_coverSkipSinceMs) / 1000.0)) + " s; faces where you look again");
    m_coverSkipSinceMs = 0;
    m_coverSkipLogged = false;
    if (Field<int32_t>(comp, BioPawn_CurrentCustomAction) != 0) return;
    if (SyncActions::Get().ClientGrabbed()) return;   // v0.21.270 (E655-1): an enemy holds it: it faces as on the host
    // v0.11.0 (two-PC: the client's vault over cover played in place 9 times out of 10): leave the rotation
    // alone outside plain walking (vaults, mantles, falls, ladders run their own root motion).
    if (Field<uint8_t>(comp, Actor_Physics) != 1) return;
    const FRotator cur = eb.Rotation(comp);
    const int32_t want = Field<FRotator>(pc, Actor_Rotation).Yaw;
    const int diff = static_cast<int16_t>(static_cast<uint16_t>((want - cur.Yaw) & 0xFFFF));
    if (comp != m_yawSnapPawn) {
        m_yawSnapPawn = comp;
        Log("ClientCamera: " + eb.NameWithNumber(comp) + " now faces where you look every frame (was " + std::to_string(std::abs(diff)) +
            " units behind; outside cover and actions)");
    }
    if (std::abs(diff) < 32) return;
    const FRotator r(0, want, 0);
    Parms::SetRotation p{ { r.Pitch, r.Yaw, r.Roll }, 0 };
    eb.Call(comp, "SetRotation", "Actor", &p);
    Field<FRotator>(comp, Pawn_DesiredRotation) = r;
}

void ClientCamera::Tick() {
    const double now = EngineBridge::NowMs();
    ApplyTick();
    PuppetFacingTick();   // v0.21.271
    YawTick();
    if (m_traceUntilMs > 0) TraceTick(now);
    if (m_perfUntilMs > 0) PerfTick(now);
}

// While possessing, the squadmate uses our Shepard's camera hook/arm with the hook scaled by the
// setting (v0.7.1, Cowork S2.17c: the arm offsets are all 0, so only the hook moves the camera; x1.3
// pulls it back and up), and turns as fast as Shepard (S2.17e: Garrus's body turned ~6 deg per frame
// and trailed the camera by up to 55 deg: Actor.RotationRate). Both restored when control ends.
void ClientCamera::ApplyTick() {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    APawn* comp = sm.PossessedPawn();
    const bool want = comp && GameState::Get().Settings().matchShepardCamera.load();
    const int pct = std::max(50, std::min(250, GameState::Get().Settings().squadCameraHookPct.load()));

    if (m_appliedPawn && (m_appliedPawn != comp || !want || pct != m_appliedPct)) {
        if (sm.IsLivePawn(m_appliedPawn) && !eb.IsPendingKill(m_appliedPawn)) {
            Write(m_appliedPawn, m_saved);
            Field<FRotator>(m_appliedPawn, Actor_RotationRate) = m_savedRotationRate;
            if (m_appliedPawn != comp || !want)
                Log("ClientCamera: restored " + eb.NameWithNumber(m_appliedPawn) + "'s camera: " + Describe(m_saved));
        }
        m_appliedPawn = nullptr;
    }
    if (!want || m_appliedPawn) return;
    APawn* shep = sm.OriginalShepard();
    CamValues shepV, compV;
    if (!sm.IsLivePawn(shep) || !Read(shep, shepV) || !Read(comp, compV)) return;
    m_saved = compV;
    m_savedRotationRate = Field<FRotator>(comp, Actor_RotationRate);
    m_appliedPawn = comp;
    m_appliedPct = pct;
    CamValues v = shepV;
    v.hookScale = shepV.hookScale * (pct / 100.0f);
    Write(comp, v);
    const FRotator shepRate = Field<FRotator>(shep, Actor_RotationRate);
    FRotator rate = m_savedRotationRate;
    rate.Yaw = std::max(rate.Yaw, shepRate.Yaw);
    Field<FRotator>(comp, Actor_RotationRate) = rate;
    char line[120];
    snprintf(line, sizeof(line), "; turn rate %d -> %d (Shepard %d)", m_savedRotationRate.Yaw, rate.Yaw, shepRate.Yaw);
    Log("ClientCamera: " + eb.NameWithNumber(comp) + " camera " + Describe(compV) + " -> " + Describe(v) + " (Shepard's, hook " +
        std::to_string(pct) + "%)" + line);
}

void ClientCamera::ProbeInfo() {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    std::ostringstream o;
    o << "caminfo:";
    UObject* pc = eb.PC();
    UObject* cam = pc ? Field<UObject*>(pc, PC_PlayerCamera) : nullptr;
    if (cam && eb.IsA(cam, "SFXCameraNativeBase")) {
        UObject* mode = Field<UObject*>(cam, SFXCamera_CurrentCameraMode);
        o << " camera " << eb.Name(eb.ClassOf(cam)) << ", mode " << (mode ? eb.NameWithNumber(mode) : std::string("None"))
          << " (" << (mode ? eb.Name(eb.ClassOf(mode)) : "-") << ")";
    } else {
        o << " camera " << (cam ? eb.Name(eb.ClassOf(cam)) : "None");
    }
    APawn* view = ViewPawn();
    FVector camLoc; FRotator camRot; float fov = 0;
    if (view && eb.GetCameraPOV(camLoc, camRot, fov)) {
        const FVector d = camLoc - eb.Location(view);
        char s[160];
        snprintf(s, sizeof(s), "; camera %.0f units from %s (dz %.0f), fov %.1f", d.Size(), eb.NameWithNumber(view).c_str(), d.Z, fov);
        o << s;
    }
    Log(o.str());
    APawn* list[3] = { eb.PlayerPawn(), sm.OriginalShepard(), sm.PossessedPawn() };
    const char* what[3] = { "our pawn", "our Shepard", "possessed" };
    for (int i = 0; i < 3; ++i) {
        CamValues v;
        if (!list[i] || (i > 0 && list[i] == list[0])) continue;
        if (Read(list[i], v)) Log(std::string("caminfo: ") + what[i] + " " + eb.NameWithNumber(list[i]) + ": " + Describe(v));
    }
    if (m_appliedPawn) Log("caminfo: Shepard's values are applied; squadmate's own: " + Describe(m_saved));
}

// camset <hookScale> <armScale> [hx hy hz [ax ay az]]: write onto the view pawn (tuning).
// camset copy: Shepard's values onto the view pawn. camset restore: the saved squadmate values back.
void ClientCamera::ProbeSet(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* view = ViewPawn();
    CamValues v;
    if (!Read(view, v)) { Log("camset: no BioPawn to adjust"); return; }
    if (args == "restore") {
        if (m_appliedPawn == view) Write(view, m_saved);
        Log("camset: " + eb.NameWithNumber(view) + " -> " + Describe(m_appliedPawn == view ? m_saved : v));
        return;
    }
    if (args == "copy") {
        CamValues shepV;
        APawn* shep = SquadManager::Get().OriginalShepard();
        if (!shep) shep = SquadManager::Get().LocalShepard();
        if (!Read(shep, shepV)) { Log("camset copy: no Shepard"); return; }
        Write(view, shepV);
        Log("camset: copied Shepard's camera onto " + eb.NameWithNumber(view) + ": " + Describe(shepV));
        return;
    }
    float f[8] = { v.hookScale, v.armScale, v.hookOffset.X, v.hookOffset.Y, v.hookOffset.Z, v.armOffset.X, v.armOffset.Y, v.armOffset.Z };
    std::istringstream in(args);
    int n = 0;
    for (; n < 8 && (in >> f[n]); ++n) {}
    if (n == 0) { Log("camset: usage camset <hookScale> <armScale> [hx hy hz [ax ay az]] | copy | restore"); return; }
    v.hookScale = f[0]; v.armScale = f[1];
    v.hookOffset = FVector(f[2], f[3], f[4]);
    v.armOffset = FVector(f[5], f[6], f[7]);
    Write(view, v);
    Log("camset: " + eb.NameWithNumber(view) + " -> " + Describe(v));
}

void ClientCamera::ProbeTrace(const std::string& args) {
    double secs = args.empty() ? 5.0 : std::atof(args.c_str());
    secs = std::max(0.5, std::min(10.0, secs));
    m_traceStartMs = EngineBridge::NowMs();
    m_traceUntilMs = m_traceStartMs + secs * 1000.0;
    m_lastTraceMs = 0;
    m_traceBuf = "camtrace: ms dt | PC yaw pitch | pawn yaw | camera yaw pitch | camera-pawn distance\n";
    m_traceLines = 0;
    Log("camtrace: recording " + std::to_string(static_cast<int>(secs)) + " s (move the mouse steadily)");
}

// One line per frame, buffered and written at the end so the log write itself doesn't add hitches.
void ClientCamera::TraceTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    APawn* view = ViewPawn();
    if (pc && view && m_traceLines < kMaxTraceLines) {
        const FRotator pcRot = Field<FRotator>(pc, Actor_Rotation);
        const FRotator pawnRot = eb.Rotation(view);
        FVector camLoc; FRotator camRot; float fov = 0;
        const bool haveCam = eb.GetCameraPOV(camLoc, camRot, fov);
        char s[200];
        snprintf(s, sizeof(s), "%6.1f %5.1f | %6d %6d | %6d | %6d %6d | %.0f\n",
                 now - m_traceStartMs, m_lastTraceMs > 0 ? now - m_lastTraceMs : 0.0,
                 pcRot.Yaw & 0xFFFF, pcRot.Pitch & 0xFFFF, pawnRot.Yaw & 0xFFFF,
                 haveCam ? (camRot.Yaw & 0xFFFF) : -1, haveCam ? (camRot.Pitch & 0xFFFF) : -1,
                 haveCam ? (camLoc - eb.Location(view)).Size() : -1.0f);
        m_traceBuf += s;
        ++m_traceLines;
    }
    m_lastTraceMs = now;
    if (now >= m_traceUntilMs) {
        m_traceUntilMs = 0;
        Log(m_traceBuf + "camtrace: done (" + std::to_string(m_traceLines) + " frames)");
        m_traceBuf.clear();
    }
}

void ClientCamera::ProbePerf(const std::string& args) {
    const double secs = args.empty() ? 30.0 : std::atof(args.c_str());
    if (secs <= 0) { m_perfUntilMs = 0; Log("perfwatch: off"); return; }
    m_perfUntilMs = EngineBridge::NowMs() + std::min(600.0, secs) * 1000.0;
    m_perfWindowStart = 0;
    m_lastFrameMs = 0;
    Log("perfwatch: frame times for " + std::to_string(static_cast<int>(std::min(600.0, secs))) + " s, one line per second");
}

void ClientCamera::PerfTick(double now) {
    if (m_lastFrameMs > 0) {
        const double dt = now - m_lastFrameMs;
        ++m_frames;
        m_sumDt += dt;
        m_maxDt = std::max(m_maxDt, dt);
        if (dt > kSlowFrameMs) ++m_slowFrames;
    }
    m_lastFrameMs = now;
    if (m_perfWindowStart <= 0) m_perfWindowStart = now;
    if (now - m_perfWindowStart >= 1000.0 && m_frames > 0) {
        char s[220];
        snprintf(s, sizeof(s), "perfwatch: %d frames, avg %.1f ms, max %.1f ms, %d over %.0f ms; mod tick avg %.2f ms, max %.2f ms%s",
                 m_frames, m_sumDt / m_frames, m_maxDt, m_slowFrames, kSlowFrameMs, m_sumTick / m_frames, m_maxTick,
                 SquadManager::Get().IsPossessing() ? " (possessing)" : "");
        Log(s);
        m_frames = m_slowFrames = 0;
        m_sumDt = m_maxDt = m_sumTick = m_maxTick = 0;
        m_perfWindowStart = now;
    }
    if (now >= m_perfUntilMs) { m_perfUntilMs = 0; Log("perfwatch: done"); }
}

} // namespace ME3Coop
