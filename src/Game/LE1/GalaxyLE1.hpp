#pragma once
// v0.20.115 (the user's request 11 Nov ~16:25): where the host is on ME1's galaxy map, for the other players' line
// ("Orbiting <planet>", "Scanning <planet>", "Flying through <system/cluster>"). ME1's galaxy map is game mode 9 (Galaxy)
// with SFXGameModeGalaxy.GalaxyCam, a BioCameraBehaviorGalaxy that holds the selection (m_nCurrentState, m_pSelected*,
// m_nActiveWorld) and the Bio2DA tables the names come from. Game thread only.

#include <atomic>
#include <cstdint>
#include <string>

namespace ME3Coop {
namespace GalaxyLE1 {

struct Where {
    bool open = false;      // game mode 9 and a live galaxy camera
    int state = -1;         // m_nCurrentState (raw)
    bool planetPanel = false;   // BioSFHandler_GalaxyMap.m_bInPlanetPanel (the planet's panel is up)
    std::string cluster, system, planet;   // display names ("" when unknown)
};

// v0.20.120 (galaxy-map control R5; ME1 QA's 001143: the Flash UI's Yes reaches ProcessEvent as
// BioSFHandler_GalaxyMap.TravelConfirm(bAPressed, nContext)): the detour calls this before it (game thread); false would stop it.
// Logs the call with the camera's state and the ship's plot ints.
extern std::atomic<uint32_t> g_travelConfirmName;
bool OnTravelConfirm(void* handler, const void* parms);
// v0.20.123: game thread, every tick (PortGame::ProbeTick): the probe's stick/cursor nudge.
void Tick();
// v0.20.125 (galaxy-map control, the user's decisions 11 Nov ~18:45/~20:05): a client pilot's travel and surveys go to the host
// (GalaxyAction, PacketDefs; the helm itself is PortHelm). The detour asks before a galaxy-map Kismet op's Activated (game thread):
// false = skip it here. g_evtClass / g_pmClass: BioSeqEvt_GalaxyMap and BioSeqAct_PMExecuteTransition (resolved by Tick).
extern std::atomic<void*> g_evtClass, g_pmClass, g_areaClass;   // + BioSeqAct_AreaTransition
extern std::atomic<void*> g_msgClass;   // v0.21.143 (H3): BioSeqAct_ShowMessage (a planet event's message: sent to every client)
bool OnActivated(void* op, void* cls);
// v0.20.126 (ME1 QA's 001175: a client's Land press landed it alone: the landing is native, behind the panel's A, not a Kismet op):
// BioSFHandler_GalaxyMap.HandleInputEvent(BioGuiEvents) before it runs; false = swallowed (a client's A on a landable planet's panel).
extern std::atomic<uint32_t> g_handleInputName;
extern std::atomic<void*> g_handlerClass;
bool OnHandleInput(void* handler, const void* parms);
// v0.21.236 (H1 keyboard/pad Zoom Out, diagnostic): every HandleEvent command the galaxy map's panel sends, logged
void NoteHandleEvent(void* handler, const void* parms);
// Reads the host's galaxy map now (no engine call while closed).
Where Read();
// Probe `galaxy [info|tables]`: the camera's raw fields, the selected actors and the 2DA name lookups.
void Probe(const std::string& arg);

} // namespace GalaxyLE1
} // namespace ME3Coop
