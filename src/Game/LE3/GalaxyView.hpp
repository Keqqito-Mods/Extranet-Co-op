#pragma once
// GalaxyView: clients see where the host is on the galaxy map (v0.8.0, roadmap stage 3 item 29).
//
// The galaxy map only exists in the host's game (the client's world doesn't load it), so mirroring the
// camera would show nothing. The simple overlay option instead: while the host is in GameMode_Galaxy
// (11), its UBioCameraBehaviorGalaxy holds m_pCurrentCluster / m_pCurrentSystem / m_pCurrentPlanet
// (SFXGalaxyMapObjects with a TLK DisplayName). The host sends those names once a second; clients show
// "Host on the galaxy map: cluster > system > planet" at the top of the screen. Game thread only.

#include <string>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class GalaxyView {
public:
    static GalaxyView& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded() { m_clientLine.clear(); m_title.clear(); m_hostActive = false; }
    std::string ClientLine() const { return m_clientLine; }   // "" when the host isn't on the galaxy map
    std::string Title() const { return m_title; }   // v0.18.126: "PLAYER N ON THE GALAXY MAP" while a client flies, "" = the host
    void ProbeWatch(const std::string& args);    // v0.18.118: "galaxywatch [seconds]" (the scan-finds probe)
    void ProbeCommand(const std::string& args);  // v0.18.118: "galaxy features|scan|probe|probefeature <n>|list|goto <name>|select|scanplanet <name|all>" (v0.18.119/122)

    UObject* Camera() { return FindGalaxyCamera(); }   // v0.18.127: the live galaxy camera (GameModes[11].GalaxyCam) or null
    std::string ObjName(UObject* o) { return NameOf(o); }   // v0.18.127: a map object's display name
private:
    GalaxyView() = default;
    UObject* FindGalaxyCamera();
    std::string NameOf(UObject* mapObject);
    static std::string LineFor(const GalaxyStatePacket& p);   // v0.18.115: the client's line

    bool m_hostActive = false;
    double m_nextSendMs = 0;
    void WatchTick(double now);
    std::string WatchLine(UObject* cam, std::string* features);
    std::string PlanetInfo(UObject* planet);   // v0.18.122: scan state + Children/Features/AutoGrantedFeatures
    double m_watchUntilMs = 0, m_watchNextMs = 0;
    float m_watchFuel = -1000.0f;
    std::string m_watchLast, m_watchFeatures;
    double m_lastGalaxyMs = 0;               // v0.18.117: the last tick in a galaxy game mode (11-13)
    double m_systemScanUntilMs = 0;          // v0.18.115: a system scan pulse was seen; "Scanning" until then
    std::string m_clientLine;
    std::string m_title;                     // v0.18.126
    std::string m_lastSent;
};

} // namespace ME3Coop
