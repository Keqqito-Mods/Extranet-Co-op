#pragma once
// v0.19.156 (ME2; the user's decisions 11 Nov ~18:45: a landing or a mission start from a client's own galaxy map asks the host).
// While this client holds the galaxy map's helm (PortHelm), its native landing is stopped and sent to the host:
//   * every BioPlanet.MapName here is emptied (only its count; the engine's buffer stays), so a Land loads nothing (QA 001187);
//   * every BioSeqEvt_GalaxyMap "PlanetLanding" event's output links are off, so the Normandy's landing Kismet (Handle_Crit_Mission_
//     Launch, a plot transition among it) doesn't run here (QA 001187/001190); its trigger count still moves, which is how a landing
//     is seen (BioD_Nor_103CIC GalaxyMap.BioSeqEvt_GalaxyMap_5; its EventParameter is None, so the planet is the one we orbited);
//   * the landing goes to the host as GalaxyAction Land (path = the planet's shown name, c = its DisplayName string ref).
// Host: a Land from the player holding the helm is asked of the host player (PortKismet::AskHostPlayer: the accept/decline keys or
// pad, 30 s); the answer goes back as GalaxyActionResult. On accept the host flies there and lands itself (its own map, once the
// client has closed its own), and everyone follows as today. Released helm / session end: the names and links go back.
// Game thread only (PortGameLE2's ProbeTick).

#include <cstdint>

namespace ME3Coop {
namespace GalaxyLE2 {
void Tick();
void OnInput(uint8_t nEvent);   // v0.19.157: the galaxy map's input while we are a client pilot (PortHooks)
}
}
