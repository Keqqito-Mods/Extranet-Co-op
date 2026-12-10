#pragma once
// v0.16.0 (ME1/ME2 port, step 2): what the shared code (DllMain, NetManager, Hooks, EngineBridge, GameState)
// asks of the game layer. Each game implements these in src/Game/<game>/GameLayer.cpp; ME3's versions call the
// same modules, in the same order, that the shared code called directly before v0.16.0.
//
// The other half of the game layer is the game-specific part of EngineBridge (health, AI, saves, the
// ProcessEvent detour...): declared in EngineBridge.hpp, defined in src/Game/<game>/EngineBridgeGame.cpp.

#include <cstdint>
#include <string>

namespace ME3Coop {

struct HandshakeResponsePacket;
struct GameSnapshot;

namespace GameLayer {

// Init thread, before any network activity: each module registers its packet handlers.
void Initialize();

// Game thread, every PlayerTick, before the network dispatch: refresh what packet handlers look up (ME3: the
// pawn cache).
void PreTick();
// Game thread, every PlayerTick, after the network dispatch and the queued tasks: every module's Tick.
void Tick();
// Game thread: how long the whole game-thread tick took (ME3: ClientCamera's perf probe).
void NoteTickCost(double ms);

// Game thread. A session (real or simulated) began / ended. OnSessionEnded runs the cleanup of every module;
// the client's return to the main menu is NetManager's.
void OnSessionStarted();
void OnSessionEnded();

// Game thread, host: a client finished the handshake (realJoin) or a simulated one appeared (not real: no save
// is requested for it). / A client's slot closed.
void OnPlayerJoined(uint8_t slot, bool realJoin);
void OnPlayerLeft(uint8_t slot);

// Game thread, host: the game's part of an accepted handshake (current mission map, the host's save).
void FillHandshakeResponse(HandshakeResponsePacket& resp);
// Game thread, client: the host accepted us. Advertised runs before the "Connected" status, Joined after it.
void OnHostSaveAdvertised(const HandshakeResponsePacket& resp);
void OnJoinedHost(const HandshakeResponsePacket& resp);

// Game thread (queued by the window thread): Alt+1..4.
void RequestPower(int index);
// Game thread (queued by the overlay): send a chat line (ME3: CoopHud).
void SendChat(const std::string& text);

// Game thread: fill the game's part of the snapshot the overlay reads (GameState::PublishFromGameThread).
void FillSnapshot(GameSnapshot& s);

// Game thread: one line of the automation command file (ProbeConsole; ME3: BodyProbe's commands).
void RunProbeCommand(const std::string& line);

} // namespace GameLayer
} // namespace ME3Coop
