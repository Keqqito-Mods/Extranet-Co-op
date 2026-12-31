#pragma once
// ClientCamera: the client's camera while it controls a squadmate (v0.7.0, roadmap stage 2 item 17).
//
// The third-person camera follows BioPawn.CameraHookOffset/Scale and CameraArmOffset/Scale (read by the
// native SFXCameraMode.GetCameraHook). SFXPawn_Player.LoadCharacterClassData copies Shepard's values from
// the character class; henchmen never run that and keep the BioPawn defaults, which is the likely reason
// the camera sits close on Garrus. While possessing, this copies our own Shepard's four values onto the
// squadmate (setting matchShepardCamera) and puts the squadmate's back when control ends.
//
// Diagnostics for "the look feels notchy": caminfo (camera mode, hook/arm values, camera distance),
// camtrace (per-frame dt and controller/pawn/camera yaw for a few seconds) and perfwatch (frame time and
// the mod's own tick cost, once a second). Game thread only.

#include <string>

#include "EngineBridge.hpp"

namespace ME3Coop {

void PuppetFacingTick();   // v0.21.271 (EngineBridgeGame.cpp): lets go of the facing of our own pawn when the host stops placing it

class ClientCamera {
public:
    static ClientCamera& Get();
    void Tick();                                   // game thread, every frame
    void NoteTickCost(double ms);                  // EngineBridge: time spent in our game-thread tick
    void OnSessionEnded();

    // Probes (BodyProbe commands).
    void ProbeInfo();                              // caminfo
    void ProbeSet(const std::string& args);        // camset <hookScale> <armScale> [hx hy hz [ax ay az]] | copy | restore
    void ProbeTrace(const std::string& args);      // camtrace [seconds]
    void ProbePerf(const std::string& args);       // perfwatch [seconds] (0 = off)

private:
    ClientCamera() = default;
    struct CamValues { FVector hookOffset, armOffset; float hookScale = 1.0f, armScale = 1.0f; };
    static bool Read(const APawn* pawn, CamValues& out);
    static void Write(APawn* pawn, const CamValues& v);
    static std::string Describe(const CamValues& v);
    APawn* ViewPawn() const;                       // possessed squadmate, else our pawn
    void ApplyTick();
    void YawTick();                                // v0.8.1: possessed squadmate faces the controller's yaw
    APawn* m_yawSnapPawn = nullptr;
    double m_coverSkipSinceMs = 0;                 // v0.10.1: when the snap started skipping for cover
    bool m_coverSkipLogged = false;
    int m_coverSkipLogs = 0;
    void TraceTick(double now);
    void PerfTick(double now);

    // Applied copy of Shepard's values (restored on release).
    APawn* m_appliedPawn = nullptr;
    CamValues m_saved;
    FRotator m_savedRotationRate;                  // v0.7.1: the squadmate's own turn rate
    int m_appliedPct = 0;

    // camtrace
    double m_traceUntilMs = 0;
    double m_lastTraceMs = 0;
    double m_traceStartMs = 0;
    std::string m_traceBuf;
    int m_traceLines = 0;

    // perfwatch
    double m_perfUntilMs = 0;
    double m_perfWindowStart = 0;
    double m_lastFrameMs = 0;
    int m_frames = 0, m_slowFrames = 0;
    double m_sumDt = 0, m_maxDt = 0, m_sumTick = 0, m_maxTick = 0;
};

} // namespace ME3Coop
