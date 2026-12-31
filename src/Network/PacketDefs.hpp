#pragma once
// ME3LECoop wire protocol, v0.7.0 (protocol 418; 401 added HostSaveChanged; 402 raised the
// sub-level list from 96 to 255 entries: BioP_Nor alone has 127 streaming levels; 403 added
// KismetEventFired and CompanionWeapon; 404 added DialogueChoice; 405: DialogueChoice kind 2, reply node; 406: unclaimed squadmates in enemy snapshots; 407 added KismetUseRequest; 408 added ReviveRequest; 409: ReviveRequest.method, medi-gel revive; 410: SquadRosterResponse.hostDifficulty; 411: installed DLC in the handshake, HandshakeResponse.warning; 412: PlayerVitals hostMedigel + bleedOutTenths; 413: SquadRosterResponse.playerNames; 414 added ChatMessage and PingMarker; 415 added ConnectionStats; 416 added LogRequest/LogResponse; 417 added ShotFired; 418: MovementFlags::Reloading).
//
// Authority model (host-authoritative):
//   * The host's simulation is the only source of truth for enemies, damage, deaths,
//     doors, streaming, map transitions and conversations.
//   * Clients send INPUT-LIKE data only: their own companion's transform, damage they
//     observed their weapons dealing (DamageReport), and power requests. The host
//     validates and applies these, then broadcasts the resulting state.
//   * Direction and size rules for every packet live in PacketRules.hpp and are enforced
//     by NetTransport before anything reaches game code.
//
// All structs are #pragma pack(1); every multi-byte field is little-endian (x64 only).

#include <cstdint>
#include "Core/GameInfo.hpp"

#pragma pack(push, 1)

namespace ME3Coop {

// The shared version line (13 Nov 2026, DECISIONS a1b70116; docs/LE3/PROPOSAL_extranet_rename_and_versions_2026-11-13.md):
// each game's version is "<ME_COOP_VERSION_LINE>.<bugfix>". major.minor moves for all three games at a combined package,
// the bugfix per game with its builds. Each game's block static_asserts it once that game is on the line (a game still
// on its old line has no assert and builds as before). Joining still compares the exact string and the protocol.
#define ME_COOP_VERSION_LINE "0.21"
// true when version is "<line>.<digits>", e.g. "0.21.4" on line "0.21"
constexpr bool CoopVersionOnLine(const char* version, const char* line) {
    while (*line) { if (*version++ != *line++) return false; }
    if (*version++ != '.' || *version < '0' || *version > '9') return false;
    while (*version >= '0' && *version <= '9') ++version;
    return *version == '\0';
}

#if ME_GAME == 3
#define ME3LE_COOP_VERSION_STRING "0.21.283"
#define ME3LE_COOP_PROTOCOL_VERSION 471   // v0.21.275 to v0.21.283: unchanged. v0.21.274: EnemyFlags::Hostile. 470: v0.21.273 to .235: unchanged. v0.21.234: an attached event copy names its enemy, KismetOpKind::EnemyLoop. 469: v0.21.233: ShotFiredPacket names its target (C2). 468: v0.21.232, v0.21.231, v0.21.230, v0.21.229: unchanged. v0.21.228: KismetOpKind::SceneAge (ME3 only). 467: v0.21.227, v0.21.226: unchanged. v0.21.225: KismetOpStartPacket.reserved is a late cutscene start's position in half seconds (ME3 only). 466: v0.21.224, v0.21.223, v0.21.222, v0.21.221, v0.21.220, v0.21.219, v0.21.218, v0.21.217, v0.21.216, v0.21.215, v0.21.214: unchanged (the cover action may be 11 too). v0.21.213: unchanged (the cover action may be 11 too). v0.21.212: EnemySnapshotEntry.flags bit 6 = crouched. (465:) v0.21.210: movementFlags bits 10-13 = the cover action (as ME1, ME2), bit 14 = the own scene (13 before). (464:) v0.21.209: movementFlags bit 13 = the sender's own scene moves its squadmate. (463:) v0.21.208: unchanged. v0.21.207: unchanged (a lent squadmate takes no damage). v0.21.206: unchanged (Crouched without InCover: crouches outside cover). v0.21.205: unchanged (logs the order of world messages). v0.21.204: unchanged (plot checks up to 6 ops after an event). v0.21.203: IntroReady progress 4 (in the mission). 462: v0.21.202: unchanged. v0.21.201: unchanged. v0.21.200: unchanged. v0.21.199: unchanged. v0.21.198: unchanged. v0.21.197: unchanged. v0.21.196: unchanged. v0.21.195: unchanged. v0.21.194: unchanged. v0.21.193: unchanged. v0.21.192: unchanged. v0.21.191: unchanged (Q4245-1). v0.21.190: unchanged (C189-1, E4242-1). v0.21.189: unchanged (cheaper searches). v0.21.188: unchanged (saves written before a load are not sent as the mission's). v0.21.187: unchanged (the time each module takes, logged once a minute). v0.21.186: unchanged (faster object scans). v0.21.185: unchanged (a lend waits 1 s after a talk before it ends). v0.21.184: unchanged (a lend ends when its squadmate has left the world; events are no story use). v0.21.183: unchanged (London's AA gun, a line for a lost arena match, the full hang dump behind an ini setting). v0.21.182: unchanged (an enemy left at about 1 health takes a co-op player's hits, E4194-1). v0.21.181: unchanged (the regen delay is put back only on the squadmate's own module, the host's E4117-4 crash). v0.21.180: unchanged (our squadmate is handed back before its level unloads, E4117-4). v0.21.179: unchanged (test tools only: full crash dumps, E4117-4). v0.21.178: unchanged (the arena on a client, second part). v0.21.177: unchanged (the arena on a client, E4099-1). v0.21.176: unchanged (bodies in the Citadel DLC's hub). v0.21.175: unchanged (a teleport of the host's Shepard is not blended, E4059-1). v0.21.174: unchanged (a co-op hit restarts the shield refill delay). v0.21.173: unchanged (a scene keeps its levels on a client, E4059-1). v0.21.172: unchanged (hits on an enemy with two shields, E4009-1; a late scene, E3984-1). v0.21.171: unchanged (no fall death of a client's Shepard body, E3981-1). v0.21.170: unchanged (a scene ahead of the host's keeps its own bodies, E3978-1). v0.21.169: unchanged (a client ahead in a scene keeps its own camera, E3969-1). v0.21.168: unchanged (a scene this client ran before its level reloaded isn't started again, E3969-1). v0.21.167: unchanged (the Tech Armor shell we draw is off in scenes and talks, as the game's, E3964-1). v0.21.166: unchanged (a host still loading sends no streaming states; a client ahead in the opening scene keeps its own, E3956-1). v0.21.165: unchanged (a downed client neither fires nor casts, E3955-1). v0.21.164: unchanged (probe unstream works on a client in a session). v0.21.163: unchanged (the same repair when the level is put back, E3934-1). v0.21.162: unchanged (a cutscene cut short by its level's unload: cinematic mode off and the squad active again, E3934-1). v0.21.161: unchanged (a level stays until our copy of its cutscene ended; leftover cinematic mode ended, E3934-1). v0.21.160: unchanged (a client's late copy of a host cutscene plays with its own camera, E3932-1). v0.21.159: unchanged (a scene's Shepard variable gets the host's Shepard on a client, E3910-2). v0.21.158: CutsceneStateSync kCinematicHostNoSceneCam (E3910-1). v0.21.157: unchanged (a skipped SetMultipleStreamingStates lets its chain go on, E3910). v0.21.156: unchanged (a finished "Hold on" box no longer comes up late, E3904-1). v0.21.155: unchanged (op classes that just streamed in are recognised, E3886-1). v0.21.154: unchanged (a scene copies the host's Shepard's head, not our squadmate's, E3886-1). v0.21.153: unchanged (the gate wait covers plot checks too, E3855-1). v0.21.152: unchanged (log only: hidden host enemies, 003815). v0.21.151: unchanged (probe gatehold; the shared changes of 22 Dec). v0.21.150: unchanged (a host bool waits for our own run-once gate, 003805). v0.21.149: unchanged (Leviathan dive: our Atlas can spawn, the claim stays, 003804). v0.21.148: unchanged (a pick of reply node 0 is sent, 003791). v0.21.147: unchanged (claim-first wording, forcesave probe). v0.21.146: unchanged (the wait box stays at the main menu, 003775). v0.21.145: unchanged (a downed Shepard waits for a player still loading in, 003770). v0.21.144: unchanged (a player's squadmate in our way lets us pass, 003764). v0.21.143: unchanged (enemies pair by position only with the same class, 003746). v0.21.142: unchanged (a parked squadmate is taken only beside Shepard, 003735). v0.21.141: unchanged (BioP_SPNov is a combat map, 003693). v0.21.140: unchanged (the host's streaming state names retouch our stream triggers, as ME2 v0.21.193). v0.21.139: unchanged (the snapshot's EnemyFlags::Hidden bit is now set; a host-shown enemy hidden here is shown, 003650). v0.21.138: unchanged (probe setting takes the extra-enemy settings). v0.21.137: unchanged (an own pet's removal names the right reason, 003585). v0.21.136: unchanged (a client's copy of the host's pet is not its own cast's, 003577). v0.21.135: unchanged (the detonating client gets its combo too, 003574). v0.21.134: unchanged (probe testgod keeps Shepard from a co-op down, 003559). v0.21.133: unchanged (Shepard's melee is no climb on the client, 003550). v0.21.132: unchanged (a launch rank goes into the current save's record too, 003539). v0.21.131: unchanged (talent points at the launch through the squadmate's save record, 003537). v0.21.130: unchanged (probes: menuprobe picks/equip/modreq/rank; tpnear's camera trace, 003528/003531). v0.21.129: unchanged (Shepard's min-1 health set again if cleared; no friend as the hit direction, 003524). v0.21.128: unchanged (client's down message when Shepard is down too, 003484). v0.21.127: unchanged (probes: shoot/goto clear; tpnear nearest prefers a spot in clear sight, 003514). v0.21.126: unchanged (probe: shoot aims from the camera and logs its view ray, 003507). v0.21.125: unchanged (probe: shoot aims at the first of middle, chest, head in sight, 003503). v0.21.124: unchanged (probes: shoot logs its line of sight; tpnear takes a spot with a floor, 003501/003502). v0.21.123: unchanged (probe: shoot logs the target's damage gate and whether a round hit it, 003496; the client's purchase line names the item, 003497). v0.21.122: unchanged (probes: shoot taps fire every 0.35 s; tpnear nearest on a client takes host enemies, 003490). v0.21.121: unchanged (an enemy reaction is sent as the playing action's slot, 003477). v0.21.120: unchanged (a purchase adds a player variable the save lacks; no trailing space in item names, 003462). v0.21.119: unchanged (a store item's name matches without its <token>; the unlocked tier first, 003454). v0.21.118: unchanged (the host's purchase pop-up names the item, 003448). v0.21.117: unchanged (the host skips a store op's empty stock, 003443). v0.21.116: unchanged (probe storebuy). v0.21.115: unchanged (a claim of the squadmate we already play says so, 003348). v0.21.114: unchanged (a bleed-out kill opens the damage gate and calls BioPawn.Died, 003337). v0.21.113: unchanged (the own-line skip margin is 0.5 s, 003336). v0.21.112: unchanged (an entry's own line the host ended sooner is skipped here, timed from the subtitle, 003331). v0.21.111: unchanged (per-line conversation timing lines; the line-lag skip passes a wheel that isn't open, 003324). v0.21.110: unchanged (the host's time on a conversation line ends when it leaves the entry, 003320). v0.21.109: unchanged (no movie-mode fix while a matinee plays; a conversation line the host skipped is skipped here, 003316). v0.21.108: unchanged (the host's co-op down ends when the mission-failed screen comes up, 003302). v0.21.107: unchanged (no host-down banner over the mission-failed screen, 003298). v0.21.106: unchanged (a plot check a few ops after a mirrored event takes the host's outputs too, 003296). v0.21.105: unchanged (a host's conversation line waits for our own running conversation's node, 003285). v0.21.104: unchanged (a plot check a mirrored event fires directly takes the host's outputs through KismetOpResult, 003278). v0.21.103: unchanged (our own ambient-conversation interrupt is skipped when its chain starts a conversation the host's start already began here, 003258/003263). v0.21.102: unchanged (a blocked player-only touch's check waits 400 ms; it starts nothing when the host's start of an op its chain leads to ran here, 003244/003245). v0.21.101: unchanged (the remote-event hold-back also covers events whose host fire came as already fired here, 003239). v0.21.100: unchanged (a client op run that is the host's own run reaching it is not put back, 003237). v0.21.99: unchanged (a remote event our own chain fires again after the host's run of it was applied here is held back, 003229). v0.21.98: unchanged (a host op start waits while a matinee playing here leads to it, 003207). v0.21.97: unchanged (a host event fired here whose next ops did not run in 1.5 s has them started directly, 003205). v0.21.96: unchanged (a host event run here counts as a start here for the chain wait, 003200). v0.21.95: unchanged (a host op start waits for a host event still waiting to run here whose chain leads to it, 003191). v0.21.94: unchanged (a refused copy move retries with actor collision off too, 003185). v0.21.93: unchanged (the chain wait follows a sub-sequence's FinishSequence into the parent, 003180). v0.21.92: unchanged (a copy refused its player's position for 1 s is moved with world collision off, 003178). v0.21.91: unchanged (a client put-back runs its op with the output links off, 003173). v0.21.90: unchanged (a host op start that a chain we just started leads to waits for that chain, 003167). v0.21.89: unchanged (vitals and the down check use the gun's Driver while the host mans a mounted gun, 003134). v0.21.88: unchanged (a downed client body reads as down in the screen compare, 003087). v0.21.87: unchanged (probe downcopy holds the copy down). v0.21.86: unchanged (probe downcopy <player>). v0.21.85: unchanged (StuckWatch and StateReport fixes from 003070). v0.21.84: unchanged (probe gamemode on/off <n>). v0.21.83: unchanged (15 Dec people session: a client left in movie mode with no movie gets out; a flavour interaction point lends no squadmate; the copy shape log). v0.21.82: HostMissionFailed (0x6D, ME2 519) from the ME3 host too (a scripted EndGame: me3-qa 003009). (460 = v0.21.81: unchanged (teamselect confirm picks through ExSelectParty). v0.21.80: unchanged (probe teamselect confirm). v0.21.79: unchanged (probes intro status, intro startwithout). v0.21.78: unchanged (an ambient line with Shepard only as its default listener is no host hub scene). v0.21.77: unchanged (a host door or use event in an airlock arms the far-player pull). v0.21.76: unchanged (probes testgod, hostiles, savegate for Citadel II tests). v0.21.75: unchanged (the 13 Dec package: v0.21.74 code). v0.21.74: unchanged (probe gravity0). v0.21.73: unchanged (the heavy weapon's anim set check looks again while it is held). v0.21.72: unchanged (the squadmate we play gets its gravity back after SFXAI_Henchman.ResetToIdle). v0.21.71: unchanged (a squadmate holding a heavy weapon with no draw animation gets rifle anim sets). v0.21.70: unchanged (a client keeps levels its own game loaded while far from the host's Shepard; the heavy-weapon draw's anim set report). v0.21.69: unchanged (the user's two-PC Grunt intro: a host conversation ends a leftover one of the client's; a squadmate's stuck weapon draw is ended; probe slowload, physwatch). v0.21.68: unchanged (the 12 Dec package: v0.21.67's code). v0.21.67: unchanged (V2165-1: a web or egg destroyed on another player's word is dropped as this player's target, so its bar goes). v0.21.66: unchanged (V2165-1: a web or egg destroyed on another player's word is dropped as this player's target, so its bar goes). v0.21.66: unchanged (R2524-1: the mod's name tags, health rows and pings are not drawn over a black screen or a full camera fade). v0.21.65: unchanged (R2518-1: a placeable destroyed on another player's word gets health 0 first, so no target bar stays; a talk the mod ends in a hub leaves no cinematic mode behind). v0.21.64: unchanged (R2452-1: the walk bodies of the last world are forgotten before anything in a new one can ask for them; probe manualsave). v0.21.63: unchanged (R2431-1: after a resume the clients get the save the host's game resumed, not the newest on disk). v0.21.62: unchanged (R2412-1: the failure screen's Resume is a new world for the mod, so the clients follow the host). v0.21.61: unchanged (002401: a client tells a dead host Shepard, 0 health, from a downed one; the squad medi-gel count survives his death). v0.21.60: unchanged (002393: the downed host Shepard stays a ragdoll until revived; StateNet compares the host vitals a client shows). v0.21.59: unchanged (the 10 Dec package: built from one commit with ME1/ME2, so it carries the shared StateNet anim-field log change be72db16). v0.21.58: unchanged (002221: after an accepted story find with its map closed, the host closes the gates the find galaxy-map Kismet opened and lifts its black screen). v0.21.57: unchanged (a client logs a reply wheel it leaves shown; COOP_EXPECT E.1 if the host then names that conversation). v0.21.56: unchanged (002183: the host vote list keeps checking the wheel slots after its 1 s fallback; V2119-2 fails only if they never match). v0.21.55: unchanged (002164: a watching client turns the hub talk speaker to face the host Shepard copy). v0.21.54: unchanged (probe mesh logs the actor place, yaw and base). v0.21.53: unchanged (DECISIONS 088492eb: the Investigate sub-menu Return is a vote line). v0.21.52: unchanged (002150: a client watching the host hub talk shows the host Shepard copy and hides its own body). v0.21.51: unchanged (probe vote <n>: the client casts the vote of Ctrl+n). v0.21.50: unchanged (002136: a client watching the host hub scene mirrors the host mode in StuckWatch). v0.21.49: unchanged (002130: the host vote list waits up to 1 s for the wheel slots of the entry; the client box line waits for the scene decision). v0.21.48: unchanged (002082: no deck hide while a body plays the scene of its player; own body hides 150 ms into a scene; local hub use not stuck; watch body<n> follows). v0.21.47: unchanged (StateNet: our own Present that just went stale is leaving, not missing). v0.21.46: unchanged (COOP_EXPECT checks for the fixes since 25 Nov; probe watch hidden, mesh, helmetpref; HUD change log). v0.21.45: unchanged (the host own landings start the mission-start window too). v0.21.44: unchanged (scenes right after a host landing pull every player in, X1). v0.21.43: unchanged (a host landing runs the galaxy map war-room preload first). v0.21.42: unchanged (galaxy aim wraps the reticle yaw into its clamp; StateNet cover compares lean/pop-up only). v0.21.41: unchanged (probe galaxy aim turns the reticle, galaxy click). v0.21.40: unchanged (probe cover nearest skips a slot another pawn stands at). v0.21.39: unchanged (probe cover nearest says why it found no slot). v0.21.38: unchanged (probe cover here|nearest|exit). v0.21.37: unchanged (probe camstate black/fade hold). v0.21.36: unchanged (StuckWatch: a black screen or camera fade left on). v0.21.35: unchanged (state net: a client's body during a lend is its lent squadmate). v0.21.34: unchanged (a lent copy: a scene's move left alone, a stale base cleared). v0.21.33: unchanged (the lend's refused spot says what holds the copy). v0.21.32: unchanged (a lent host Shepard copy shows again when our own scene starts). v0.21.31: unchanged (our game's own armour shell off another player's hidden body). v0.21.30: unchanged (goto crosses into loaded, not yet visible levels). v0.21.29: unchanged (state net: locations compared only while a pawn is still). v0.21.28: unchanged (goto follows its own route through the path network). v0.21.27: unchanged (the client's mission intro mirrors the host's mode for StuckWatch). v0.21.26: unchanged (network conditioning and the fake third client: test tools). v0.21.25: unchanged (probe wheel and statenet fake; StuckWatch wired in ME3). v0.21.24: unchanged (probe recipe steps waitstate/goto/shoot/expect). v0.21.23: StateDigest (0x6C, automation item 1: the cross-screen state diff; diagnostic). v0.21.22: unchanged (no weapon bench note during any part of the client's mission intro). v0.21.21: unchanged (no weapon bench note under the mission intro's cover). v0.21.20: unchanged (ME3 demo 30 Nov: the intro's cover from the host's squad screen on, the loadout waits for the host's mission; no save-wait line when everyone launched through the intro; armour shells hide with their pawn; pickups named by the game; the host's refused powers logged). v0.21.19: CutsceneStateSync's kCinematicHostHideHelmet (the host's 'hide helmet in cinematics' option); Investigate votes (no wire change). v0.21.18: unchanged (probe gcnow calls WorldInfo.ForceGarbageCollection). v0.21.17: unchanged (probe gcnow; the host's landing pop-up ends when the landing is under way). v0.21.16: unchanged (26 Nov crashes: a body never swaps an anim set out for a scene, freed sets leave its sets; a galaxy map pilot takes no host hub scene or airlock pull). v0.21.15: unchanged (the landing pilot's map closes by ExitGalaxyMap; squad selection counts as landed; a host scene only mirrored here hides our HUD and Shepard). v0.21.14: unchanged (G1: the host lands by itself on its yes; the Land request's path carries the map and planet names, a/b the site's transition). v0.21.13: unchanged (our Shepard hidden again after a hub scene showed it; a game over only when its screen is open). v0.21.12: unchanged (the host sends a conversation op found by its running conversation; our body between hub scenes; probes teamselect weapons/record). v0.21.11: unchanged (a replayed flamethrower or beam shot ends its flame at the shot hit). v0.21.10: unchanged (the host drink plays on its copies; BodyAnim from slot 0). v0.21.9: unchanged (the glass of a client drink goes in its body hand). v0.21.8: unchanged (copies of other players stop falling while their player stands). v0.21.7: unchanged (the landing notice of a client pilot is held and asks the host). v0.21.6: unchanged (the buyfuel probe sees a hidden depot). v0.21.5: unchanged (the galaxy back probe). v0.21.4: unchanged (a client pilot landing from a planet orbit asks the host; a played squadmate puts a heavy weapon down; its pickup holds its respawn). v0.21.3: unchanged (the host keeps the alerts and scans of a client helm on its own map; the airlock arm waits through scenes). v0.21.2: unchanged (the fix queue: Reaper chase, story finds, airlock pull, S7/S8). v0.21.1: unchanged (the Tier 2 rename: ExtranetCoop_ME3.asi, .ini, .log ...). v0.21.0: unchanged (the shared 0.21 version line, the Extranet Co-op names). v0.18.133: unchanged (the squad menu shows its own pointer). v0.18.132: unchanged (the menu tidy: big Host/Join, sync settings under Diagnostics, extra powers on by default; the Extranet Co-op titles). v0.18.131: unchanged (the pilot map input events logged). v0.18.130: unchanged (probe galaxy aim). v0.18.129: unchanged (galaxy step 5: a pilot landing input stopped and sent as GalaxyAction Land; the ship system ids go with Travel). v0.18.128: unchanged (galaxy step 4: the host fuel to the pilot, the ship place, fuel and credits back as GalaxyAction Travel). v0.18.127: unchanged (galaxy step 3: a pilot finds and scans go to the host as GalaxyAction Survey and Resource). v0.18.126: unchanged (galaxy step 2: the pilot sends its own GalaxyState, the host relays it; probe galaxy land picks the site). v0.18.125: unchanged (the galaxy map helm, step 1: a client flies its own map; probes galaxy alert and land). v0.18.124: unchanged (probe galaxy scanner, war-asset state in the feature lines). v0.18.123: unchanged (probe galaxy goto reaches the system relay). v0.18.122: unchanged (probe galaxy scanplanet, planet scan state and auto-granted features). v0.18.121: the first ME3 release with 458 (me2-code 5576e8c7); probe galaxy goto takes the current level selector. Helm (0x65), GalaxyState from clients, GalaxyAction / GalaxyActionResult (0x66/0x67) (the shared galaxy-map helm, me2-code 11 Nov; the version string moves at ME3's next release). (457 = v0.18.120: unchanged (probe galaxy goto also through the map selectors). v0.18.119: unchanged (probe galaxy list|goto|select: steer the galaxy map by name). v0.18.118: unchanged (probes galaxywatch and galaxy: what a galaxy-map scan writes). v0.18.117: unchanged (the galaxy line follows the orbit and multi-land modes and the live galaxy camera). v0.18.116: unchanged (a released squadmate gives back its heavy weapon on the host too and draws its own weapon again). v0.18.115: GalaxyStatePacket.active kGalaxyFlying/Orbiting/Scanning (the host's galaxy-map line says what it does). (456 = v0.18.114: unchanged (the squadmate's custom actions log where they start and end; falls over 150 units logged). v0.18.113: unchanged (heavy-weapon shots are replayed on copies again, as effects only). v0.18.112: unchanged (a client's cast target and face nearest skip party pawns). v0.18.111: unchanged (the pad's slots only take learned powers; heavy-weapon shots are not replayed on copies; probe face nearest). v0.18.110: unchanged (a client's heavy-weapon pickup goes to its squadmate, user decision D1; a client's targeted power aims at the enemy under its crosshair). v0.18.109: unchanged (the pad's quick powers LB/RB/Y cast the squadmate's powers, user decision D2). v0.18.108: unchanged (a Shepard pawn as the view target is no scene; only our local hub use plays on our body). v0.18.107: unchanged (a client loading into a host conversation started during the host's load gets its op, found by the running conversation). v0.18.106: unchanged (a squadmate stuck falling is set walking; the host's Flux drink is not a hub scene; probe hidelevel). v0.18.105: unchanged (a matinee its Stop input cannot reach is stopped natively before the trip to the main menu). v0.18.104: unchanged (the power-wheel diagnostic also in the command wheel). v0.18.103: unchanged (a diagnostic of the squadmate's powers at each power-wheel press and close). v0.18.102: unchanged (a scene's gesture, e.g. the Flux drink, plays on the squadmate body). v0.18.101: unchanged (a host op start our own Kismet already ran as often isn't run again). v0.18.100: unchanged (op net: ambient sequences count as local; the over-count line waits 3 s). v0.18.99: unchanged (a client logs its mirrored events that run past the host's count). v0.18.98: unchanged (op net: the mod's own re-activations left out; AI/invulnerability policies local). v0.18.97: unchanged (a client never runs a Kismet SaveGame). v0.18.96: unchanged (op-net warm-up, host counts alone, ops only the other screen ran indexed). v0.18.95: unchanged (op-net lines for host-only classes say why). v0.18.94: OpNetDigest (0x63): the op net (census #4; Kismet op run counts compared between screens, diagnostic only); the level data built in (census #3). (455 = v0.18.93: unchanged (a host check result that comes just after our own run of it belongs to that run). v0.18.92: KismetOpResult (0x62): the outputs the host's checks and random picks took; clients follow them in missions; Kismet damage/health ops skipped on clients (census worklist C1/C2). (454 = v0.18.91: unchanged (a "Hold on" pop-up ends when a later Go ahead cancels the next one). v0.18.90: FractureHit.flags kFractureHitPlaceable (webs and rachni eggs destroyed on one screen are destroyed on the others); the story banner hidden while a scene shows. (453 = v0.18.89: unchanged (the decontamination watch starts when the player walks in; the host's Shepard copy takes no local damage). v0.18.88: unchanged (a host cast on a copy in cover plays in cover, the game's lean-out). v0.18.87: unchanged (a copy leaving cover for a host cast stands at once first). v0.18.86: unchanged (a host cast's first 1.5 s on a copy traced; one restart if it ended with nothing released). v0.18.85: unchanged (a host cast on a copy in cover starts once it is out of cover; the host's stream probe checks again). v0.18.84: unchanged (fixes from the 6 Nov session: announced save sent, dropped autosave via a manual slot, squad menu on a held Back, loadout waits for the host, story-removed enemies dead, casts from cover). v0.18.83: unchanged (a single pad binding, ping or use, counts only while Back is up). v0.18.82: unchanged (our copy of the host's hub talk ends when the host's has). v0.18.81: unchanged (a local talk with a host-gated hub character is ended and asked of the host). v0.18.80: unchanged (hub uses stay gated through the host's scene and its mirrored firing). v0.18.79: unchanged (hub uses stay gated after their Kismet re-enables them; the vehicle watch; padpress feeds ImGui). v0.18.78: unchanged (probe padpress). v0.18.77: unchanged (gamepad: Back + buttons for votes, the hub prompt, the squad menu; ImGui pad navigation). v0.18.76: OutfitResult kMenuResultShown (an outfit shown at once on every screen); puppets' DesiredRotation. (452 = v0.18.75: unchanged (probe outfitlive). v0.18.74: KismetUseRequest kUseFlagDamage (a client's own SeqEvent_TakeDamage, Kismet glass). (451 = v0.18.73: FractureHit also client -> host (a client's own shot breaks glass on the host); a client keeps the level it stands in whatever unloads it. (450 = v0.18.72: unchanged (crash files carry the faulting stack). v0.18.71: unchanged (no dump while the game quits; vote text). v0.18.70: DialogueStatePacket holds 16 replies, voteMask 16 bits (shared with ME1/ME2). (449 = v0.18.69: unchanged (probes: `bodies` paths, `body<n>` targets). v0.18.68: BodyAnim (0x61). (448 = v0.18.67: unchanged (meshas mirror finds the sequence's set in our mesh). v0.18.66: unchanged (probe meshas mirror). v0.18.65: unchanged (probe meshas bones|refresh). v0.18.64: unchanged (meshas follow places the body by mesh origins, keeps our Shepard hidden). v0.18.63: unchanged (meshas off via UpdateAppearance; meshas follow). v0.18.62: unchanged (probe meshas). v0.18.61: unchanged (probe seqbools; host log for ambient hub ops). v0.18.60: unchanged (probe opstart). v0.18.59: unchanged (matswap takes our hidden walk body). v0.18.58: unchanged (probe matswap). v0.18.57: unchanged (Normandy briefings watched by every player). v0.18.56: unchanged (the climb kick at 700 ms; the hand finish counts from it). v0.18.55: unchanged (the climb kick for SimpleMoveBase mantles). v0.18.54: unchanged (climb kick logs). v0.18.53: unchanged (fixes from the 3 Nov people session). v0.18.52: unchanged (probe traversal goto <nav point>). v0.18.51: unchanged (a jump down only at its ledge). v0.18.50: unchanged (paths already behind us are left out). v0.18.49: unchanged (a climb takes a path in front of the camera; the PC keeps no stale path). v0.18.48: unchanged (replayed weapons shake no camera here). v0.18.47: unchanged (the host Shepard copy ignores our fire input while we play our squadmate). v0.18.46: unchanged (replayed weapons deals no damage for 1.5 s after it). v0.18.45: unchanged (replayed weapons deals no damage for 1.5 s after it). v0.18.44: unchanged (replayed shots deal no damage here). v0.18.43: unchanged (a host enemy from a spawner that ran here takes our own pawn from it). v0.18.42: unchanged (a refused turret spawn tried again). v0.18.41: unchanged (a client's cast asks for its own aim point). v0.18.40: unchanged (a joiner gets a talk the host started alone). v0.18.39: unchanged (the host's co-op turret spot needs a floor). v0.18.38: unchanged (FindName steps over wide name entries; a joiner gets the running conversation; the host's co-op turret spot). v0.18.37: unchanged (FindName resyncs past breaks in the name pools; L1, L3, no vote box at the main menu). v0.18.36: unchanged (probe namewalk). v0.18.35: unchanged (WorldStreamStates carries only the names that are on). v0.18.34: WorldStreamStates (0x60). (447 = v0.18.33, v0.18.32, v0.18.31, v0.18.30, v0.18.29, v0.18.28: unchanged (no wire change). v0.18.27: EnemyInfoFlags::Pet. (446 = v0.18.26, v0.18.25: unchanged. v0.18.24: MovementFlags::Traversing. (445 = v0.18.23: unchanged. v0.18.22: KismetOpBind.flags kOpBindHostShown. (444 = v0.18.21, v0.18.20, v0.18.19: unchanged (no wire change). v0.18.18: CutsceneStateSync.inCinematic flag kCinematicHostBlackScreen. (443 = v0.18.17: HostMenuState where = CantSaveHere. (442 = v0.18.16: LearnPowerResult action kLearnSyncEnd. (441 = v0.18.15: StoryBorrowTime (0x5B) dropped (the user: no countdown). (440 = v0.18.14: unchanged (no wire change). v0.18.13: LearnPowerResult action kLearnSync. (439 = v0.18.12, v0.18.11: unchanged (no wire change). v0.18.10: HitFlash, LearnPowerRequest/Result, PowerCastFx kCastFxDetonate. v0.18.9: CompanionWeapon also host -> clients. v0.18.8, v0.18.7: unchanged (no wire change). v0.18.6: HostMenuState, EnemyReaction, StoryBorrowTime, SquadRegenRules (436 = v0.18.5: WeaponModRequest/Result, OutfitRequest/Result (435 = v0.18.4: PowerCastFx; PickupStore, PickupKind::Node (434 = the first v0.18.4 build) (433 = v0.18.3: unchanged; v0.18.2: HubUseResult, HubScene, kUseFlagHub, IntroState.appearance (432 = v0.18.1: PickupKind::Armor (431 = v0.18.0: KismetOpStart.inputIndex + kind Op, KismetOpBind (430 = v0.17.x: KismetOpStart, KismetUseRequest.flags))
static_assert(CoopVersionOnLine(ME3LE_COOP_VERSION_STRING, ME_COOP_VERSION_LINE),
              "ME3's version must be on the shared line (ME_COOP_VERSION_LINE.<bugfix>)");
#elif ME_GAME == 1
// v0.20.0 (27 Oct 2026, docs/PARALLEL_SESSIONS.md: one Code session per game): ME1 leaves the ME1/ME2 line below and
// releases 0.20.x on its own. Same wire as ME2 (protocol 501): a wire change in src/Game/Port or a shared packet bumps
// both blocks in the same commit.
#define ME3LE_COOP_VERSION_STRING "0.21.429"
#define ME3LE_COOP_PROTOCOL_VERSION 529   // v0.21.429: unchanged. v0.21.426: unchanged. v0.21.424: unchanged. v0.21.423: unchanged. v0.21.422: unchanged. v0.21.421: unchanged. v0.21.420: unchanged. v0.21.419: PlayerVitalsEntry.downed 2 = down, gets up by itself (PortSelfUp). 528: v0.21.418: unchanged. v0.21.417: unchanged. v0.21.416: unchanged. v0.21.415: unchanged. v0.21.414: unchanged. v0.21.413: unchanged. v0.21.412: unchanged. v0.21.411: unchanged. v0.21.410: unchanged. v0.21.409: unchanged. v0.21.408: unchanged. v0.21.407: unchanged. v0.21.406: unchanged. v0.21.405: unchanged. v0.21.404: unchanged (a probe). v0.21.403: unchanged (a probe). v0.21.402: unchanged (a probe). v0.21.401: unchanged (a talk's leftover mode goes at once on a client). v0.21.400: unchanged (doors on a client; out of the host's Mako before his talk starts). v0.21.399: unchanged (the AI kept for a squadmate must be the same object; a door shut in a lend opens again). v0.21.398: unchanged (a client places a talk's stage before it starts the talk). v0.21.397: unchanged (a door in a lend, the catch-up's tries per line). v0.21.396: unchanged (the Shepard copy keeps the physics we give it). v0.21.395: unchanged (the host's next talk waits for a client's last one). v0.21.394: unchanged (a talk's empty speaker filled in; a shorter black screen after a squad swap). v0.21.393: unchanged (Shepard's copy and the world's bounds; a krogan's invulnerability asked of the game). v0.21.392: unchanged (a dead copy of the host's Shepard is set alive). v0.21.391: unchanged (a refused hit is given back sooner). v0.21.390: unchanged (hits in a death power's 2 s). v0.21.389: unchanged (a krogan's death power). v0.21.388: unchanged (our hit's own health counts for a kill). v0.21.387: unchanged (a misplaced Shepard copy streams nothing in a scene). v0.21.386: unchanged (only the host opens the clinic door). v0.21.385: unchanged (the clinic door waits for the host). v0.21.384: unchanged (the host's vote line; log lines). v0.21.383: unchanged (a client's hits at once; shot sounds). v0.21.382: unchanged (a use in a level the host doesn't show; the vote rule). v0.21.381: unchanged (the client's stuck cases). v0.21.380: unchanged (following a host whom a scene moved). v0.21.379: unchanged (a jump is no speed). v0.21.378: ShotFiredPacket names its target (528). v0.21.377: unchanged (Saren's flyer fight, the shield bar, a lent squadmate that is down). v0.21.376: unchanged (a lent squadmate protected, Virmire's scene change). v0.21.375: unchanged (a client's cutscene through its own camera). v0.21.374: unchanged (container prompt, where shots land, Shepard's direction in a scene). v0.21.373: unchanged (Virmire's Wounded scene). v0.21.372: unchanged (husks on their spikes, containers). v0.21.371: unchanged (containers of unloading rooms). v0.21.370: unchanged (plot values behind their events; C1 steps 2 and 3). v0.21.369: unchanged (the host's touch events run on clients). v0.21.368: unchanged (native hooks placed once; movement and scene positions logged). v0.21.367: unchanged (a replayed event runs only the host's outputs). v0.21.366: unchanged (unchanged object slots skipped; slow ticks name the longest call). v0.21.365: unchanged (more scans once per class; credits reported in scenes). v0.21.364: unchanged (faster object scans). v0.21.363: unchanged (Wounded starts after our own nukeactivation). v0.21.362: unchanged (Ashley's place in Wounded; enemies at 1 to 1.5 health). v0.21.361: unchanged (a client getting out of the Mako alone stands clear of it). v0.21.360: unchanged (Saren's flyer hidden with the host's). v0.21.359: unchanged (the host's plot bools wait for our copy of its talk in a mission too). v0.21.358: unchanged (our Mako copy stays where the host left it). v0.21.357: unchanged (a scene that starts late here catches up at 1.3x). v0.21.356: unchanged (a lend ends for a player on foot; Shepard's place in scenes; more give-back spots). v0.21.355: unchanged (that wait only in our own cutscene mode). v0.21.354: unchanged (our PC takes the Mako only after our own landing scene). v0.21.353: unchanged (a teleport isn't blended; Shepard's place in overlapping scenes). v0.21.352: unchanged (a scene's end event waits for our own scene). v0.21.351: unchanged (a cutscene's parts as the host's). v0.21.350: unchanged (an enemy hidden on the host is hidden on the client). v0.21.349: unchanged (port arms: every squadmate a player controls). v0.21.348: unchanged (a living copy keeps our 1-health floor). v0.21.347: EnemyFlags::Hostile (ME1; protocol 526 -> 527). v0.21.346: unchanged (our own cutscene moves our lent squadmate whatever the game mode). v0.21.345: unchanged (a copy's own AI is switched off again when the game gives it back). v0.21.344: unchanged (kept anim nodes are checked for being the same node). v0.21.343: unchanged (a client's random switch waits for the host's pick). v0.21.342: unchanged (the host's random picks; a pawn kept at 1 health survives a client's lethal hit). v0.21.341: unchanged (a joiner's copies kept still until the mirror runs). v0.21.340: unchanged (log lines only). v0.21.339: unchanged (a copy's mesh left far away by a scene is brought back). v0.21.338: unchanged (probe bones prints the mesh's own transform). v0.21.337: unchanged (probe pawnstate; a host with no streaming state names yet sends no list). v0.21.336: unchanged (probe unity, one log text). v0.21.335: unchanged (a dead or downed squadmate's copy keeps its streaming trigger, so its light, E3919-1). v0.21.334: unchanged (a client's own downed squadmate lies down on its own screen, E3905-1; probe gun). v0.21.333: unchanged (a client's weapon isn't raised for Shepard close in front, 003903). v0.21.332: unchanged (a client's shot blocked for a squadmate isn't reported, E3873-1). v0.21.331: unchanged (a released squadmate's weapon is its own AI's again, E3874-1). v0.21.330: EnemyFlags::Min1Health (E3838-1). v0.21.329: unchanged (KismetOpSeek at 3600 s also names the host's shut gates; hash 0 ends the list, E3854-1). v0.21.328: unchanged (mirrored squadmates keep their streaming triggers, E3836-1; the join wait of ME2 v0.21.208). v0.21.327: unchanged (probe shepcopy stasis, E3836-1). v0.21.326: unchanged (a scene over at the host runs through fast for a late joiner, E3838-1). v0.21.325: unchanged (the throwing arm is on, 003830). v0.21.324: unchanged (the throwing arm is off by default, 003814). v0.21.323: unchanged (the throwing arm holds its node's blend, 003806). v0.21.322: unchanged (the ping key is B in ME1; a saved G changes once). v0.21.321: GrenadeOp::Arm (the throw's arm movement on every screen). v0.21.320: unchanged (a co-op player's grenade key draws the weapon; a grenade lying still; probe grenade arm). v0.21.319: Grenade (0x6F): the host's grenades on every screen, a client's throw (DECISIONS 22 Dec option c). v0.21.318: unchanged (probes: grenade throw/copy/boom, streamstate). v0.21.317: unchanged (no save for a joiner while the mission has failed, 003762). v0.21.316: unchanged (a crash at a talk's end when one of its pawns was destroyed meanwhile). v0.21.315: unchanged (a client walks again in Virmire's camp after the drive; idle hub squadmates aren't lent). v0.21.314: unchanged (an ended early talk: its op finishes, its camera goes at once). v0.21.313: unchanged (cooptest settle and holdlate read their number). v0.21.312: unchanged (probes cooptest settle, holdlate). v0.21.311: unchanged (host body's custom head, a held talk that ran alone is ended, touches as a hub begins are sent). v0.21.310: unchanged (an event output that another chain's op made look fired isn't sent). v0.21.309: unchanged (a client's own Shepard follows the host's crew outfit and steps aside). v0.21.308: unchanged (the hub body takes the equip flags it lacks). v0.21.307: ShepardLook.flags kShepLookCrew. v0.21.306: unchanged (the host bools of a hub talk wait for our copy of it). v0.21.305: unchanged (no save of another career is sent; no double load; step aside after a scene). v0.21.304: unchanged (the plot hold covers the ship during a scene; coopplot host). v0.21.303: unchanged (a client that loads in where the host Shepard stands steps aside). v0.21.302: unchanged (a client runs its own landing chain before the host plot bools that guard it; host events apply without a squad after 5 s). v0.21.301: unchanged (a late talk copy starts at the entry the host is at; a client squad newer than the host roster is kept). v0.21.300: unchanged (a timed bar use is sent once its bar succeeds; the others run its result only). v0.21.299: unchanged (a late talk copy takes the reply toward the host entry by the conversation graph). v0.21.298: unchanged (enemy-fire count lines: a client logs once fire stops, the host names its no-count pawns). v0.21.297: unchanged (no every-call probe watch during the engine save scan). v0.21.296: unchanged (a client keeps the room of the talk of the host it plays shown). v0.21.295: unchanged (a diagnostic line for a client talk that ends at once). v0.21.294: KismetOpBind reserved[0] = the bound actor squadmate id, so a late client binds its own copy (003579). (521 = v0.21.293: unchanged (a client new-world plot ask counts as in the host world for a running talk or cutscene, 003570). v0.21.292: unchanged (a player back in the host talk at a wheel whose vote closed with no result gets the vote opened again, once, 003565). v0.21.291: unchanged (a hub talk running when a player arrives or comes near is sent to it if its rules pick it; a Get host save load during a join wait counts as the fallback, 003561). v0.21.290: 521 (KismetOpSeek 0x6E: a host cutscene playing when a player comes into the host's world is sent with where it is; the late copy plays from there). (520 = v0.21.289: unchanged (a player who comes into the host's world during its talk gets the talk and the picks so far, its copy runs to the host's line; a talk's level is loaded on clients). v0.21.288: unchanged (probe usetarget: our selection target and its in-range list (me1-qa, people session #2)). v0.21.287: unchanged (people session 19 Dec: hub talk lends last the talk, a client wheel we hid is drawn again, client own fires reach the other clients, scripted in-map moves pulled, a claimed squadmate frozen in an unshown level goes beside the host's Shepard, no other-career save on a join). v0.21.286: unchanged (our squad HUD slot keeps our own face while the big arc shows us (me1-qa 003474)). v0.21.285: unchanged (a client's PC takes its Mako copy when the host gets in mid-map (me1-qa 003468)). v0.21.284: unchanged (a client no longer kills a host enemy copy last seen alive when the host's room went out (me1-qa 003425); the Mako seat banner on foot). v0.21.283: unchanged (after the host's Mako only squad copies that rode in it are shown; in a scene a client's hub body sends its own spot (me1-qa 003434)). v0.21.282: 520 (SquadRosterResponse.inMission bit 0x2 = the host's own squad is Shepard alone; a client's squad leftovers go as the host's did (me1-qa 003419/003390, Virmire camp)). v0.21.281: unchanged (a host touch whose Touched and UnTouched feed one op sends only the side that ran (me1-qa 003381)). v0.21.280: unchanged (any play request of ours on a held story talk is taken back, preloaded or not (me1-qa 003378)). v0.21.279: unchanged (a held story talk that was already preloading with our own play request has it taken back (me1-qa 003375)). v0.21.278: unchanged (after the host's Mako a client takes its squadmate 3 s later (me1-qa 003369, 003350: Virmire camp exit crash)). v0.21.277: unchanged (a client's story talks wait for the host's runs while the host is in the Mako (me1-qa 003366)). v0.21.276: unchanged (a client playing its copy of the host's Shepard (no squadmate, the Mako) streams with that copy's trigger touches (me1-qa 003359/003350)). v0.21.275: unchanged (the host's Mako health and shields reach the clients' copies, their Mako HUD (me1-qa 003349)). v0.21.274: unchanged (me2-code's shared 32e5d44f, e95644ae, 7c35a3b9, 1f3b60c0, cf350206 (ME2-only paths) + d52bcb65 (a factory pawn searched from where it was first seen; a missed one still uses its number, both games)). v0.21.273: unchanged (me2-code's shared 498aa380, 65ed24a0, 0451ca55, dc4b72f3 + d37c7171 (a factory rerun's pawns keyed again, guarded; census non-fighters apart)). v0.21.272: unchanged (me2-code's shared 15bf6a0a, ea570673, 97b638f5, 12df7b08 (no squadmate taken on another map than the host's; a refused map-follow save re-sent)). v0.21.271: unchanged (the host's failure screen tells its co-op players in the chat (me1-qa 003283)). v0.21.270: unchanged (probe 'mako destroy' hits again until the Mako's health is gone (the shield took 003280's hit)). v0.21.269: unchanged (a bare probe 'mako kill' is the vehicle kill, also 'mako destroy' (me1-qa 003275)). v0.21.268: unchanged (probes grantxp, gui show|hide|event, mako hp|kill). v0.21.267: unchanged (a squadmate's mesh frozen while its actor moves is updated every tick). v0.21.266: unchanged (the lift check judges 'not drawn' from the pawn's newest mesh render). v0.21.265: unchanged (the lift check covers the hub body PortSquad drives). v0.21.264: unchanged (a possessed squadmate's mesh left behind by a lift ride is updated again). v0.21.263: unchanged (CrashDump: no chaining to an unloaded filter). v0.21.262: unchanged (firing field follows real shots). v0.21.261: unchanged (StateNet firing and mesh fields). v0.21.260: unchanged (a client skips a Kismet EndGame op). v0.21.259: unchanged (a client's EndGame is caught and undone the tick it happens). v0.21.258: unchanged (no enemy power replay at our copy of the host's vehicle). v0.21.257: unchanged (a power impact on our copy of the host's vehicle is skipped on a client). v0.21.256: unchanged (the host's special mode alone decides whether he drives the Mako). v0.21.255: unchanged (the way back puts our Shepard copy inside; no hold before the first Mako state). v0.21.254: unchanged (our Mako copy takes no host Shepard samples once the host is out). v0.21.253: unchanged (our Mako copy is held where the exit left it). v0.21.252: unchanged (the links between our Shepard copy and our Mako copy are cut at the exit). v0.21.251: unchanged (a client's own failure screen is skipped; .250's occupant floor taken out; the game's Mako exit frees our Shepard copy). v0.21.250: unchanged (a client's Mako occupant can't die locally; an orphan Vehicle game mode is ended). v0.21.249: unchanged (a client's copy of the host's Mako takes no damage). v0.21.248: unchanged (probe open <map> gives the test world a new career). v0.21.247: unchanged (the Mako way back waits for a host state newer than the exit). v0.21.246: unchanged (a game-made Mako exit kept for the way back; probe open <map>). v0.21.245: unchanged (15 Dec note 5: a client with no squadmate walks out of its copy of the host's Mako once the host is out of it). v0.21.244: unchanged (15 Dec people session: a body's Normandy room asked away while still loaded is asked back at once; a client's mouse click on a landable panel's Land asks the host; a dead host enemy's copy that a lethal hit leaves alive gets BioPawn.Died). v0.21.243: unchanged (the host's vitals for Shepard come from the Mako's driver while it drives (SpecialSupport.vitalsPawn; me1-qa 002988/003033)). v0.21.242: unchanged (a client's medi-gel lowered by its own game's maximum right after the host's count is written is no use: no request (me1-qa 003024)). v0.21.241: unchanged (DownPose keeps our PlayerController out of FeignDeath/InitRagdoll on the host's Shepard copy (me1-qa 002952)). v0.21.240: unchanged (a client's PlayerController driving the host's Shepard copy while it holds a squadmate takes the squadmate back; every Possess on our PC logged (me1-qa 002932, n20)). v0.21.239: unchanged (probe saverecords also reads SFXEngine.Saves, the Load screen's list (me1-qa 002888)). v0.21.238: unchanged (a squadmate still hidden after the host leaves the Mako is shown even when already walking (me1-qa 002842, Antibaar)). v0.21.237: unchanged (probe 'mako enter' with no name takes the nearest wheeled vehicle (me1-qa n63)). v0.21.236: unchanged (diagnostic: the galaxy panel's HandleEvent commands logged; probe galaxy landguard off|on (H1 keyboard/pad Zoom Out)). v0.21.235: unchanged (the host's automatic landing waits for a map a first-visit talk closed (me1-qa 002812, Edolus)). v0.21.234: unchanged (a client's Land press on a panel with no Land isn't sent to the host (me1-qa 002806, Therum)). v0.21.233: unchanged (a pawn still naming our PC never fires on our clicks (KNOWN_ISSUES Eden Prime fire clicks)). v0.21.232: unchanged (K2: a co-op player's squadmate aims up and down on other screens (BioAnimNodeBlendByAim's aim update hooked, the sender's pitch put back)). v0.21.231: unchanged (the 13 Dec package: v0.21.230's code). v0.21.230: unchanged (a co-op player's Use press during its copy of the host's conversation no longer asks the host for a talk (me1-qa 002720)). v0.21.229: unchanged (DownPoseLE1: the downed host looks down steeper (about -66 degrees; me1-qa 002700)). v0.21.228: unchanged (DownPoseLE1: the downed host's view looks down at his body, his pitch back when he gets up (me1-qa 002698)). v0.21.227: unchanged (probe bones also logs each mesh's render bounds, hidden bits and last render; bones <tag> wake|update (DownPoseLE1, me1-qa 002694)). v0.21.226: unchanged (probe bones <tag|player>: where a pawn's body (its mesh's bones) is against the actor (DownPoseLE1, me1-qa 002686)). v0.21.225: unchanged (probe setting downedRagdoll on|off (me1-qa: DownPoseLE1 row 5)). v0.21.224: unchanged (the host's downed Shepard lies down (FeignDeath ragdoll) on the host and every co-op screen, and gets up when revived (DownPoseLE1)). v0.21.223: unchanged (HudArcLE1: an unswapped squad update of our own when the command menu opens; HUD events and updates around a menu logged (me1-qa 002674)). v0.21.222: unchanged (HudArcLE1: the command menu fills its columns from an unswapped update (me1-qa 002666)). v0.21.221: unchanged (HudArcLE1: the hook is enabled only while a client plays a squadmate; the swap index is good for 250 ms only (review)). v0.21.220: unchanged (a co-op player's big health arc shows the squadmate that player plays (HudArcLE1; not while the command menu is open)). v0.21.219: unchanged (the 12 Dec package: v0.21.216's behaviour; v0.21.217-v0.21.219 add only the hudswap test probe, off unless asked). v0.21.218: unchanged (me1-qa n58: probe shepcopy hudswap hooks the HUD's squad update, so the big arc shows the member a client plays for that call only). v0.21.217: unchanged (probe shepcopy hudswap (the big health arc)). v0.21.216: unchanged (E2450-1: a client's copy of the host's Shepard is taken out of stasis by the streaming triggers it touches, so it is no longer drawn black). v0.21.215: unchanged (probe shepcopy touchlet for E2450-1). v0.21.214: unchanged (E2450-1: a client's copy of the host's Shepard keeps its actor collision, without blocking or touches, so it is no longer drawn black). v0.21.213: unchanged (probe for the black Shepard (E2450-1): shepcopy refresh set|step). v0.21.212: unchanged (probe for the black Shepard (E2450-1): shepcopy refresh coll|move|smooth). v0.21.211: unchanged (probe for the black Shepard (E2450-1): shepcopy collide off). v0.21.210: unchanged (probes for the black Shepard (E2450-1): shepcopy collide, hold). v0.21.209: unchanged (probes for the black Shepard (E2450-1): shepcopy near, unshade). v0.21.208: unchanged (the medi-gel number on a client's HUD: the HUD call with its values, the broken icons of .206 (E2469-1, E2488-1)). v0.21.207: unchanged (probes for the black Shepard (E2450-1): shepcopy raw, swap, redress). v0.21.206: unchanged (the medi-gel number on a client's HUD, sent to the HUD's own button (E2469-1)). v0.21.205: unchanged (a mission's talk waits for the squadmate's lend (E2442-1); the shared medi-gel number on a client's HUD (E2469-1)). v0.21.204: unchanged (the shared medi-gel pool: a new value of ME1's own PurchaseRequest itemType, no packet changed; the Investigate submenu's old vote highlight (E2447-1)). v0.21.203: unchanged (after the failure screen's Resume clients load the save the host's game went back to (R2432-1); the squad, a client's own squadmate too, goes into the Mako on clients when the host gets in (E2424-1)). v0.21.202: unchanged (a menu over the host's Mako no longer puts its squad out on clients (E2407-1); a client's credits keep the host's count). v0.21.201: unchanged (the host's banner says 'No medi-gel left'). v0.21.200: unchanged (a client's copy of the host's Shepard keeps its own health (no near-death screen from the host); countdown without medi-gel; yaw/pitch compare). v0.21.199: unchanged (probes doorinfo and doorset). v0.21.198: unchanged (a host death is sent for 1.5 s more after the body leaves the pawn list). v0.21.197: unchanged (a played copy with its gun away drops the stance at once when the host draws). v0.21.196: unchanged (the squad's 2 s stance check no longer reaches a played copy). v0.21.195: unchanged (probe stancetrace: who sets a played copy's stance). v0.21.194: unchanged (a played copy's squad AI no longer follows Shepard's stance every 2 s). v0.21.193: unchanged (a copy's shields regrown above the host's are put back each tick). v0.21.192: unchanged (probe hp shows the host's last health and shields for a pawn on a client). v0.21.191: unchanged (the host's other squadmates leave the Mako's state on a client). v0.21.190: unchanged (our own cast is pointed at its order's target). v0.21.189: unchanged (a cast with no camera target aims from our own pawn). v0.21.188: unchanged (an enemy's replayed cast no longer hides a client's own hits; probe pawn paths). v0.21.186: unchanged (a client's loot take needs its pawn within reach). v0.21.185: unchanged (the away guard; StateNet shows anim's three numbers). v0.21.184: unchanged (the client's copy of the host's Shepard takes the host's health (me2-code's v0.21.64-66 in ME1)). v0.21.183: unchanged (probe coopload <career> newest). v0.21.182: unchanged (probe savenew). v0.21.181: unchanged (a client's copy's health per mille uses the host's maximum). v0.21.180: unchanged (the drawn guard draws the gun again in the same tick). v0.21.179: unchanged (a drawn copy's holster select is cancelled while its player's gun is out). v0.21.178: unchanged (probe copydraw ready|noready). v0.21.177: unchanged (a drawn copy's controller leaves a leftover scene movement state). v0.21.176: unchanged (an ME1 Shepard is never a host pawn to match). v0.21.175: unchanged (a copy's put-away leaves the game's holster select to the game by default). v0.21.174: unchanged (the host body is never a host pawn to match). v0.21.173: unchanged (probe holstermode game|ours). v0.21.172: unchanged (a power re-ordered within 3 s refused; the redraw line names the select's holster bit and slot). v0.21.171: unchanged (the redraw line up to 3 per put-away, with the story lend). v0.21.170: unchanged (a second order of a pending power refused; what redraws a put-away copy; probe goto leaves other screens' pawns). v0.21.169: unchanged (a client's own power look waits for the host's yes). v0.21.168: unchanged (StateNet: a host body we hid reports nothing; cover action 10 as 0 and low cover as crouched). v0.21.167: unchanged (StateNetLE1). v0.21.166: unchanged (COOP_EXPECT for past fixes). v0.21.165: unchanged (Profile: lines after the start screen). v0.21.164: unchanged (COOP_EXPECT for E2248-1 and E2252-1). v0.21.163: unchanged (cover goto ends the probe's face hold). v0.21.162: unchanged (cover goto watch: placement held at 0.5 s, matinee flag). v0.21.161: unchanged (cover goto watch: what is ahead of the pawn). v0.21.160: unchanged (probe cover goto turns the camera too). v0.21.159: unchanged (probe cover goto places the pawn behind the slot; the watch logs the input). v0.21.158: unchanged (cover goto watch: what the native cover test read on a miss). v0.21.157: unchanged (the crash report file opened at start, written and renamed when a crash comes). v0.21.156: unchanged (a client keeps the game's own hidden enemy copies hidden). v0.21.155: unchanged (the crash report header built without the CRT; StuckWatch times an orphan kind from its own start; StateNet names its pawn ids). v0.21.154: unchanged (StateNet quiet from the host cutscene sync). v0.21.153: unchanged (the crash report header written before the CRT part; StateNet quiet while the host is in a scene). v0.21.152: unchanged (G6 puppet placement steps, the re-boarded squadmate moved into the Mako, StateNet quiet in scenes and for hidden pawns, stuck fake). v0.21.151: unchanged (a finished fade to black reads black; a refused puppet move retried with blocking off; matinee-moved pawns report no location). v0.21.150: unchanged (the black screen verdict for StuckWatch logged). v0.21.149: unchanged (StateNet: no hidden/location for riders, nothing at the origin). v0.21.148: unchanged (probes helmet and keybinds in every mode, the pad block's COOP_EXPECT, an orphan conversation mode turned off, StuckWatch/PortStateNet tuning from 001887 and me2-qa 001900/001901). v0.21.147: StateDigest (0x6C, automation item 1: the ports send the cross-screen state diff; ME2 517 too). v0.21.144: EnemyCastFx (0x6B, G3: a host enemy's power on the clients' copies; ME2 516 too). v0.21.143: GalaxyNotice (0x6A, H3: a survey's result message for every player; ME2 515 too). v0.21.41: MakoGunnerOp OnFoot/Board, State.targetNetId = the players on foot (G6). v0.21.39: the host's SquadRankResult points-only (kRankPointsOnly) sent in ME1 too. v0.21.38: HubUseResult OpenShop (a client's talk's shop opens on its screen). v0.21.3: ShepardLook (the host's Shepard's armour and helmet on clients); the gunner's shot counts and fire probe; the host's shop redrawn after a client's sale. v0.21.2: MakoGunnerOp::Shot (the host's Mako shots for its gunner); Back + RB takes the seat; a copy's CoverLeanBias; a client's sell all junk through the host; stand-in follow trace. v0.20.141: 509: movementFlags bits 10-13 = the sender's cover action (other players' cover pose on their copies). v0.20.127: unchanged (a client's landable planet panel keeps its Land off). v0.20.126: unchanged (the CIC console asks the helm; a client's Land press is the host's). v0.20.125: unchanged (a client pilot's travel, surveys and landings through the host: GalaxyAction). v0.20.124: unchanged (probe galaxy seek). v0.20.123: Helm (0x65), GalaxyState also client -> host (the helm rule); GalaxyAction / GalaxyActionResult (0x66/0x67). (507 = v0.20.122: unchanged (probe galaxy highlight). v0.20.121: unchanged (probes galaxy landable, galaxy select). v0.20.120: unchanged (the galaxy map's TravelConfirm logged; probe galaxy confirm). v0.20.119: unchanged (probes: cooptest hub galaxylocal, galaxy ints/setint/fire). v0.20.118: unchanged (the galaxy box: the planet by its system row, kept through the relay jump). v0.20.117: unchanged (Orbiting only at the planet panel; probe galaxy row). v0.20.116: GalaxyStatePacket.active kGalaxyFlying/Orbiting with the place's names (the clients' galaxy box says where the host is). v0.20.115: unchanged (the galaxy map is detected, game mode 9; probe galaxy). v0.20.114: unchanged (the Mako seat key H, the first free of HJLUYNBOP). v0.20.113: MakoGunner (D2, the Mako gunner seat). v0.20.112: unchanged (probe mako tp). v0.20.111: unchanged (probe mako view aims the shots). v0.20.110: unchanged (probe mako aim view). v0.20.109: unchanged (probe mako vpwatch). v0.20.108: unchanged (probe mako splitcam). v0.20.107: unchanged (probe mako split). v0.20.106: unchanged (probe mako ctl, steer). v0.20.105: unchanged (probe mako only). v0.20.104: unchanged (a client holds the host's plot changes while its own launch chain runs). v0.20.103: unchanged (a client names the enemies it hides with the existing EnemyInfoRequest; the host keeps their room shown when its streaming only hid it). v0.20.102: unchanged (a moving copy crouches and stands up mid-walk; a body stuck falling while its sender is not walks again). v0.20.101: unchanged (a body we move is out of PHYS_Walking while it moves, so its walk animation follows: Kaidan no longer slides). v0.20.100: unchanged (probe bodymove 2048 logs what the tick left of a body's velocity; 512 PHYS_None while moving). v0.20.99: unchanged (probe animwatch/animtree print the start snapshot and desired max speed as fractions, GroundSpeed and the controller). v0.20.98: unchanged (probe bodymove bits 128/256: a moved body's desired max speed as a fraction, its start speed snapshot). v0.20.97: unchanged (probe animspeed; animwatch/animtree show a speed node's type and start state). v0.20.96: unchanged (the squad command menu key opens the menu for a possessed squadmate). v0.20.95: unchanged (the command-menu pick matched on BioSFHandler_PCHUD too, the HUD the PC game uses). v0.20.94: unchanged (a client's command-menu pick of its own squadmate's power is asked of the host, as Alt+N; picks for the host's pawns are not ordered on clients). v0.20.93: unchanged (probe commandmenu logs each squad member's stored tactical order; commandmenu orders). v0.20.92: unchanged (probe commandmenu logs IsInCombatActionState and the command target). v0.20.91: unchanged (probe commandmenu close). v0.20.90: unchanged (probe commandmenu: the PC command menu for the pawn we play, research). v0.20.89: unchanged (an elevator found under a SequenceReference too; its own fire refused both ways). v0.20.88: unchanged (a mission elevator's use is the host's on clients; the host's ride runs it there). v0.20.87: unchanged (the 8 Nov session: the +0xbd82a5 holster-switch guard, a save the engine doesn't list rescanned, a touch firing >5/s slowed, hits reported by damage, a host talk's end ends ours). v0.20.86: unchanged (me3-code's 6241f6b: op-net ops in ambient sequences are local differences, never flagged). v0.20.85: unchanged (me2-code's 7be2e51/488a2e7: our own playing scene's level kept too, a kept level lingers 10 s). v0.20.84: unchanged (me2-code's 6fa8766: a host scene's level kept shown on a client while the scene is due or plays). v0.20.83: unchanged (the host's per-tick puppet decision waits for its player's transforms too). v0.20.82: unchanged (a claimed squadmate keeps its AI on the host until its player sends from the host's map; the guard's matinee stop not counted by the op net). v0.20.81: 505 (me2-code's KismetOpResult in the ports; ME1 sends and takes none, its switch classes are local). 505 (ME2 v0.19.121, shared Port): KismetOpResult (0x62) in the ports (census C). (504 =) v0.20.80: unchanged (op-net counts from every world start, ops run before a window; a host event our count already reached is logged). v0.20.79: 504 (census #3/#4 in ME1: the level data and the op net; a host spawner started only for a run-once gate whose bool is set here, both ports). 504 (ME2 v0.19.119, shared Port): OpNetDigest (0x63) in the ports (census #4). (503 =) v0.20.78: unchanged (a skill game result with its user as the originator is asked of the host too). v0.20.77: unchanged (probe use <placeable> win|fail; the goto line names the pawn moved). v0.20.76: unchanged (a client's own autosave skipped by its Activated only, so its chain goes on; me2-code's player-var guard and Kismet damage skip; probe use on a placeable). v0.20.75: 503 (the census fixes: a client's own placeable/skill-game/damage fires asked of the host, host-only input/physics/view events, gated spawners started, client autosaves off; ME1 sends and applies WorldStreamStates). 503 (ME2 v0.19.118, shared Port): WorldStreamStates (0x60) in the ports (the host's streaming state names, census N1). v0.20.74: unchanged (ME1/ME2 shared: the story banner's quiet period 5 s and while the host's cutscene plays). v0.20.73: unchanged (ME1/ME2 shared: no story banner while our own screen shows a scene; a copy's capped-health line once per pawn). v0.20.72: unchanged (ME1/ME2 shared: a copy's damage baseline is the health it holds after our write). v0.20.71: unchanged (ME1/ME2 shared: a new pawn under a host enemy id takes its baseline, no damage report; probe target standin:<class>). v0.20.70: unchanged (probe cooptest census hold: missing enemies' rooms not shown, for the stand-in test; the probes' target `standin`). v0.20.69: unchanged (ME1/ME2 shared: single pad bindings (ping, use) skip while Back is held; ME1 stand-ins change squads the game's way). v0.20.68: unchanged (ME1: a repeating touch sent at most once a second; probe cooptest dooropen; stand-in and spawncopy log their side and hostility). v0.20.67: unchanged (ME1: a stand-in joins a squad of the host enemy's faction; EnemyInfo.archetype "|side:"; probe padpress in the ports). v0.20.66: unchanged (ME1/ME2 shared: Back + pad buttons for votes, the hub prompt and the squad menu, as ME3 v0.18.77). v0.20.65: unchanged (ME1: EnemyInfo.archetype carries "type:<actor type>" for placed pawns; a stand-in takes it). v0.20.64: unchanged (ME1: an enemy copy spawned by class and actor type, no template). v0.20.63: unchanged (ME1: a player's crouch or low cover crouches its copy, through the movement flags' InCover/Crouched bits). v0.20.62: unchanged (ME1: missing host enemies asked about after 1 s; stand-ins tried behind a setting, off by default). v0.20.61: unchanged (ME1 probe `cover`: a pawn's cover bytes watched or written). v0.20.60: unchanged (ME1: the swap poll only with our window in focus; no priceless sells). v0.20.59: unchanged (ME1: a possessed squadmate swaps weapons on the game's swap key). v0.20.58: unchanged (ME1 probe `store`: open a loaded shop, buy/sell presses). v0.20.57: unchanged (ME1: a client's own reply wheel hidden while the host picks). v0.20.56: DialogueStatePacket holds 16 replies, voteMask 16 bits (shared with ME2 and ME3). (501 = v0.20.55: unchanged (ME1: our Shepard moves to the host's spot once the lend is known during the talk). v0.20.54: unchanged (ME1: our Shepard takes the host's spot in a talk that borrowed our squadmate). v0.20.53: unchanged (ME1: a squadmate handed back with no AI of its own gets its default controller; the Gianna-talk crash). v0.20.52: unchanged (ME1 crash files list the ProcessEvent calls in progress). v0.20.51: unchanged (the 5 Nov ME1 people session fixes: held weapon after K-window changes, no UI-world events sent, late host picks dropped, wheeled talks never ambient, every Use key, a fresh host save after a dropped load, steady body speed, votes played at once). v0.20.50: unchanged (ME1: no host body at the main menu or on another map than the host's). v0.20.49: unchanged (ME1 squad menu Gear and Mods on ME3's LoadoutRequest/State and WeaponModRequest/Result). v0.20.48: unchanged (ME1 hub bodies: m_fDesiredMaxSpeed 1 while moving, probe `bodymove`; `keybinds =<key>`). v0.20.47: unchanged (ME1 probe `animwatch` sees the walk: no child-weight prune, Bio speed/state nodes; the host body shows after 1 s). v0.20.46: unchanged (ME1 probe `animtree`: a pawn's whole anim tree with the Bio nodes' choices). v0.20.45: unchanged (ME1 F3: the host's Shepard as a body on clients in ME1's hubs). v0.20.44: unchanged (ME1 F2: a puppet's velocity from its movement when none is given). v0.20.43: unchanged (ME1 probe `animwatch`: a pawn's speed, physics and anim tree every 0.5 s). v0.20.42: unchanged (ME1 probe `shepcopy light reattach|recreate|full` and the env's own lights logged). v0.20.41: unchanged (ME1 probe `shepcopy light rebind`: the copy's parts re-pointed at its own light env). v0.20.40: unchanged (ME1 probe `shepcopy light [reset|share]`, `shepcopy turn`: the copy's light environment). v0.20.39: unchanged (ME1 probe `shepcopy look [fix]`: the copy's mesh parts, materials and lighting against ours). v0.20.38: unchanged (ME1: a moved hub body asked for the combat exit at once; probes station <squad name>, walk to <target>). v0.20.37: unchanged (ME1 probe `shepcopy` passes our actor type to Actor.Spawn; `shepcopy hench`). v0.20.36: unchanged (ME1 probe `walk`). v0.20.35: unchanged (ME1: a hub body we move is asked to leave its action station; probe `station`). v0.20.34: unchanged (ME1 probe `shepcopy` spawns from the archetype: the live pawn as a template overflowed the stack). v0.20.33: unchanged (ME1: in hubs the host's name tag follows the host's position, not our hidden Shepard; probe `shepcopy`). v0.20.32: unchanged (ME1: a hub wheel's vote waits until the host knows who watches the talk). v0.20.31: unchanged (ME1: Use = Game follows the game's PC_Action key, a tap; a press not sent says why; a hub talk no player watches gets no vote). v0.20.30: unchanged (ME1: a copy's refused AddUsePower names the game's power checks, the cleared cooldown and the target). v0.20.29: unchanged (ME1: the host knows a one-liner PortScenes kept local as ambient; the request line names its conversation ops). v0.20.28: unchanged (ME1: a client's NPC talk in a mission asks the host as in hubs; other players' squadmates aren't selectable; a kill copied from the host counts as a drop). v0.20.27: unchanged (ME1: a client logs each hit on one of the host's copies: damage, instigator, health before and after). v0.20.26: unchanged (ME1: a possessed squadmate draws its weapon when fire is held; probe `fire`). v0.20.25: unchanged (ME1: probe `face`; a client counts a reaction replaced by a newer one apart from "not taken"). v0.20.24: unchanged (ME1: a client's reported hit makes the host's pawn react and goes to the other clients; reaction sizes in sevenths). v0.20.23: unchanged (ME1: host hit reactions go to the clients' copies in ME3's EnemyReaction, its action byte = direction and size; a client logs a pickup request with no answer). v0.20.22: unchanged (ME1: retries of a joiner's save alone in its career folder alternate LoadMostRecentSaveRecord and loadgame). v0.20.21: unchanged (ME1: a joiner's save loads by LoadMostRecentSaveRecord only when it is the only save in its career's folder). v0.20.20: unchanged (ME1: a cast with no target is aimed at the order's target on the host, else the nearest hostile on the client). v0.20.19: unchanged (ME1: a joiner's save in a career folder the game had not listed yet loads by LoadMostRecentSaveRecord). v0.20.18: unchanged (ME1: cast log lines counted per caster and power; the goto probe catches a fall). v0.20.17: unchanged (ME1: at the hand-back Shepard's copy names our PlayerController again, so our squadmate is let go first; the hand-back re-possesses Shepard if it was lost). v0.20.16: unchanged (ME1: the client lets go of its Shepard copy's cast controller before taking Shepard back). v0.20.15: unchanged (ME1 built on b4cc4d2's FindName: 833d0f7 had missed ME1's names, so v0.20.14 sent no casts; PortCastFx logs names still missing after 20 s). v0.20.14: unchanged (ME1: the client's Shepard copy gets its own BioAI_Inactive to cast; a cast event matched by power). v0.20.13: unchanged (ME1 buffs aimed at their caster; a client logs whether a copy's cast ran). v0.20.12: unchanged (ME1 buff glows on other screens: a fake's impact on its own copy let through). v0.20.11: unchanged (ME1 fakes swallow their tech beacons' impacts; cast lines counted per power). v0.20.10: unchanged (ME1 copies cast again: Shepard by squad order, a frozen AI's queue cleared; tech beacons aren't enemies; a client may arm a vote early). v0.20.9: unchanged (ME1 casts from BioPowerScript.StartPhase; a client shows the level a missing host enemy is placed in). v0.20.8: unchanged (client probes `cooptest vote <n> [arm]`, `cooptest mycast`). v0.20.7: unchanged (ME2's v0.19.22 PortCombat changes; ME1's hostile test). v0.20.6: unchanged (ME1 now sends and plays ME3's PowerCastFx: other players' casts on every screen). v0.20.5: unchanged (fixes from ME1 Cowork's WORKLIST_2026-10-29). v0.20.4: unchanged (fixes from ME1 Cowork's WORKLIST_2026-10-28). v0.20.3: unchanged (fixes from ME1 Cowork's WORKLIST_2026-10-27c). v0.20.2: unchanged (fixes from ME1 Cowork's WORKLIST_2026-10-27/27b). v0.20.1: unchanged (ME1 containers use PickupRequest/PickupTaken kind Treasure). v0.20.0: unchanged (ME1's own version line; 501 = ME2 v0.19.10-v0.19.15, see below)
static_assert(CoopVersionOnLine(ME3LE_COOP_VERSION_STRING, ME_COOP_VERSION_LINE),
              "ME1's version must be on the shared line (ME_COOP_VERSION_LINE.<bugfix>)");
#else
// ME2 (ME1 too up to v0.19.15).
// v0.19.0 (user request 2026-10-19: leave ME3 alone until it is tested; build ME1/ME2): the ME1 and ME2 ports have their
// own version line from here, so their wire changes never touch the ME3 build (v0.18.3, protocol 433 above). The
// handshake's gameId already refuses a player from another game; these numbers are only compared within one game.
#define ME3LE_COOP_VERSION_STRING "0.21.341"
#define ME3LE_COOP_PROTOCOL_VERSION 523   // v0.21.335 (ME2): MeleeAction (0x22) used by ME2: action 1 Pistol_Whip, 2 Rifle_Butt. 522: v0.21.252 (ME2): unchanged (the log says what our tick costs). v0.21.251 (ME2): unchanged (a played squadmate's level asked back on every tick). v0.21.250 (ME2): unchanged (gates shut by the host's story use). v0.21.249 (ME2): unchanged (more give-back spots). v0.21.248 (ME2): 521 = EnemyFlags::PlotProtected (004144). v0.21.247 (ME2): 520 = EnemyFlags::Hostile from ME2's host too (004127). v0.21.194 (ME2): unchanged (an event output that another chain's op made look fired is not sent, 003665). v0.21.193 (ME2): unchanged (a client retouches its stream triggers after the host's state names, 003660). v0.21.192 (ME2): unchanged (no join hold after the joiner took our last save, 003641). v0.21.191 (ME2): unchanged (probe goto and cover leave take our own pawn out of cover the way the game does, 003607). v0.21.190 (ME2): unchanged (cooptest use says why a Used event fires nothing, and force fires it, 003596). v0.21.189 (ME2): unchanged (a give-back beside the host waits for a floor there and shows the host art levels, 003578). v0.21.188 (ME2): unchanged (a hub give-back with no kept spot goes beside the host; probe fight kill, 003572). v0.21.187 (ME2): unchanged (hub lend: no return to a far or origin spot, 003560). v0.21.186 (ME2): unchanged (probes door use, skillgame, 003542). v0.21.185 (ME2): unchanged (probe goto x,y,z, 003500). v0.21.184 (ME2): unchanged (cooptest use: an exact full path wins, 003493). v0.21.183 (ME2): unchanged (a world kept a mission starts the host ops on clients, 003480). v0.21.182 (ME2): unchanged (every debug end is turned off on clients again, 003470). v0.21.181 (ME2): unchanged (only a debug end leading to Mark_Henchmen_Present is turned off on clients, 003460). v0.21.180 (ME2): unchanged (a stale talk copy on a line is moved on by SkipNode before any forced end, 003455). v0.21.179 (ME2): unchanged (census-shown levels follow the host unload; a stranded squadmate goes beside the host, 003450). v0.21.178 (ME2): unchanged (a stale talk loses gone actors before its EndConversation, 003447). v0.21.177 (ME2): unchanged (probe store yes finds message box subclasses; probe gamemodes, 003445). v0.21.176 (ME2): unchanged (a client hub watch also ends in a world kept a mission, 003442). v0.21.175 (ME2): unchanged (probe guipanels: list and remove GUI panels, 003438). v0.21.174 (ME2): unchanged (probe reply last and reply auto, 003433). v0.21.173 (ME2): unchanged (probe store yes: no class default box; HideAllMessages for a box with no object, 003431). v0.21.172 (ME2): unchanged (probe store yes hides a box with no running op; probe loadoutgui close, 003423). v0.21.171 (ME2): unchanged (a client turns off the input of a SEQ_DEBUG_ sequence FinishSequence, 003417). v0.21.170 (ME2): unchanged (the SEQ_DEBUG_ transition skip armed on any map, not only in missions, 003411). v0.21.169 (ME2): unchanged (a client skips its own plot transitions in SEQ_DEBUG_ sequences, the EndGm1 crash 003402-003408). v0.21.168 (ME2): unchanged (probe recordgui continue closes the mission start squad Powers screen, 003405). v0.21.167 (ME2): unchanged (the power wheel controller guard also runs right after the game PlayerTick, 003402). v0.21.166 (ME2): unchanged (the host sends transforms only after announcing its map; a fall with the host on another map goes to our safe spot, 003398). v0.21.165 (ME2): unchanged (at the other-map hold our copy of the host Shepard goes beside our squadmate, 003391). v0.21.164 (ME2): unchanged (the other-map transform hold only once the host map is known, me1-code). v0.21.163 (ME2): unchanged (a client on another map than the host applies none of its transforms; a quick re-death gets up on a safe spot, 003384). v0.21.162 (ME2): unchanged (probe optionsgui continue for the prologue Options screen; a touch feeding one op from both outputs sends one side). v0.21.161 (ME2): unchanged (the player list names our Shepard on a map with no squad, 003360). v0.21.160 (ME2): unchanged (a new pawn at the freed address of a dead one no longer inherits its key and id, 003355). v0.21.159 (ME2): unchanged (a factory pawn is searched from where it was first seen; a missed one still uses its number, 003344). v0.21.158 (ME2): unchanged (a host spawner run soon after our start of its last one is kept for unheld spawners too, 003338). v0.21.157 (ME2): unchanged (a spawner-keyed pawn is never matched to another host pawn by position, 003334; all the map start events capped, 003335). v0.21.156 (ME2): unchanged (a host spawner run soon after the last one we started for the host is no longer dropped, 003332). v0.21.155 (ME2): unchanged (a late pre-mission routine no longer starts the level again: re_LevelStartupFinished capped, 003330). v0.21.154 (ME2): unchanged (a host death opens a shut damage gate on our copy, then BioPawn.Died; a late pre-mission routine leftover Cinematic mode cleared, 003325). v0.21.153 (ME2): unchanged (clients skip their own KillPawn in missions, 003321; the host sends every respawn factory run by count, 003322). v0.21.152 (ME2): unchanged (a factory restart opens a pawn search only for a new pawn: already keyed Spawned pawns count, 1 s and seen after the last look, me1-code review). v0.21.151 (ME2): unchanged (a factory run that restarts its spawn count keys its pawns; a later queued host run of a spawner is not dropped here, 003318). v0.21.150 (ME2): unchanged (a host-started respawn factory finds the spawn location that feeds it through conditions and variable sets too, 003315). v0.21.149 (ME2): unchanged (a black screen left up in play is lifted in a world whose squad is stored for a drive too, 003313). v0.21.148 (ME2): unchanged (the census lists host pawns that are not fighters apart and keeps a squadmate level closed while the squad is stored, 003309). v0.21.147 (ME2): unchanged (a world that had a mission squad keeps enemy authority and the census while the level stores the squad for a drive, 003303). v0.21.146 (ME2): unchanged (a released client spawner is held again after its one run, 003299). v0.21.145 (ME2): unchanged (a client on another map than the host takes no squadmate; a refused map follow sends the save made in that world again, 003297). v0.21.144 (ME2): unchanged (a mission world stays one while the level stores the squad, so the host Hammerhead factory run is sent, 003295). v0.21.143 (ME2): unchanged (the intro hold does not wait for a player who can only come by a host save that waits, 003292). v0.21.142 (ME2): unchanged (a map follow keeps waiting for a save past 10 min and tells the clients; the first can't-save is logged without a reason too, 003261). v0.21.141 (ME2): unchanged (Arrival's maps run enemy authority and the census as a mission, PortGame::SoloCombatMap, 003260). v0.21.140 (ME2): unchanged (two puppets on each other's spots change places; the swap window also runs from a new possession, 003257). v0.21.139 (ME2): unchanged (split fire never turns a henchman onto a co-op Hammerhead, 003242). v0.21.138 (ME2): unchanged (the host copies a client's own Hammerhead while its own squad is empty, 003232). v0.21.137 (ME2): unchanged (the power wheel's player controller kept every tick, 003228 crash; probe convinfo logs the talk's speakers). v0.21.136 (ME2): unchanged (a client's Hammerhead section is kept while its own squad is empty, 003223). v0.21.135 (ME2): unchanged (a talk copy out of the current slot is left alone while a cutscene plays, 003190). v0.21.134 (ME2): unchanged (a handed-back squadmate is no conversation's player any more, 003175/003184 crash). v0.21.133 (ME2): unchanged (a client line the host never played is logged, N3169.talkline). v0.21.132 (ME2): unchanged (probe dumpsquad logs InPlayerParty). v0.21.131 (ME2): unchanged (a level a scene keep showed takes the host's hidden state once the keep ends). v0.21.130 (ME2): unchanged (probe galaxy cluster, state, stick). v0.21.129 (ME2): unchanged (probe cooptest hidepawn). v0.21.128 (ME2): unchanged (no squadmate bar while the power or weapon wheel is open). v0.21.127 (ME2): unchanged (a client pilot's out-of-fuel penalty taken from the party's minerals on the host). v0.21.126 (ME2): unchanged (15 Dec people session ME2 notes 1, 3, 4, 6: a client pilot's galaxy line on the host, the client's Squad Weapons screen closed, a client's door press uses the host's door, a hidden enemy copy shown as the host's). v0.21.125 (ME2): unchanged (no fallback host body in a world where the host listed a squad). v0.21.124 (ME2): unchanged (no fallback host body while the host chooses the squad). v0.21.123 (ME2): unchanged (the fallback host body needs the host's empty roster; hidden in the host's cinematic). v0.21.122 (ME2): unchanged (a host body for the host's Shepard on a client playing its own Shepard as the fallback). v0.21.121 (ME2): unchanged (probe shepbody look copies the helmet override and casual flag; shepbody turn). v0.21.120 (ME2): unchanged (probe shepbody look: our morph head and CopyPawnAppearance; follow by the puppet mover). v0.21.119 (ME2): unchanged (probe shepbody: a second Shepard body). v0.21.118 (ME2): unchanged (the Shepard fallback: the host tag at the host, player1 not compared). v0.21.117 (ME2): unchanged (our squadmate armed at once after a menu closes). v0.21.116 (ME2): unchanged (a client confirms again a squad screen that opens after its confirm). v0.21.115 (ME2): unchanged (a client confirms its own squad screen once it opened and its world settled). v0.21.114 (ME2): unchanged (the 13 Dec package: v0.21.113 code). v0.21.113 (ME2): unchanged (the 13 Dec package: v0.21.112 code). v0.21.112 (ME2): unchanged (the 13 Dec package: v0.21.111 code). v0.21.111 (ME2): unchanged (the host copy of a co-op Hammerhead 5 s from its destroy). v0.21.110 (ME2): unchanged (split fire: 5 s grace for a new co-op Hammerhead). v0.21.109 (ME2): unchanged (split fire: a wrecked Hammerhead released at once). v0.21.108 (ME2): unchanged (A4 split fire: enemies take turns at the co-op Hammerheads). v0.21.107 (ME2): unchanged (Hammerhead health: no cap at the max, held against self-repair). v0.21.106 (ME2): unchanged (Hammerhead health not capped at its max: it starts above it). v0.21.105 (ME2): unchanged (Hammerhead health as a share of the max; probe hammer target prefer|force). v0.21.104 (ME2): unchanged (probe opsoff). v0.21.103 (ME2): unchanged (hammer target probe counts AIs hostile to the host Hammerhead). v0.21.102 (ME2): unchanged (respawn factory spawn request; hammer target probe). v0.21.101 (ME2): HostMissionFailed (the host shows its mission-failed screen). 518 = v0.21.100 (ME2): unchanged (Hammerhead health from its damage module). v0.21.99 (ME2): unchanged (F2697: client spawners follow host runs). v0.21.98 (ME2): unchanged (open/savenew guards). v0.21.97 (ME2): unchanged (probes: open <map>, savenew). v0.21.96 (ME2): unchanged (the 12 Dec package). v0.21.95 (ME2): unchanged (a probe for the combat flag). v0.21.94 (ME2): unchanged (First Aid where combat is off). v0.21.93 (ME2): unchanged (a probe for First Aid). v0.21.92 (ME2): unchanged (a log line for the order). v0.21.91 (ME2): unchanged (First Aid targets its caster). v0.21.90 (ME2): unchanged (an ordered First Aid). v0.21.89 (ME2): unchanged (the squad spawn event). v0.21.88 (ME2): unchanged (the Mission Computer, the medigel probes). v0.21.87 (ME2): unchanged (the HUD after a cut-short conversation). v0.21.86 (ME2): unchanged (the medigel kill probe). v0.21.85 (ME2): unchanged (the Mission Computer, display only). v0.21.84 (ME2): unchanged (squadmates swapped after a load, readout logging). v0.21.83 (ME2): unchanged (the medi-gel number). v0.21.82 (ME2): unchanged (the save the host goes back to). v0.21.81 (ME2): unchanged (squad ranks after a mission launch). v0.21.80 (ME2): unchanged (a rebuild with the shared host banner text). v0.21.79 (ME2): unchanged (the host copy keeps its own health). v0.21.78 (ME2): unchanged (a wheel left drawn is hidden). v0.21.77 (ME2): unchanged (the host resends a death for 1.5 s). v0.21.76 (ME2): unchanged (a new Hammerhead is placed 700 units from the host vehicle). v0.21.75 (ME2): unchanged (a client that falls out of the level is put beside the host). v0.21.74 (ME2): MovementFlags::HostVehicle (the host's transform is its vehicle, not its Shepard). 517 = v0.21.73 (ME2): unchanged (probe `cover key`). v0.21.72 (ME2): unchanged (the host keeps a client's damage events until their level is shown). v0.21.71 (ME2): unchanged (a client's depot fuel charges the party; a matinee holding our pawn counts as a scene; barrels follow other screens' damage events; obj.* as Custom). v0.21.70 (ME2): unchanged (a controller left in PlayerFalling by a pawn that never landed is walked at once; obj.* takes damageable BioPhysicsActors, leaves out BioG_*). v0.21.69 (ME2): unchanged (diagnostic: StateNet obj.* for destructible placeables and COOP_EXPECT D2.placeable; probe galaxy buyfuel). v0.21.68 (ME2): unchanged (diagnostic: the host logs a no-target power's spot distance; the shoot probe's rounds count over reloads). v0.21.67 (ME2): unchanged (the 10 Dec package's one-commit build: v0.21.66 plus me1-code's shared Port changes of ME1 v0.21.181-189). v0.21.66 (ME2): unchanged (the held copy of the host's Shepard has its regen off; the shoot probe holds Controller.bFire). v0.21.65 (ME2): unchanged (a client's copy of the host's Shepard is held at the host's numbers every tick while he is down or dead, V265.hold). v0.21.64 (ME2): unchanged (a client's copy of the host's Shepard takes the host's health and shields; PlayerFalling left for PlayerWalking, V264.pcstate). v0.21.63 (ME2): unchanged (a possessed squadmate empty-handed in a mission takes a weapon, V263.armed; shoot diagnostics, AmmoUsedCount read as a float). v0.21.62 (ME2): unchanged (no placement retry for vehicles or parked pawns; probe goto needs a floor, shoot logs the weapon and rounds, new probe weapon). v0.21.61 (ME2): unchanged (the get-up arms its pawn with SetWeaponImmediately; puppet SetLocation retry; no credit flicker). v0.21.60 (ME2): unchanged (the get-up takes its best weapon at once; COOP_EXPECT V260.hostwheel). v0.21.59 (ME2): unchanged (a kept fight room gets the game's own unload or hide back at the release; probe goto leaves other screens' pawns). v0.21.58 (ME2): unchanged (a pawn that died on a client screen gets a new inventory, its weapons and resources, at the get-up). v0.21.57 (ME2): unchanged (a leftover Cinematic mode under our own GUI screens is cleared when they close). v0.21.56 (ME2): unchanged (StateNet res.* also through DrivenVehicle or the on-foot inventory; logged). v0.21.55 (ME2): unchanged (StateNet res.* reads a vehicle's driver). v0.21.54 (ME2): unchanged (COOP_EXPECT for past fixes; StateNet resources and streaming levels; a raised maximum health keeps its share). v0.21.53 (ME2): unchanged (our copy of the host's Hammerhead follows it in; no name tag over a hidden body). v0.21.52 (ME2): unchanged (StateNet: both screens report the same pickups). v0.21.51 (ME2): unchanged (StateNet tag reports from a client without a claim). v0.21.50 (ME2): unchanged (StateNet compares the name tags and the salvage pickups). v0.21.49 (ME2): unchanged (StateNet compares the name tags and the salvage pickups). v0.21.49 (ME2): unchanged (our copy of the host's Hammerhead holds its place on a sample jump; StateNet: only the player that was the vehicle waits). v0.21.48 (ME2): unchanged (StateNet: players quiet in a vehicle section). v0.21.47 (ME2): unchanged (StateNet: each player's cover). v0.21.46 (ME2): unchanged (COOP_EXPECT logs each row's first pass). v0.21.45 (ME2): unchanged (COOP_EXPECT checks D2.attachdup, A5.hammer). v0.21.44 (ME2): unchanged (the GUI-only pass and the wheel-option rebuild taken out again). v0.21.43 (ME2): unchanged (a GUI-only pass clears a leftover conversation panel). v0.21.42 (ME2): unchanged (the leftover wheel options cleared with no conversation). v0.21.41 (ME2): unchanged (the leftover clear keeps watching while our conversation finishes). v0.21.40 (ME2): unchanged (an ambient conversation isn't the host's talk; the stale wheel options rebuilt). v0.21.39 (ME2): unchanged (a conversation's leftover GUI and Conversation/Cinematic mode cleared). v0.21.38 (ME2): unchanged (a waiting wheel ends our stale copy by itself; stale-check lines). v0.21.37 (ME2): unchanged (our copy of the host's conversation ended when another took the current slot). v0.21.36 (ME2): unchanged (a leftover copy of the host's previous conversation ended; the wheel GUI hidden). v0.21.35 (ME2): unchanged (inject squad= names through the ports' own tables). v0.21.34 (ME2): unchanged (a client wheel the host has no conversation for is ended in a mission). v0.21.33 (ME2): unchanged (PortTalk names a conversation of our own left after the host's). v0.21.32 (ME2): unchanged (an orphan black screen lifted in ME2 too; StateNet: each player's Hammerhead). v0.21.31 (ME2): unchanged (a client squadmate takes the host's vitals as a share of its own maximum). v0.21.30 (ME2): unchanged (re_henchSpawnComplete never sent: the pre-mission screens; streaming keep). v0.21.29 (ME2): the first ME2 release on 517. 517 (ME1 v0.21.147, me2-code agreed): StateDigest (0x6C) sent by the ports (PortStateNet); ME2's version string moves at its next release. v0.21.28 (ME2): unchanged (probe waitfor/wait queue, COOP_EXPECT, ME2 shoot and streaming show). v0.21.27 (ME2): unchanged (attached event copies matched by originator: the geth hubs' destruction). v0.21.26 (ME2): unchanged (AwardResource makes a point of interest the host's: the Collector ship's salvage). v0.21.25 (ME2): unchanged (a point of interest's walk leaves a finished sub-sequence: the Collector ship's salvage). v0.21.24 (ME2): unchanged (the 26 Nov session: helm fallback, Hammerhead kill volume, LeaveWorld local, story points of interest and salvage go to the host, the host's tag over its Hammerhead). v0.21.23 (ME2): no ME2 change, a release on 516 for the combined package. 516 (ME1 v0.21.144, shared wire): EnemyCastFx (0x6B; ME2 sends and takes none). 515 (ME1 v0.21.143, shared wire): GalaxyNotice (0x6A; ME2 sends and takes none). v0.21.22 (ME2): unchanged (the rank status line's name, a maxed power's refusal). v0.21.21 (ME2): unchanged (an evolution counts for its base power; the points the mod sets go to the records too). v0.21.20 (ME2): unchanged (the record write never lowers a level and leaves a record the pawn is behind alone). v0.21.19 (ME2): unchanged (a pawn behind its record on a rank takes the record's points too). v0.21.18 (ME2): unchanged (the client's copy takes its record too; a stale Normandy pawn takes the record's level and points). v0.21.17 (ME2): unchanged (a claimed squadmate outside the squad takes its saved ranks through SFXSaveGame.LoadPowers). v0.21.16 (ME2): unchanged (ranks bought for an out-of-squad squadmate written to the save game's own record list too; the shotguns' M glyph). 514 (ME2 v0.21.15): SquadRankResult ok 2 = the host's count of the squadmate's unspent points (kRankPointsOnly, PortRanks; the client's menu); ranks bought for an out-of-squad squadmate written to its save record. v0.21.14 (ME2): unchanged (squad menu fixes from QA 001475/001478: evolved powers keep their rank-4 cells, unloaded weapons by the game's name). v0.21.13 (ME2): unchanged (B3: the squad menu in ME3's layout). v0.21.12 (ME2): unchanged (the squadmate's level held through the galaxy map). v0.21.11 (ME2): unchanged (a rebuild with the shared PortSave rejoin fix). v0.21.10 (ME2): unchanged (only the by-name level ask after the galaxy map). v0.21.9 (ME2): unchanged (the squadmate's level asked for by name after the galaxy map). v0.21.8 (ME2): unchanged (the squadmate taken back after the galaxy map). v0.21.7 (ME2): unchanged (a mined node goes to the host; a log of why a held hub claim isn't taken). v0.21.6 (ME2): unchanged (the galaxy map opens with our Shepard, the squadmate taken back after; hammer goto moves the rigid body). v0.21.5 (ME2): unchanged (a hub squadmate out of the pawn list kept 3 s; probes hammer nodes, hammer goto). v0.21.4 (ME2): unchanged (a parked hub squadmate is moved after the possession). v0.21.3 (ME2): unchanged (the wheel's player controller put back after OnPanelRemoved; a parked hub squadmate; probe hammer mine). v0.21.2 (ME2): unchanged (the host flags its own vehicle's shots with the 513 bit kShotOwnVehicle; the galaxy-map crash guard, Hammerhead fall and lava, research). v0.21.1 (ME2): unchanged (a copy takes a weapon at once and attached: SetWeaponImmediately). v0.21.0 (ME2): unchanged (the shared version line 0.21 and the Tier 2 rename: ExtranetCoop_ME2.asi, .ini, .log ...; our copy of the host's Hammerhead holds the host's samples for the whole section). v0.19.184 (ME2): unchanged (a replacement Hammerhead spawns beside our own pawn). v0.19.183 (ME2): unchanged (no damage report for our vehicle's driver; a spawned Hammerhead set where it was asked for). 513 (ME2 v0.19.182, shared Port meaning): ShotFiredPacket.shots bit 7 kShotOwnVehicle (the shots are the sender's own vehicle's; replayed on the receiver's copy of it). (512 =) v0.19.181 (ME2): unchanged (a client keeps a copy of another client's own Hammerhead from the host's relayed samples; a destroyed copy no longer reads live; the host in its vehicle isn't "dead" for damage reports; inject transform flags=). 512 (ME2 v0.19.180): OwnVehicleState (0x68, H -> C: the host's copy of a client's own vehicle, its health and its destruction; the host decides). (511 =) v0.19.179 (ME2): unchanged (a planet's features read past 64; the host logs the planet its map shows; the section's end removes our Hammerhead once we're out). v0.19.178 (ME2, not released, in v0.19.179): unchanged (a copy in cover walks, is stationary and faces its action's direction). 511 (ME2 v0.19.177, shared Port meaning): MovementFlags::OwnVehicle (bit 14: the transform is the sender's own vehicle, for the host's copy of it; PortGame::RemoteVehicleSupport). (510 = ME2 v0.19.176): GalaxyActionOp ProbeHit / Deplete (a client pilot's probe hits and the minerals they took, applied to the host's planet). (509 = ME2 v0.19.175, shared Port meaning): PawnTransformPacket.movementFlags bits 10-13 = the sender's cover action (MovementFlags::CoverActionShift/Mask; other players' cover, lean and pop-up, DECISIONS dd130618; ME1 shares 509 when it sends them). (508 = v0.19.174 (ME2): unchanged (a revived pawn gets its Engine Pawn.Health back, which Vehicle.DriverEnter needs; refused Hammerhead entries log CanEnterVehicle's inputs). v0.19.173 (ME2): unchanged (a stale Pawn.DrivenVehicle cleared before our pawn enters our Hammerhead). v0.19.172 (ME2): unchanged (the get-up ends a pawn's ragdoll itself; a vehicle's weapon is never given to a pawn copy). v0.19.171 (ME2): unchanged (a get-up of the pawn we still hold runs its possess and mode-7 step too). v0.19.170 (ME2): unchanged (the get-up clears the dead pawn's bTearOff, which made every Possess unpossess it in ClientRestart). v0.19.169 (ME2): unchanged (the get-up clears a PlayerReplicationInfo.bOnlySpectator the death left; logged). v0.19.168 (ME2): unchanged (a resurrected pawn leaves Pawn.Dying: life span off, GotoState Auto, a stale controller field cleared). v0.19.167 (ME2): unchanged (a failed Possess puts the PlayerController back on its pawn, shared EngineBridge; a downed henchman revived the game's way, possessed once up). v0.19.166 (ME2): unchanged (a client whose possessed squadmate dies gets the host's Shepard copy at once: the client crashed with no pawn, QA 001239). v0.19.165 (ME2): unchanged (after getting up our PC possesses the pawn again, in the Hammerhead beside the host's vehicle; a replacement places the driver beside the host's copy at once; probe selfdie through Died). v0.19.164 (ME2): unchanged (a client whose own pawn dies on its screen gets up beside the host's Shepard after 4 s, the game-over GUI mode off; probe selfdie). v0.19.163 (ME2): unchanged (our own Hammerhead replaced by leaving it first and removing it once we're out; the driver can't be damaged by our world in the section). v0.19.162 (ME2): unchanged (our own Hammerhead isn't damaged by our world and is replaced after a fall; the client's game-over skip catches SpawnGameOverGUI; a vehicle's credits are its driver's; probe hammer killown). v0.19.161 (ME2): unchanged (a Hammerhead for each player, stage 1: a client drives its own beside the host's, a new one after it's destroyed; shared PortGame::HostVehicleCopy, no story banner while we drive our own). v0.19.160 (ME2): unchanged (a vehicle made for us, probe hammer spawn, doesn't mirror the host's Shepard; shared PortGame::IsOwnVehicle). v0.19.159 (ME2): unchanged (a client pilot's probes, mineral finds and depot purchases sent as GalaxyAction Resource/Buy, applied to the host's counts). v0.19.158 (ME2): unchanged (probe hammer spawn: the level's own Hammerhead owns the spawn, the host crashed in the PC's level; probe galaxy scan|launch; the Extranet Co-op titles; a click on Land repeats the hint). v0.19.157 (ME2): unchanged (a client pilot's confirm key in orbit asks the host to land; the galaxy map's input watched). v0.19.156 (ME2): unchanged (a client pilot's landing is stopped on its own game and asked of the host). v0.19.155 (ME2): unchanged (probe galaxy landblock also switches off the PlanetLanding events' outputs). v0.19.154 (ME2): unchanged (probe galaxy landblock). v0.19.153 (ME2): unchanged (a client pilot repeats its map state every second; the host frees the helm 3 s after its map is off or after 8 s of silence). v0.19.152 (ME2): Helm (0x65), GalaxyState from clients, GalaxyAction / GalaxyActionResult (0x66/0x67) (the shared galaxy-map helm); probe galaxy objects names planets by string ref, galaxy orbit off. (507 = v0.19.151 (ME2): unchanged (the Use key follows the game's PC_Action bind; probe galaxy objects names planets). v0.19.150 (ME2): unchanged (probe galaxy objects|orbit). v0.19.149 (ME2): unchanged (probe galaxy watch|give; carries cooptest hub galaxylocal). v0.19.148 (ME2): unchanged (the scan line names the planet; probe setting galaxyView). v0.19.147 (ME2): GalaxyStatePacket.active kGalaxyFlying/Orbiting/Scanning and the names (the clients' galaxy-map box says where the host is; 506 is ME1's). (505 = v0.19.146 (ME2): unchanged (the squad menu shows the game's own weapon names; the replay log names its aim point; probe loot by name). v0.19.145 (ME2): unchanged (heavy weapons: a new party heavy weapon or the Gear tab's choice is swapped in; heavy ammo a client took is not given to the host's Shepard; heavy shots replay as effects). v0.19.144 (ME2): unchanged (a re-claimed squadmate's weapon is sent again; the heavy weapon is given back with an instant switch). v0.19.143 (ME2): unchanged (a heavy weapon we gave is taken back once no player plays that pawn). v0.19.142 (ME2): unchanged (damage report lines carry the reports since the last line; lethal reports always logged). v0.19.141 (ME2): unchanged (probe heavy watch: projectiles and heavy weapon states, research). v0.19.140 (ME2): unchanged (heavy-weapon shots are not replayed on copies; the swap key takes a squadmate's next weapon). v0.19.139 (ME2): unchanged (a client's squadmate carries the party's heavy weapon in missions; other copies are given the heavy weapon its player switches to). v0.19.138 (ME2): unchanged (probe heavy: heavy weapons on the pawn we play, research). v0.19.137 (ME2): unchanged (a host op fed here by our own still-playing matinee waits for it, the arrival's part2 Toggle_0). v0.19.136 (ME2): unchanged (held trigger events run with the pawn that was held, not dropped when no squadmate is possessed). v0.19.135 (ME2): unchanged (held stream-trigger events run after 30 s at most; kept levels logged on change). v0.19.134 (ME2): unchanged (our copy of the host's ended conversation ended, no re-possess while it runs; a client's hit that moves nothing on its copy reported by its damage where the game registers hitDamage, ME1). v0.19.133 (ME2): unchanged (our pawn's stream-trigger touches held back while a scene's level is kept). v0.19.132 (ME2): unchanged (a level kept for a scene stays kept 10 s after). v0.19.131 (ME2): unchanged (a client also keeps the level of its own playing cutscene or movie). v0.19.130 (ME2): unchanged (a client keeps the level of a host scene still due or playing there). v0.19.129 (ME2): unchanged (O1: a host op in a sequence nothing ticks any more is ticked by the client until it has run). v0.19.128 (ME2): unchanged (probe cooptest seqchain, O1). v0.19.127 (ME2): unchanged (O1: the movie watch logs the sequence chain in any game mode, at 1, 3, 10 and 30 s). v0.19.126 (ME2): unchanged (O1: the stuck movie's sequence chain logged; a fake's pet tamed on clients only). v0.19.125 (ME2): unchanged (O6: the host's drone casts replayed on clients, whose fake drone is matched to the host's; real force casts with the AI off). v0.19.124 (ME2): unchanged (O2: puppets give their SFXModule_Locomotion the move, the hub slide). v0.19.123 (ME2): unchanged (probe castfx real force: a host cast in a session sent to clients, O6 research). v0.19.122 (ME2): unchanged (probe native: the exe image and vtable slots, research O1/O2). v0.19.121 (ME2): KismetOpResult (0x62) in the ports: random picks follow the host in missions (census C; ME1 shares 505). (504 = v0.19.120 (ME2): unchanged (a host spawner started on a client only for a run-once gate whose plot bool is set there, user decision 8 Nov; fewer false op-net lines). v0.19.119 (ME2): OpNetDigest (0x63) in the ports, the op net (census #4; ME1 shares 504). (503 = v0.19.118 (ME2): WorldStreamStates (0x60) in the ports: the host's streaming state names on clients (census N1; ME1 shares 503). (502 = v0.19.117 (ME2): unchanged (squad menu power pictures; the drone of a fake cast switched off). v0.19.116 (ME2): unchanged (probe pets: drones on each copy, research). v0.19.115 (ME2): unchanged (a client hit on the host gets the damage indicator and camera shake). v0.19.114 (ME2): unchanged (probe hammer: the Hammerhead on each copy, research). v0.19.113 (ME2): unchanged (squad menu at the launch, fast-turn jitter, a client health bar). v0.19.112 (ME2): unchanged (an outfit change back to the own level restores the saved look). v0.19.111 (ME2): unchanged (a squad menu request that cannot be sent says why). v0.19.110 (ME2): unchanged (an outfit change shown at once on every copy; OutfitResult kMenuResultShown as ME3). v0.19.109 (ME2): unchanged (outfitlive reads the materials back). v0.19.108 (ME2): unchanged (outfitlive logs material names). v0.19.107 (ME2): unchanged (weapon lockers off for clients: the Squad menu only). v0.19.106 (ME2): unchanged (probe outfitlive: an outfit shown at once, research). v0.19.105 (ME2): unchanged (puppetmode 64: the controller moves it with its AI on). v0.19.104 (ME2): unchanged (puppetmode 32 whenever its player moves). v0.19.103 (ME2): unchanged (puppetmode 32: the controller moves the puppet). v0.19.102 (ME2): unchanged (puppets move as a walking pawn: input acceleration, fMoveMag 1, desired rotation). v0.19.101 (ME2): unchanged (probe fielddiff). v0.19.100 (ME2): unchanged (probe puppetmode: ways to keep a puppet's velocity). v0.19.99 (ME2): unchanged (a puppet's velocity from its movement when none is given, as ME1). v0.19.98 (ME2): unchanged (puppets walk: m_fDesiredMaxSpeed; no restore onto a spot whose floor is gone). v0.19.97 (ME2): unchanged (a played hub squadmate leaves its station's gesture mode; the kept spot after a host scene logged). v0.19.96 (ME2): unchanged (probe animwatch). v0.19.95 (ME2): unchanged (a hub squadmate borrowed for the host's talk goes back to its own station on the host first). v0.19.94 (ME2): unchanged (a co-op hit restarts the enemy's shield regen delay; friendly hub people no longer keep rooms shown). v0.19.93 (ME2): unchanged (a host cutscene waits while our own chain is mid-scene). v0.19.92 (ME2): unchanged (back to v0.19.89's host cutscene and movie starts; the sub-sequence start and the movie wait are off). v0.19.91 (ME2): unchanged (a host movie waits for our own chain: 4 s and while a cutscene of ours plays). v0.19.90 (ME2): unchanged (a host cutscene in an idle sub-sequence starts through that sequence's input; no story banner over a movie). v0.19.89 (ME2): unchanged (the stuck movie's sequence: its active ops named; a started host matinee's sub-sequence state). v0.19.88 (ME2): unchanged (a host movie that did not run on a client: its sequence's op lists logged). v0.19.87 (ME2): unchanged (a host movie that did not run on a client: every live copy of its op logged and started). v0.19.86 (ME2): unchanged (a client checks each host movie it starts at 1 s and 3 s, started again once if it neither ran nor runs). v0.19.85 (ME2): unchanged (movie ops reach the host's send: OnOpActivated and the count fallback). v0.19.84 (ME2): unchanged (the host's Bink movies (BioSeqAct_MovieBink) started on clients). v0.19.83 (ME2): unchanged (after a host scene, our own copy of a cutscene still playing keeps the camera; host-scene lines every 5 s). v0.19.82 (ME2): unchanged (ME3 v0.18.22 S6, v0.18.24 O1, v0.18.25 e16 back-ports: a matinee's group actors re-sent 1 s and 3 s in, clients show the ones the host shows, starts de-duplicated per input). v0.19.81 (ME2): 502: DialogueState carries 16 replies, 16-bit vote mask (ME3 v0.18.x shared change). (501 = v0.19.80 (ME2): unchanged (ME3 v0.18.28 A2 back-port: looping matinees let go of a pawn a player plays, on the host and the client; probe cooptest loops). v0.19.79 (ME2): unchanged (carries ME1 v0.20.51's shared Port changes: a won vote played at once with SkipNode as ME3, late host picks dropped after a give-back, BIOG_UIWorld events kept local, a wheeled conversation never ambient, a fresh host save after a dropped load). v0.19.78 (ME2): unchanged (carries ME1 v0.20.49's shared squad menu change: group labels, the Mods tab where a game has mods; ME2 has none). v0.19.77 (ME2): unchanged (no QueueReply on a wheel position without a reply: the `reply` probe crashed the host on an NPC line; probe `face` gives the pawn's distance). v0.19.76 (ME2): unchanged (a group's original DLC/mod weapon goes back by its loaded class or by the record alone). v0.19.75 (ME2, not released, in v0.19.76): unchanged (a copy's reaction checked against the class list, CustomActions are made on first use; probe `cooptest stream` refused at the main menu and for levels the world doesn't list). v0.19.74 (ME2): unchanged (the Gear tab keeps offering each group's original weapon; a loadout change outside a mission isn't equipped). v0.19.73 (ME2): unchanged (ME3 back-port: host enemies' hit reactions on the clients' copies, ME3's EnemyReaction with the AI's custom action). v0.19.72 (ME2): unchanged (the squad menu's Gear tab picks the loadout; ME3's LoadoutRequest/State, already in the protocol). v0.19.71 (ME2): unchanged (the squad menu's Outfits tab; ME3's OutfitRequest/Result, already in the protocol). v0.19.70 (ME2): unchanged (the co-op squad menu is a window of its own, opened with K, with Abilities and Gear tabs; the key had opened an undrawn menu that took the game's input). v0.19.69 (ME2): unchanged (ME3 back-port: a client 3 or more of the host's conversation lines behind skips ahead). v0.19.68 (ME2): unchanged (ME3 back-ports: the Normandy briefings and debriefs go to every player, a client's own game over is skipped). v0.19.67 (ME2): unchanged (ME3 back-ports: the host's Shepard copy no longer fires on a client's fire input, a played squadmate left interpolating by a scene walks again, the client's camera checked after each host scene). v0.19.66 (ME2): unchanged (no wire change; the host refuses a store upgrade the party owns). v0.19.65 (ME2): unchanged (no wire change; the host finds a client's store upgrade by its 4-deep path). v0.19.64 (ME2): unchanged (no wire change; store upgrades bought through SFXSeqAct_AwardResource sent to the host). v0.19.63 (ME2): unchanged (no wire change; probe `store yes|no` waits for the box). v0.19.62 (ME2): unchanged (no wire change; store buys seen by the op's ActivateCount). v0.19.61 (ME2): unchanged (no wire change; probe `store yes|no`). v0.19.60 (ME2): unchanged (no wire change; store buy diagnostics). v0.19.59 (ME2): unchanged (no wire change; the played squadmate's level kept from inside BioTriggerStream touches, probe `store`). v0.19.58 (ME2): unchanged (no wire change; store credits shared through ME3's PurchaseRequest/Result, itemType 0xE2). v0.19.57 (ME2): unchanged (no wire change; the level of the squadmate we play kept loaded). v0.19.56 (ME2): unchanged (no wire change; our own cast's animation steps played by hand). v0.19.55 (ME2): unchanged (no wire change; our own cast's state logged, a stuck cast released). v0.19.54 (ME2): unchanged (no wire change; our own cast's look through the AI's cast path). v0.19.53 (ME2): unchanged (no wire change; fixes from the 3 Nov people session: the look of our own casts, targetless fakes aimed, buff shells, only door opens sent, a late squad screen confirmed). v0.19.52 (ME2): unchanged (no wire change; probe `face nearest` takes the last goto's target). v0.19.51 (ME2): unchanged (no wire change; probe `face` aims from the camera at the chest). v0.19.50 (ME2): unchanged (no wire change; probe `face`, AI in no state left alone). v0.19.49 (ME2): unchanged (no wire change; AI we turned off is switched off again when it leaves Disabled). v0.19.48 (ME2): unchanged (no wire change; probe lines take several commands split by ` ;; `). v0.19.47 (ME2): unchanged (no wire change; the host drops damage reports after its game over, probe `invulnerable`). v0.19.46 (ME2): unchanged (no wire change; a self-buff fake keeps damage reports). v0.19.45 (ME2): unchanged (no wire change; no damage report for a drop a fake cast made). v0.19.44 (ME2): unchanged (no wire change; the `cast` probe applies the order again after the explore state). v0.19.43 (ME2): unchanged (no wire change; the `cast` probe applies the order as the hotkeys do). v0.19.42 (ME2): unchanged (no wire change; the host's Shepard's copy gets its own disabled AI for the host's casts). v0.19.41 (ME2): unchanged (no wire change; a copy that can't play a host cast names its controller). v0.19.40 (ME2): unchanged (no wire change; a downed copy takes the host's floor of 1, `cooptest use` takes any actor). v0.19.39 (ME2): unchanged (no wire change; the host logs its own personal uses). v0.19.38 (ME2): unchanged (no wire change; a client logs what its own personal use ran). v0.19.37 (ME2): unchanged (no wire change; `cooptest regen down` zeroes the shields first). v0.19.36 (ME2): unchanged (no wire change; points of interest the reader's own in missions and hubs with the squad out). v0.19.35 (ME2): unchanged (no wire change; probe `cooptest regen down`). v0.19.34 (ME2): unchanged (no wire change; built on b4cc4d2's FindName fix, 833d0f7 had skipped name entries). v0.19.33 (ME2): unchanged (no wire change; ME2 game over through SFXGame.SignalEndGame, no regen while down). v0.19.32 (ME2): unchanged (no wire change; the wheel probe's hold kept while open, the hub label). v0.19.31 (ME2): unchanged (no wire change; wheel probes open/squad). v0.19.30 (ME2): unchanged (no wire change; hub points of interest local). v0.19.29 (ME2): unchanged (no wire change; the squad player pawn held while the wheel is open). v0.19.28 (ME2): unchanged (no wire change; wheel setup variants, logged). v0.19.27 (ME2): unchanged (no wire change; the wheel setup without our old Shepard's controller). v0.19.26 (ME2): unchanged (no wire change; the wheel by squad order, the wheel order's own target). v0.19.25 (ME2): unchanged (no wire change; the game's power wheel and keys 1-8 send power requests). v0.19.24 (ME2): unchanged (no wire change; fight rooms kept loaded on the host). v0.19.23 (ME2): unchanged (no wire change; hub squadmates of hidden rooms, door closes near us, stores local). v0.19.22 (ME2): unchanged (no wire change; enemies kept on clients, hidden rooms shown on the host, respawn-factory ids). v0.19.21 (ME2): unchanged (no wire change; a hub squadmate isn't re-added to the squad at the hand-back). v0.19.20 (ME2): unchanged (no wire change; hub request names, the refusal reason). v0.19.19 (ME2): unchanged (no wire change; the squad screen launch, the hub press ranking). v0.19.18 (ME2): unchanged (no wire change; the streaming level by its own name, a client copy takes the host's points). v0.19.17 (ME2): unchanged (no wire change; probes and the regen hold). v0.19.16 (ME2): unchanged (no wire change; ME2 now sends and plays ME3's PowerCastFx). v0.19.15: unchanged (no wire change; hub-use sorting and `cooptest hub ... hold`). v0.19.14: unchanged (no wire change; the co-op squad menu uses SquadRankRequest/Result and CompanionWeapon). v0.19.13: unchanged (no wire change; the ports now send ME3's IntroState/IntroReady for the squad selection hold). v0.19.12: unchanged (no wire change; the ports now use ME3's PickupRequest/PickupTaken (kind Treasure), KismetUseRequest kUseFlagHub and HubUseResult). v0.19.11: unchanged (no wire change; the ports now fill CutsceneStateSync's camera and kCinematicHostBlackScreen). 501 = v0.19.10: CompanionWeapon also host -> clients (the host's Shepard's weapon and the players' relayed, as ME3 438). 500 = v0.19.0: the ME1/ME2 core co-op loop (src/Game/Port); v0.19.1-v0.19.8: unchanged (v0.19.6: ME3's dropped StoryBorrowTime was never sent by the ports; v0.19.7: the shared pop-up renderer; v0.19.8: no wire change; v0.19.9: no wire change, the ports now send and read ME3's HostMenuState incl. CantSaveHere)
static_assert(CoopVersionOnLine(ME3LE_COOP_VERSION_STRING, ME_COOP_VERSION_LINE),
              "ME2's version must be on the shared line (ME_COOP_VERSION_LINE.<bugfix>)");
#endif

enum class PacketType : uint8_t {
    // 0x00 - 0x0F: Connection & Lobby (CH_LOBBY)
    Ping = 0x00,
    Pong = 0x01,
    HandshakeRequest = 0x02,        // C -> H
    HandshakeResponse = 0x03,       // H -> C
    SquadRosterQuery = 0x04,        // C -> H
    SquadRosterResponse = 0x05,     // H -> C
    SelectSquadmateRequest = 0x06,  // C -> H
    SelectSquadmateResponse = 0x07, // H -> C
    SaveStateRequest = 0x08,        // C -> H
    SaveStateResponse = 0x09,       // H -> C (header + file bytes)
    HostSaveChanged = 0x0A,         // H -> C (host loaded or wrote a different save)
    ChatMessage = 0x0B,             // C -> H, H -> C (protocol 414: overlay text chat, host relays)
    LogRequest = 0x0C,              // C -> H (protocol 416: send me the tail of your ME3LECoop.log)
    LogResponse = 0x0D,             // H -> C (protocol 416: header + log bytes, at most 2 MB)

    // 0x10 - 0x1F: Players (CH_TRANSFORM / CH_COMBAT)
    PawnTransformSync = 0x10,       // C -> H (own slot only), H -> C (any slot)
    PlayerVitalsSync = 0x11,        // H -> C
    CompanionWeapon = 0x12,         // C -> H (protocol 403: the weapon our companion holds)
    ReviveRequest = 0x13,           // C -> H (protocol 408: revive the downed host)
    ConnectionStats = 0x14,         // H -> C (protocol 415: every player's ping, loss and packet rates)
    SyncGrab = 0x15,                // H -> C (protocol 420: your squadmate is in an enemy grab / sync kill)
    SquadUpgradeRequest = 0x16,     // C -> H (protocol 420: level up my squadmate)
    SquadUpgradeResult = 0x17,      // H -> C (protocol 420: done / refused, points left)
    SquadRankRequest = 0x18,        // C -> H (protocol 422: buy one rank of a power, with an evolution from rank 4)
    SquadRankResult = 0x19,         // H -> C (protocol 422: bought / refused)
    StoryBorrow = 0x1A,             // H -> C (protocol 426: the story needs a player's squadmate / gives it back)
    LoadoutRequest = 0x1B,          // C -> H (protocol 426: put this weapon in my squadmate's loadout / send me its loadout)
    LoadoutState = 0x1C,            // H -> C (protocol 426: my squadmate's loadout, the weapons the host owns, the last result)
    IntroState = 0x1D,              // H -> C (protocol 427: the host is at squad selection / confirmed its squad / backed out)
    IntroReady = 0x1E,              // C -> H (protocol 427: how far we are towards the host's squad screen)
    StoryTakeBack = 0x1F,           // C -> H (protocol 428: give my lent squadmate back now)

    // 0x20 - 0x2F: Combat (CH_COMBAT)
    WeaponFireState = 0x20,         // C -> H, H -> C (relay)
    ShotFired = 0x21,               // C -> H, H -> C (protocol 417: n shots + hit location, cosmetic replay)
    MeleeAction = 0x22,             // C -> H (protocol 420: our squadmate started a melee; the host plays it)
    PowerCastRequest = 0x23,        // C -> H
    DamageReport = 0x24,            // C -> H
    PowerListSync = 0x27,           // H -> C
    PowerCastResult = 0x28,         // H -> C
    PingMarker = 0x29,              // C -> H, H -> C (protocol 414: marked spot/actor, host relays)
    PowerComboFx = 0x2A,            // H -> C (protocol 420: a power combo detonated on the host; replay it)
    PowerCastFx = 0x2B,             // H -> C (protocol 434: a power cast started on the host; play it on the copy)

    // 0x30 - 0x3F: Host-authoritative world actors (CH_TRANSFORM)
    EnemySnapshotSync = 0x30,       // H -> C (header + entries)
    ExtraEnemy = 0x31,              // H -> C (protocol 420: the host added an enemy; make a stand-in)
    EnemyInfoRequest = 0x32,        // C -> H (protocol 428: what are these enemies of yours? we have no match)
    EnemyInfo = 0x33,               // H -> C (protocol 428: one enemy's class, archetype and spawner)
    EnemyFire = 0x34,               // H -> C (protocol 430: host enemies fired; replayed on their copies)
    FractureHit = 0x35,             // H -> C (protocol 430: a fractured mesh (glass) broke on the host; break it here too); ME3 451: also C -> H
    EnemyReaction = 0x36,           // H -> C (protocol 437: a host enemy started a damage reaction; play it on the copy)

    // 0x40 - 0x4F: World, narrative & streaming (CH_WORLD)
    DialogueStateSync = 0x40,       // H -> C
    CutsceneStateSync = 0x41,       // H -> C
    LevelStreamRequest = 0x42,      // H -> C
    KismetOpStart = 0x43,           // H -> C (protocol 430: a cutscene matinee or conversation op started on the host)
    SubLevelStreamingSync = 0x44,   // H -> C
    DoorStateSync = 0x45,           // H -> C
    KismetEventFired = 0x46,        // H -> C (protocol 403: a host Kismet event fired)
    DialogueChoice = 0x47,          // H -> C (protocol 404: the host picked a reply or an interrupt)
    KismetUseRequest = 0x48,        // C -> H (protocol 407: the client used something; the host fires it)
    PickupRequest = 0x49,           // C -> H (protocol 420: the client used a pickup; the host takes it for the party)
    PickupTaken = 0x4A,             // H -> C (protocol 420: a pickup is gone; disable/remove it here)
    GalaxyState = 0x4B,             // H -> C (protocol 420: the host is on the galaxy map, and where)
    PlotDelta = 0x4C,               // H -> C (protocol 421: plot bools/ints/floats that changed on the host)
    PlotBoolWords = 0x4D,           // H -> C (protocol 421: a run of the host's plot bool words, full resync)
    PlotResyncRequest = 0x4E,       // C -> H (protocol 421: send me your whole plot table)
    DialogueVote = 0x4F,            // C -> H (protocol 422: my vote for a reply on the host's wheel)

    // 0x50 - 0x5F: Shops (CH_WORLD)
    PurchaseRequest = 0x50,         // C -> H (protocol 427: buy this store item for the squad)
    PurchaseResult = 0x51,          // H -> C (protocol 427: bought / refused, the squad's credits)
    KismetOpBind = 0x52,            // H -> C (protocol 431: the actor a host matinee group plays on)
    HubUseResult = 0x53,            // H -> C (protocol 433: what the host did with our hub use: accepted / declined / too far ...)
    HubScene = 0x54,                // H -> C (protocol 433: the host's hub conversation or cutscene started / ended, who watches)
    PickupStore = 0x59,             // H -> C (protocol 435: a used-pickup GUID or a player variable changed on the host)
    WeaponModRequest = 0x55,        // C -> H (protocol 436: mods for a weapon of our squadmate)
    WeaponModResult = 0x56,         // H -> C (protocol 436: done / refused; the client writes the same record)
    OutfitRequest = 0x57,           // C -> H (protocol 436: an outfit for our squadmate)
    OutfitResult = 0x58,            // H -> C (protocol 436: done / refused)
    HostMenuState = 0x5A,           // H -> C (protocol 437: the host is at the main menu / creating a character / in a game)
    // 0x5B was StoryBorrowTime (protocol 437-440; dropped in 441)
    SquadRegenRules = 0x5C,         // H -> C (protocol 437: health regen delay / refill of players' squadmates)
    HitFlash = 0x5D,                // H -> C (protocol 439: our squadmate took a hit whose damage type flashes the screen)
    LearnPowerRequest = 0x5E,       // C -> H (protocol 439: learn / remove an extra power for our squadmate)
    LearnPowerResult = 0x5F,        // H -> C (protocol 439: done / refused, and the host's extra-power rules)

    // 0x60 -
    WorldStreamStates = 0x60,       // H -> C (ME3 protocol 448: the host's BioWorldInfo streaming state names, on / off)
    BodyAnim = 0x61,                // C <-> H (ME3 protocol 449: the animation a co-op player's walk body plays in its own hub scene)
    KismetOpResult = 0x62,          // H -> C (ME3 protocol 455: the outputs a host check / random pick fired)
    OpNetDigest = 0x63,             // C <-> H (ME3 protocol 456: Kismet op run counts since the last digest; diagnostic only)
    MakoGunner = 0x64,              // C <-> H (ME1 protocol 506: the Mako gunner seat: a client's seat wish, aim and fire; the seat state)
    Helm = 0x65,                    // C <-> H (ME3 458, ME1/ME2 508: the galaxy map's helm, one pilot at a time; a client's wish, the host's state)
    GalaxyAction = 0x66,            // C -> H (ME3 458, ME1/ME2 508: what a client pilot does at its own map that the host decides or pays)
    GalaxyActionResult = 0x67,      // H -> C (the host's answer to a GalaxyAction)
    OwnVehicleState = 0x68,         // H -> C (ME2 512: the host's copy of that client's own vehicle: health, destroyed)
    ShepardLook = 0x69,             // H -> C (ME1 511: the host's Shepard's armour and helmet)
    GalaxyNotice = 0x6A,            // H -> C (ME1/ME2 515: a galaxy-map message the host's game showed, e.g. a survey's result)
    EnemyCastFx = 0x6B,             // H -> C (ME1/ME2 516: a host enemy's power, e.g. a turret's shot, played on the clients' copies)
    HostMissionFailed = 0x6D,       // H -> C (ME2 519: the host's game is on its mission-failed screen / left it)
    KismetOpSeek = 0x6E,            // H -> C (ME1 521: where a host matinee is now, for a player whose copy of it starts late)
    Grenade = 0x6F,                 // C <-> H (ME1 524: the host's grenades on every screen; a client's throw)
    StateDigest = 0x6C,             // C <-> H (ME3 460, the ports when they send it: tracked actors' state for the cross-screen diff; diagnostic only)
};

enum class SquadmateID : uint8_t {
    None = 0,
    Garrus,
    Liara,
    James,
    EDI,
    Javik,
    Ashley,
    Kaidan,
    Tali,
    Anderson        // protocol 423: temporary squadmate (Earth prologue); only offered while his pawn is in the world
};
constexpr int kSquadmateCount = 9;

namespace MovementFlags {
    constexpr uint16_t InCover       = 1 << 0;
    constexpr uint16_t Crouched      = 1 << 1;
    constexpr uint16_t Sprinting     = 1 << 2;
    constexpr uint16_t CombatRolling = 1 << 3;
    constexpr uint16_t Aiming        = 1 << 4;
    constexpr uint16_t Firing        = 1 << 5;
    constexpr uint16_t Downed        = 1 << 6;
    constexpr uint16_t Dead          = 1 << 7;
    constexpr uint16_t Reloading     = 1 << 8;   // protocol 418: BioPawn custom action 9 (reload) running
    constexpr uint16_t Traversing    = 1 << 9;   // ME3 protocol 446 (v0.18.24, S11.1): a climb, mantle, jump or ladder runs
    // protocol 509 (ME2 v0.19.175; ME1 and ME2 agreed 13 Nov): bits 10-13 carry the sender's own ECoverAction (its game's raw value)
    constexpr int      CoverActionShift = 10;
    constexpr uint16_t CoverActionMask  = 0xF << CoverActionShift;
    constexpr uint16_t OwnVehicle    = 1 << 14;   // protocol 511 (ME2 v0.19.177): the transform is the sender's own vehicle (no pawn flags)
    constexpr uint16_t HostVehicle   = 1 << 15;   // ME2 protocol 518 (v0.21.74): the host's transform is the vehicle it drives, not its Shepard
}

// Player slots: 0 = host (Shepard), 1 = Player 2, 2 = Player 3.
constexpr uint8_t kMaxPlayers = 3;
constexpr uint8_t kMaxClients = 2;

// ---------------------------------------------------------------------------
// Lobby
// ---------------------------------------------------------------------------
struct PingPacket {
    PacketType type = PacketType::Ping;
    uint32_t timeMs = 0;
};

// Protocol 411: installed DLC folders (InstallInfo.hpp), sorted by name. Mods carry a CRC32 of
// their PCConsoleTOC.bin; official folders send 0.
struct DlcEntryWire {
    char name[40] = {0};
    uint32_t tocCrc = 0;
};
constexpr int kMaxDlcEntries = 64;

struct HandshakeRequestPacket {
    PacketType type = PacketType::HandshakeRequest;
    uint32_t protocolVersion = ME3LE_COOP_PROTOCOL_VERSION;
    char versionString[16] = ME3LE_COOP_VERSION_STRING;
    char playerName[32] = {0};
    uint64_t passwordHash = 0;     // HashSessionPassword(), 0 if none
    // --- protocol 411 ---
    uint8_t dlcCount = 0;
    uint8_t dlcTruncated = 0;      // more folders than kMaxDlcEntries
    DlcEntryWire dlc[kMaxDlcEntries] = {};
    // --- protocol 429 (v0.16.0, ME1/ME2 port) --- the game this build is for (GameInfo::kGameId: 1, 2 or 3).
    uint8_t gameId = GameInfo::kGameId;
};
// Every handshake before protocol 411 ended at passwordHash, and 411-428 at dlc[]. PacketRules accepts both
// sizes too, so an older client still gets a "Version mismatch" reason instead of being dropped as malformed.
constexpr size_t kHandshakeRequestV1Size = 1 + 4 + 16 + 32 + 8;
constexpr size_t kHandshakeRequestV2Size = kHandshakeRequestV1Size + 2 + kMaxDlcEntries * sizeof(DlcEntryWire);

struct HandshakeResponsePacket {
    PacketType type = PacketType::HandshakeResponse;
    uint8_t accepted = 0;
    uint8_t assignedPlayerIndex = 0;   // 1 or 2
    uint32_t serverProtocolVersion = ME3LE_COOP_PROTOCOL_VERSION;
    char serverVersionString[16] = ME3LE_COOP_VERSION_STRING;
    char rejectionReason[64] = {0};
    char currentMissionMap[64] = {0};
    char saveCareerFolder[64] = {0};
    char saveFileName[64] = {0};
    uint32_t saveFileSizeBytes = 0;
    uint32_t saveFileAgeSeconds = 0;   // how old the host's save is (warn if stale)
    // --- protocol 411 --- DLC/mod differences (InstallInfo DlcDiff::Describe): the detail of a
    // DLC rejection, or the mod warning both overlays show when the host accepts anyway.
    char warning[160] = {0};
};

struct SaveStateRequestPacket {
    PacketType type = PacketType::SaveStateRequest;
};

// Followed immediately by totalSizeBytes of file data.
struct SaveStateHeaderPacket {
    PacketType type = PacketType::SaveStateResponse;
    uint32_t totalSizeBytes = 0;
    uint32_t crc32 = 0;
    char careerFolder[64] = {0};
    char saveFileName[64] = {0};
};

namespace SaveChangeKind {
    constexpr uint8_t Loaded = 1;   // host loaded a save (the file is not freshly written)
    constexpr uint8_t Saved  = 2;   // host just wrote this save
}

// Sent when SFXEngine.CurrentSaveGame changes on the host after the session started (a load), or
// (v0.4.3) when the host writes a save file (new slot, overwrite, autosave).
// Clients compare size + CRC with their own copy before fetching it with SaveStateRequest.
struct HostSaveChangedPacket {
    PacketType type = PacketType::HostSaveChanged;
    uint8_t kind = 0;                  // SaveChangeKind
    char careerFolder[64] = {0};
    char saveFileName[64] = {0};
    uint32_t sizeBytes = 0;
    uint32_t crc32 = 0;
    uint32_t ageSeconds = 0;
};

struct SquadRosterQueryPacket {
    PacketType type = PacketType::SquadRosterQuery;
};

struct SquadRosterResponsePacket {
    PacketType type = PacketType::SquadRosterResponse;
    uint8_t inMission = 0;
    uint8_t availableSquadCount = 0;
    SquadmateID availableSquad[8] = {};
    SquadmateID claimedByPlayer[kMaxPlayers] = {};   // [0]=Host, [1]=Player 2, [2]=Player 3
    uint8_t slotConnected[kMaxPlayers] = {};
    char currentMissionMap[64] = {0};
    uint8_t hostDifficulty = 0xFF;    // protocol 410: SFXDifficultyHandler.CurrentDifficulty 0-4, 0xFF unknown
    char playerNames[kMaxPlayers][32] = {};   // protocol 413: [0] = host; empty = no player
    // protocol 419 (v0.7.0 item 21): the host is in a special section, by EGameModes: 1 Vehicle (turrets),
    // 2 Atlas, 6 InjuredShepard, 19 IllusiveManConflict; 0 = normal play. Clients watch the host meanwhile.
    uint8_t hostSpecialMode = 0;
};

// The host derives the requesting slot from the connection; there is no playerIndex field.
struct SelectSquadmateRequestPacket {
    PacketType type = PacketType::SelectSquadmateRequest;
    SquadmateID requestedSquadmate = SquadmateID::None;   // None = release
};

struct SelectSquadmateResponsePacket {
    PacketType type = PacketType::SelectSquadmateResponse;
    uint8_t playerIndex = 0;
    SquadmateID assignedSquadmate = SquadmateID::None;
    uint8_t success = 0;
    char reason[48] = {0};
};

// ---------------------------------------------------------------------------
// Players
// ---------------------------------------------------------------------------
struct PawnTransformPacket {
    PacketType type = PacketType::PawnTransformSync;
    uint8_t playerIndex = 0;           // host overwrites with the sender's real slot
    uint32_t sequence = 0;             // monotonically increasing per sender & slot
    uint32_t senderTimeMs = 0;         // sender clock, used for interpolation spacing
    float posX = 0, posY = 0, posZ = 0;
    float velX = 0, velY = 0, velZ = 0;
    int32_t pitch = 0, yaw = 0, roll = 0;
    int32_t aimPitch = 0, aimYaw = 0;  // controller (camera) rotation
    uint16_t movementFlags = 0;
};

struct PlayerVitalsEntry {
    uint8_t playerIndex = 0;
    uint8_t downed = 0;                // 1 down; 2 (ME1 529) down and gets up by itself 15 s after the host began to count (PortSelfUp)
    float health = 0, healthMax = 0;
    float shields = 0, shieldsMax = 0;
};

// Protocol 408. The host's Shepard goes down instead of dying while players are connected; a
// client next to him presses Use (Space) to revive him. The host checks the distance itself.
// Protocol 415 (v0.6.0, roadmap stage 1 item 12). The host measures every link and sends the table
// to everyone about once a second. Slot 0 is the host itself (no ping; its snapshot send rate).
struct ConnectionStatsEntry {
    uint8_t playerIndex = 0;
    uint16_t rttMs = 0;                // host <-> this player (ENet roundTripTime)
    uint16_t lossPermille = 0;         // packet loss, 0..1000
    uint8_t snapshotsPerSec = 0;       // enemy snapshot chunks the host sends per second
    uint8_t transformsPerSec = 0;      // this player's transforms the host received per second
};
struct ConnectionStatsPacket {
    PacketType type = PacketType::ConnectionStats;
    uint8_t count = 0;
    ConnectionStatsEntry entries[kMaxPlayers] = {};
};

struct ReviveRequestPacket {
    PacketType type = PacketType::ReviveRequest;
    uint8_t playerIndex = 0;           // host overwrites with the sender's slot
    uint8_t targetSlot = 0;            // 0 = the host's Shepard; protocol 421: kReviveEveryone = Unity on everyone who is down
    uint8_t method = 0;                // 1 = medi-gel (Unity). 0 (in person) is refused since v0.8.1 (medi-gel only)
};
constexpr uint8_t kReviveEveryone = 0xFF;   // protocol 421 (v0.9.0 stage 5.1): players revive each other

struct PlayerVitalsPacket {
    PacketType type = PacketType::PlayerVitalsSync;
    uint8_t count = 0;
    PlayerVitalsEntry entries[kMaxPlayers] = {};
    // --- protocol 412 (v0.6.0) ---
    int16_t hostMedigel = -1;          // the squad's medi-gel (host's Shepard inventory), -1 unknown
    uint16_t bleedOutTenths = 0;       // downed host: tenths of a second left before he dies, 0 = no timer
};

// ---------------------------------------------------------------------------
// Combat
// ---------------------------------------------------------------------------
// Protocol 417 (v0.7.0, roadmap stage 2 item 16). The shooter's game counts its own pawn's shots
// (Pawn.ShotCount) and sends them with the latest hit location (Pawn.FlashLocation) at most every
// 50 ms; other games replay them on their puppet through BioPawn.FlashLocationUpdated (muzzle
// flash, sound, tracer, impact effect, recoil animation). Cosmetic only: damage stays with the host.
#define ME_COOP_SHOT_TARGET 1   // C2: ShotFiredPacket names its target (every game since ME3 469)
struct ShotFiredPacket {
    PacketType type = PacketType::ShotFired;
    uint8_t playerIndex = 0;           // host overwrites with the sender's slot
    uint8_t shots = 0;                 // shots since the last packet (1..32); ME2 513: | kShotOwnVehicle
    float hitX = 0, hitY = 0, hitZ = 0;
#if ME_COOP_SHOT_TARGET
    // ME1 528, ME2 522, ME3 469 (C2): who the shot landed at (the host's net id, 0 = nobody) and where on it: hit minus the target's location, whole units.
    // Another screen's copy of a moving target stands elsewhere, so the hit is shown on that copy. hitX/Y/Z stays the place without one
    uint32_t targetNetID = 0;
    int16_t relX = 0, relY = 0, relZ = 0;
#endif
};
constexpr size_t kShotFiredBytes = ME_COOP_SHOT_TARGET ? 25 : 15;
constexpr int kShotRelMax = 300;   // units on each axis; a longer one is not a hit on that target
// ME2 513 (v0.19.182): bit 7 of ShotFiredPacket.shots: the sender's own vehicle fired (PortGame::RemoteVehicleSupport::vehicleFor).
// The packet is packed; shots is 1..32, so the bit was always 0 (ME1 and ME3 never set it). The count is shots & kShotCountMask.
constexpr uint8_t kShotOwnVehicle = 0x80;
constexpr uint8_t kShotCountMask = 0x7F;
static_assert(sizeof(ShotFiredPacket) == kShotFiredBytes && (kShotOwnVehicle & kShotCountMask) == 0 && 32 <= kShotCountMask, "ShotFiredPacket's size; the vehicle bit is free");

struct WeaponFireStatePacket {
    PacketType type = PacketType::WeaponFireState;
    uint8_t playerIndex = 0;   // host overwrites
    uint8_t firing = 0;        // 1 = trigger held, 0 = released
    uint8_t fireMode = 0;
};

struct PowerCastRequestPacket {
    PacketType type = PacketType::PowerCastRequest;
    uint8_t playerIndex = 0;   // host overwrites
    char powerName[48] = {0};  // FName of the power, as listed in PowerListSync
    uint32_t targetNetID = 0;  // 0 = no actor target; use target location
    float targetX = 0, targetY = 0, targetZ = 0;
};

// Protocol 416 (v0.6.0, roadmap stage 1 item 13): a client's log bundle can include the host's log.
// The host decides (setting) and sends at most the last kMaxLogBytes of ME3LECoop.log.
constexpr uint32_t kMaxLogBytes = 2u * 1024u * 1024u;
struct LogRequestPacket {
    PacketType type = PacketType::LogRequest;
};
// Followed immediately by totalSizeBytes of log text.
struct LogResponseHeader {
    PacketType type = PacketType::LogResponse;
    uint32_t totalSizeBytes = 0;
    uint32_t crc32 = 0;
    uint8_t truncated = 0;             // only the tail of a bigger log
    uint8_t refused = 0;               // the host doesn't share its log (no bytes follow)
};

// Protocol 414 (v0.6.0, roadmap stage 1 items 9-10). Both go client -> host -> everyone. The host
// overwrites playerIndex (and senderName) from the connection; clients never set them for others.
constexpr int kChatTextLen = 128;
struct ChatMessagePacket {
    PacketType type = PacketType::ChatMessage;
    uint8_t playerIndex = 0;
    char senderName[32] = {0};         // filled by the host when relaying
    char text[kChatTextLen] = {0};
};

namespace PingKind {
    constexpr uint8_t Point = 0;       // a spot in the world (crosshair trace)
    constexpr uint8_t Enemy = 1;       // a hostile pawn
    constexpr uint8_t Actor = 2;       // something else: a squadmate, a door, a pickup
}
struct PingMarkerPacket {
    PacketType type = PacketType::PingMarker;
    uint8_t playerIndex = 0;
    uint8_t kind = PingKind::Point;
    float x = 0, y = 0, z = 0;         // world position at the time of the ping
    uint32_t targetNetId = 0;          // enemy NetID (CombatSync) when kind == Enemy, else 0
};

struct PowerCastResultPacket {
    PacketType type = PacketType::PowerCastResult;
    uint8_t playerIndex = 0;
    uint8_t success = 0;
    char powerName[48] = {0};
    char reason[48] = {0};
};

constexpr int kMaxPowersListed = 8;
struct PowerListPacket {
    PacketType type = PacketType::PowerListSync;
    uint8_t playerIndex = 0;
    uint8_t count = 0;
    char names[kMaxPowersListed][48] = {};
};

// A client reports damage its own weapons/powers dealt to an enemy in the client's
// local simulation. The host applies it to its authoritative copy.
struct DamageReportPacket {
    PacketType type = PacketType::DamageReport;
    uint8_t playerIndex = 0;   // host overwrites
    uint32_t victimNetID = 0;
    float healthDamage = 0;
    float shieldDamage = 0;
    uint8_t lethal = 0;        // the client's copy hit its 1-HP floor: the host should kill it
};

// ---------------------------------------------------------------------------
// Host-authoritative actors (enemies and every other non-party pawn in a mission)
// ---------------------------------------------------------------------------
namespace EnemyFlags {
    constexpr uint8_t Dead   = 1 << 0;
    constexpr uint8_t Hidden = 1 << 1;
    constexpr uint8_t Ragdoll = 1 << 2;   // protocol 419 (v0.7.0 item 20): PHYS_RigidBody on the host (lifted, knocked down)
    constexpr uint8_t Min1Health = 1 << 3;   // ME1 526 (v0.21.330): the host's game keeps it at 1 health (BioActorBehavior.IsMin1Health); only ME1 sends it
    constexpr uint8_t Hostile = 1 << 4;      // ME1 527 (v0.21.347): hostile to the host's Shepard (BioPawn.IsHostile); ME2 520 (v0.21.247) too
    constexpr uint8_t PlotProtected = 1 << 5; // ME2 521 (v0.21.248): no hit counts on it there (BioActorBehavior.IsPlotProtected); only ME2 sends it
}

struct EnemySnapshotEntry {
    uint32_t netID = 0;        // CombatSync::NetIdOf: spawner key (v0.7.0) or the actor's full path
    float posX = 0, posY = 0, posZ = 0;
    float velX = 0, velY = 0, velZ = 0;
    int32_t yaw = 0;
    float health = 0, healthMax = 0;
    float shields = 0, shieldsMax = 0;
    uint8_t flags = 0;
};

constexpr int kMaxEnemiesPerPacket = 32;

// Protocol 430 (v0.17.0, two-PC session item 10: "nothing attacks the client"): enemies are puppets on clients, so
// their shots were never seen there. The host sends the shots each of its enemies fired since the last snapshot,
// with where they hit; clients replay them on their copy (muzzle flash, tracer, impact). Damage stays the host's.
constexpr int kMaxEnemyFire = 16;
struct EnemyFireEntry {
    uint32_t netID = 0;
    uint8_t shots = 0;
    uint8_t reserved[3] = {};
    float hitX = 0, hitY = 0, hitZ = 0;
};
struct EnemyFirePacket {
    PacketType type = PacketType::EnemyFire;
    uint8_t count = 0;
    uint16_t reserved = 0;
    EnemyFireEntry entries[kMaxEnemyFire];
};

// Followed by `count` EnemySnapshotEntry. A full snapshot may span several chunks;
// chunks with the same `sequence` belong together.
struct EnemySnapshotHeader {
    PacketType type = PacketType::EnemySnapshotSync;
    uint32_t sequence = 0;
    uint32_t hostTimeMs = 0;
    uint8_t chunkIndex = 0;
    uint8_t chunkCount = 0;
    uint8_t count = 0;
};

// ---------------------------------------------------------------------------
// World & narrative
// ---------------------------------------------------------------------------
// v0.11.0 (protocol 424): a handshake rejection starting with this means "your old slot is closed now,
// connect again" (a crashed client rejoining); the client reconnects by itself.
constexpr const char* kRejoinPrefix = "[rejoin] ";
// ME3 v0.18.70 / ME1 v0.20.56 / ME2 v0.19.81 (protocols 450/502): 16 replies (was 6). The host fills replies[] from the start of
// the entry's reply list, so a wheel reply at list position 6+ (ME3: Aria's investigate options) never reached clients.
constexpr int kMaxDialogueReplies = 16;
constexpr int kMaxVoteKeys = 9;        // digit keys 1-9 reach a reply (ME3: its wheel position; the ports: its index + 1)
struct DialogueStatePacket {
    PacketType type = PacketType::DialogueStateSync;
    uint8_t active = 0;                 // 0 = no (non-ambient) conversation
    int32_t conversationResRef = 0;
    int32_t currentEntry = -1;
    uint8_t voteSeconds = 0;            // protocol 424: the host's dialogue voting (0 = off, else its timer); was the unused selectedReply
    uint8_t numReplies = 0;
    char subtitle[256] = {0};           // UTF-8, current spoken line
    char replies[kMaxDialogueReplies][80] = {};
    // Protocol 428 (v0.15.0, 3-player session fix 8: clients voted on wheels the host didn't have): the
    // host's vote is open now (its wheel is up and the timer runs), and which replies are on its wheel.
    uint8_t voteOpen = 0;
    uint16_t voteMask = 0;              // bit i: replies[i] is on the host's wheel (16 bits since protocol 450/502)
    uint8_t voteSecondsLeft = 0;
};

// v0.18.18 (protocol 444, WORKLIST_2026-10-25c N3): inCinematic is 0 (no scene) or 1 | flags; the host's own black screen
// (BioSFHandler_BlackScreen) is up while the scene plays
constexpr uint8_t kCinematicHostBlackScreen = 0x02;
// ME3 protocol 459 (v0.21.19): the host's profile hides the player's helmet in cinematics (SFXPRI.bHideCinematicHelmetPreference)
constexpr uint8_t kCinematicHostHideHelmet = 0x04;
// ME3 protocol 462 (v0.21.158): the host's scene plays but its view is on its own pawn (a movie covers the screen), so its camera
// is no scene camera; a client a second behind keeps its own scene's camera meanwhile
constexpr uint8_t kCinematicHostNoSceneCam = 0x08;
struct CutsceneStateSyncPacket {
    PacketType type = PacketType::CutsceneStateSync;
    uint8_t inCinematic = 0;
    float camX = 0, camY = 0, camZ = 0;
    int32_t pitch = 0, yaw = 0, roll = 0;
    float fov = 70.0f;
};

struct LevelTransitionPacket {
    PacketType type = PacketType::LevelStreamRequest;
    char mapName[64] = {0};
};

struct SubLevelEntry {
    char packageName[48] = {0};
    uint8_t shouldBeLoaded = 0;
    uint8_t shouldBeVisible = 0;
};

// Protocol 402: was 96, which truncated BioP_Nor (127 streaming levels; the squadmate BioH_*_NC
// levels sit at 117-126). `count` is a uint8_t, so 255 is the ceiling (~12.8 KB, reliable channel).
constexpr int kMaxSubLevels = 255;
static_assert(kMaxSubLevels <= 255, "SubLevelStreamingHeader::count is a uint8_t");
// Variable length: header followed by `count` SubLevelEntry. Always the COMPLETE list.
struct SubLevelStreamingHeader {
    PacketType type = PacketType::SubLevelStreamingSync;
    uint8_t count = 0;          // <= kMaxSubLevels
    char mapName[64] = {0};     // host's persistent map; clients only apply it on the same map
};

struct DoorStateEntry {
    uint32_t doorNetID = 0;
    uint8_t state = 0;          // ESFXDoorState
};

constexpr int kMaxDoorsPerPacket = 64;
// Variable length: header followed by `count` DoorStateEntry.
struct DoorStateHeader {
    PacketType type = PacketType::DoorStateSync;
    uint8_t count = 0;
};

// Protocol 403. Stage 3 run 2: the client's copy of a mission never ran the host's scripted
// events (console use, cutscenes, enemy spawners), so its world stalled. The host reports every
// SequenceEvent whose TriggerCount rose; the client activates the same event (same object path,
// both loaded the same level packages) if its own count is behind.
constexpr int kMaxKismetPath = 200;
struct KismetEventPacket {
    PacketType type = PacketType::KismetEventFired;
    uint8_t reserved = 0;
    int32_t triggerCount = 0;          // host's SequenceEvent.TriggerCount after firing
    uint32_t outputMask = 0;           // output links seen firing on the host (bit i = OutputLinks[i]); 0 = unknown
    uint32_t pathHash = 0;             // Fnv1a32(path)
    char path[kMaxKismetPath] = {0};   // full object path, e.g. BioD_X.TheWorld.PersistentLevel.Main_Sequence.SeqEvent_Used_2
    char originator[kMaxKismetPath] = {0};  // path of the actor the event fired on (SequenceEvent.Originator), "" if none; ME3 470: "@<net id>" for an attached copy on an enemy
};

// Protocol 407. Stage 3 run 8: a client using a console started the scene only in its own game.
// The client reports its locally fired Used event; the host fires the same event, and the normal
// KismetEventFired mirroring brings it to everyone (the reporting client's count is already there).
// Protocol 430 (v0.17.0, two-PC session P2.1: a client's Use ran its own Kismet chain before the host's): the client's
// non-personal Used events are off while it controls a squadmate; a Use-key press on the selected target is sent with
// kUseFlagPress (triggerCount is then the client's count, not a fire), and the host's mirrored event runs it here.
constexpr uint8_t kUseFlagAward = 0x02;   // protocol 431 (v0.18.0, P4.1): run only the item awards of this use on the host
constexpr uint8_t kUseFlagPress = 0x01;
// Protocol 433 (v0.18.2, P6, user decisions 2026-10-19 17:45/17:51): a Use press in a hub (Normandy, Citadel) on something
// that changes the story or starts a mission. The host sorts it with its own data, checks that its Shepard is near the
// thing used, asks the host player first, and answers with HubUseResult.
constexpr uint8_t kUseFlagHub = 0x04;
constexpr uint8_t kUseFlagDamage = 0x08;   // ME3 protocol 452 (v0.18.74, QA review O3): a SeqEvent_TakeDamage our own shot fired (Kismet glass)
struct KismetUseRequestPacket {
    PacketType type = PacketType::KismetUseRequest;
    uint8_t flags = 0;                 // protocol 430: kUseFlagPress (was reserved)
    int32_t triggerCount = 0;          // the client's TriggerCount after it fired
    uint32_t outputMask = 0;           // outputs that fired on the client (0 = unknown)
    uint32_t pathHash = 0;
    char path[kMaxKismetPath] = {0};
    char originator[kMaxKismetPath] = {0};
};

// Protocol 430 (v0.17.0, two-PC session P2.3/P2.4: the host's conversation promar_vid_murder_v_d and the vent
// cutscene never ran on the client when their trigger was refused there or was host-only): the host names a cutscene
// matinee (a SeqAct_Interp with a director group) or a StartConversation op the moment it starts; a client starts the
// same op if its own Kismet hasn't within a short delay.
// Protocol 430 (v0.17.0, two-PC session 22:33: the window broke for the host, not the client): fractured meshes break
// from real damage only, and clients' copies get none. The host sends each fracture hit; the client breaks its copy
// at the same spot (BreakOffPartsInRadius), not by faking damage.
// ME3 protocol 454 (v0.18.90): flags kFractureHitPlaceable = an SFXPlaceable (a web, an egg) at path was destroyed (hit = its spot)
constexpr uint8_t kFractureHitPlaceable = 0x01;
struct FractureHitPacket {
    PacketType type = PacketType::FractureHit;
    uint8_t flags = 0;                 // ME3 454: kFractureHitPlaceable
    uint8_t reserved[2] = {};
    uint32_t pathHash = 0;             // Fnv1a32(path)
    float hitX = 0, hitY = 0, hitZ = 0;
    float momX = 0, momY = 0, momZ = 0;
    char path[kMaxKismetPath] = {0};   // the FracturedStaticMeshActor's full path
};

// Matinee: a director cutscene; Conversation: a StartConversation op; Op (protocol 431): a plain matinee that moves or
// shows world actors, SeqAct_Toggle, SeqAct_ToggleHidden, SeqAct_ActorFactory, or an op the host started directly.
enum class KismetOpKind : uint8_t { Matinee = 1, Conversation = 2, Op = 3, SceneAge = 4, EnemyLoop = 5 };   // 4: ME3 protocol 468, reserved = half seconds since that scene began; 5: ME3 470, a looping matinee running on a host enemy, to a joining client
constexpr uint8_t kOpInputUnknown = 0xFF;
struct KismetOpStartPacket {
    PacketType type = PacketType::KismetOpStart;
    KismetOpKind kind = KismetOpKind::Matinee;
    uint8_t inputIndex = kOpInputUnknown;   // protocol 431: the input the host's op was activated on (Play/Reverse, Turn On/Off/Toggle...)
    uint8_t reserved = 0;
    int32_t hostActivateCount = 0;     // SequenceOp.ActivateCount on the host after the start
    uint32_t pathHash = 0;             // Fnv1a32(path)
    char path[kMaxKismetPath] = {0};   // full object path of the op
};

// Protocol 431 (v0.18.0, P2.1): one group of a host matinee and the actor it plays on there, so a client that starts the
// same matinee (its own trigger chain didn't fill the group's variable) binds the same actor.
constexpr int kMaxOpGroupName = 32;
constexpr int kMaxOpActorClass = 48;
// Protocol 445 (ME3 v0.18.22, WORKLIST_2026-10-27 S6: the Liara intro's guards stayed hidden on clients): flags says whether
// the actor is shown on the host when its matinee starts.
constexpr uint8_t kOpBindHostShown = 0x01;
struct KismetOpBindPacket {
    PacketType type = PacketType::KismetOpBind;
    uint8_t flags = 0;                       // kOpBindHostShown (protocol 445; was reserved)
    uint8_t reserved[2] = {0, 0};            // ME1 protocol 522 (v0.21.294): [0] = the actor's squadmate id (PortGame::Identify), 0 = none
    uint32_t opPathHash = 0;                 // Fnv1a32 of the matinee's full path (KismetOpStartPacket.pathHash)
    float posX = 0, posY = 0, posZ = 0;      // where the actor is on the host (for the nearest-of-class fallback)
    char groupName[kMaxOpGroupName] = {0};   // the InterpGroup's name = the matinee's variable link of that name
    char actorClass[kMaxOpActorClass] = {0};
    char actorPath[kMaxKismetPath] = {0};
};

// Protocol 433 (v0.18.2, P6.3): the host's answer to a client's hub use (KismetUseRequest with kUseFlagHub).
namespace HubUseGroup {
    constexpr uint8_t Local = 1;        // nothing lasting: the client's own game runs it
    constexpr uint8_t Story = 2;        // plot, items, credits, war assets, journal, romance, squad
    constexpr uint8_t Mission = 3;      // mission start, travel, shuttle, docking, squad selection
}
namespace HubUseResultCode {
    constexpr uint8_t Accepted = 0;     // the host fired it (its Shepard is the speaker)
    constexpr uint8_t Declined = 1;
    constexpr uint8_t TimedOut = 2;     // no answer in 15 s
    constexpr uint8_t TooFar = 3;       // the host's Shepard isn't near the thing used
    constexpr uint8_t Busy = 4;         // another request or a scene is in progress on the host
    constexpr uint8_t NotFound = 5;     // no such Used event on the host
    constexpr uint8_t Refused = 6;      // the host's game refused to fire it
    constexpr uint8_t Asking = 7;       // the host player is being asked now
    constexpr uint8_t OpenShop = 8;     // ME1 v0.21.38 (protocol 512): the talk the client asked for opened a shop; `what` = its path
}
constexpr int kMaxHubUseWhat = 64;
struct HubUseResultPacket {
    PacketType type = PacketType::HubUseResult;
    uint8_t result = HubUseResultCode::Declined;
    uint8_t group = HubUseGroup::Story;
    uint8_t reserved = 0;
    uint32_t pathHash = 0;              // the request's pathHash
    char what[kMaxHubUseWhat] = {0};    // "talk to Traynor", "use the war terminal"
};

// Protocol 433 (v0.18.2, P6.4, user decision: nearby players watch): the host's conversation or cutscene in a hub.
// Clients near the host's Shepard (and the client whose squadmate is in the scene, however far) get its KismetOpStart
// and watch; everyone gets this packet: watching or a banner, and which players' bodies are in the scene (hidden).
constexpr int kMaxHubSpeaker = 48;
struct HubScenePacket {
    PacketType type = PacketType::HubScene;
    uint8_t active = 0;                 // 1 = the scene started, 0 = it ended
    uint8_t watching = 0;               // 1 = this client watches it (it was sent the op start)
    uint8_t watcherMask = 0;            // bit = slot: players in the scene (their walkaround bodies hide everywhere)
    char speaker[kMaxHubSpeaker] = {0}; // "Traynor", "Liara"; "" if unknown
};

// Protocol 436 (v0.18.5, WORKLIST_2026-10-20c S2/S4): the squad menu's weapon mods and outfits, through the host like
// loadouts. Mods: the weapon is a loadout name of one of our squadmate's groups, the mods are class paths
// ("SFXGameContent.SFXWeaponMod_AssaultRifleDamage", "" = none). The host checks the claim, the group, ownership,
// AllowableWeaponMods, IsUnlocked, one per category and the weapon's maximum, writes HenchmanRecords[i].WeaponMods
// as SFXGUIExt_WeaponMods.SaveWeaponMods does and recreates the weapons; the client does the same on an OK.
// Outfits: an AppearanceSet id of our squadmate (SFXGUIData_TeamSelect); the host checks its unlock conditional and sets
// its plot int as SFXGUI_TeamSelect.ExSelectAppearance does; a spawned squadmate shows it from its next spawn.
constexpr size_t kModWeaponName = 64, kModClassPath = 80, kMenuReason = 48;
constexpr uint8_t kMenuResultOk = 0, kMenuResultRefused = 1;
constexpr uint8_t kMenuResultShown = 2;   // ME3 protocol 453 (v0.18.76): OutfitResult to the other players: show this outfit on that squadmate now
struct WeaponModRequestPacket {
    PacketType type = PacketType::WeaponModRequest;
    uint8_t group = 0;                          // loadout group 0..5
    char weapon[kModWeaponName] = {0};          // loadout name
    char mod[2][kModClassPath] = {};
};
struct WeaponModResultPacket {
    PacketType type = PacketType::WeaponModResult;
    uint8_t result = kMenuResultOk;
    SquadmateID squadmate = SquadmateID::None;
    uint8_t group = 0;
    char weapon[kModWeaponName] = {0};
    char mod[2][kModClassPath] = {};
    char reason[kMenuReason] = {0};
};
struct OutfitRequestPacket {
    PacketType type = PacketType::OutfitRequest;
    int32_t appearanceId = 0;
};
struct OutfitResultPacket {
    PacketType type = PacketType::OutfitResult;
    uint8_t result = kMenuResultOk;
    SquadmateID squadmate = SquadmateID::None;
    int32_t appearanceId = 0;
    char reason[kMenuReason] = {0};
};
static_assert(sizeof(WeaponModRequestPacket) == 226 && sizeof(WeaponModResultPacket) == 276, "weapon mod packet sizes");
static_assert(sizeof(OutfitRequestPacket) == 5 && sizeof(OutfitResultPacket) == 55, "outfit packet sizes");

// Protocol 434 (v0.18.4, WORKLIST_2026-10-20b D1): a power cast started on the host (its Shepard, a squadmate, or its
// re-cast of a client's power). Clients play it on their copy of the caster the way ME3 multiplayer plays a remote
// cast: animation, caster and release effects, the projectile and the detonation effect; nothing is applied there.
// The caster is named as in PowerComboFx (0 Shepard, 1..8 SquadmateID); powerName is checked against the copy's list.
constexpr uint8_t kCastFxStart = 0, kCastFxInterrupt = 1;
// protocol 437 (v0.18.6, WORKLIST_2026-10-21 T7.2: Tech Armor, Barrier and Fortification showed on no other screen): a
// buff power's armour came on / went off on the caster (powerName = the buff power)
constexpr uint8_t kCastFxBuffOn = 2, kCastFxBuffOff = 3;
constexpr uint8_t kCastFxProjectile = 0x01;   // a projectile power: the client spawns its projectile (cosmetic)
constexpr uint8_t kCastFxGrenade = 0x02;      // a grenade power: the copy's grenade count is put back
constexpr uint8_t kCastFxDetonate = 0x04;     // protocol 439 (v0.18.10, B1): with kCastFxBuffOff, Tech Armor detonated (clients play the burst)
constexpr size_t kCastFxPowerName = 32;
struct PowerCastFxPacket {
    PacketType type = PacketType::PowerCastFx;
    uint8_t caster = 0;                 // 0 Shepard, SquadmateID
    uint8_t cmd = kCastFxStart;
    uint8_t powerID = 0;                // the host's BioPawn.PowerCustomActions index (PowerCustomActionID)
    uint8_t flags = 0;                  // kCastFx*
    uint32_t targetNetID = 0;           // CombatSync::NetIdOf of the aim target, 0 = none
    float aimX = 0, aimY = 0, aimZ = 0; // where the cast aims
    char powerName[kCastFxPowerName] = {0};   // the power's PowerName ("Warp", "LiftGrenade")
};
static_assert(sizeof(PowerCastFxPacket) == 53, "PowerCastFxPacket wire size");

// Protocol 437 (v0.18.6, WORKLIST_2026-10-21 T7.5, d14 "no flinch on the enemies we shoot": a puppet copy's AI is off, so
// it never starts its own hit reactions): a host enemy started a damage reaction (SFXCustomAction_DamageReaction), by its
// custom action id (BioPawn.CustomActionClasses index, the same on every machine). Cosmetic on the copy.
// ME1 (v0.20.23, PortReact): `action` = the game layer's code: bits 0-4 the hit's direction (yaw in 32 steps), bits 5-7 its size
// in sevenths since v0.20.24 (BioPawnBehavior.PlayDamageAnim on the copy).
struct EnemyReactionPacket {
    PacketType type = PacketType::EnemyReaction;
    uint32_t netID = 0;                 // CombatSync::NetIdOf
    uint8_t action = 0;                 // the custom action id
};
static_assert(sizeof(EnemyReactionPacket) == 6, "EnemyReactionPacket wire size");

// Protocol 420 (v0.8.0 roadmap item 24): a power combo detonated on the host. Pawns are named the way
// both games know them: 0 = Shepard, 1..8 = SquadmateID, 0xFF = an enemy (netID fields).
constexpr uint8_t kComboWhoEnemy = 0xFF;
struct PowerComboFxPacket {
    PacketType type = PacketType::PowerComboFx;
    uint8_t detonator = 0;              // who detonated (0 Shepard, SquadmateID)
    uint8_t source = 0;                 // who primed (0 Shepard, SquadmateID, kComboWhoEnemy)
    uint8_t detonatorPowerID = 0;       // BioPawn.PowerCustomActions index
    uint8_t sourcePowerID = 0;
    uint32_t targetNetID = 0;           // CombatSync::NetIdOf
    uint32_t sourceNetID = 0;           // when source == kComboWhoEnemy
    float hitX = 0, hitY = 0, hitZ = 0;
    char effectClass[48] = {0};         // e.g. SFXGameEffect_PowerCombo_Biotic
};

// Protocol 420 (v0.8.0 roadmap item 25): a client asks the host to level up its squadmate. Kind 1 =
// spend the unspent talent points the game's way (BioLevelUpSystem.AutoLevelUpPowers).
struct SquadUpgradeRequestPacket {
    PacketType type = PacketType::SquadUpgradeRequest;
    uint8_t kind = 1;
};
struct SquadUpgradeResultPacket {
    PacketType type = PacketType::SquadUpgradeResult;
    uint8_t kind = 1;
    uint8_t ok = 0;
    int32_t pointsBefore = 0, pointsAfter = 0;
    char reason[48] = {0};
};

// Protocol 422 (v0.10.0 stage 6, rest of item 25): one rank of one power, chosen by the client. evo = 1
// or 2 (the A/B evolution) for ranks 4-6, 0 below. The host checks it the way the squad screen does.
struct SquadRankRequestPacket {
    PacketType type = PacketType::SquadRankRequest;
    uint8_t evo = 0;
    char power[48] = {0};               // PowerName FName, e.g. SFXPower_Overload
};
struct SquadRankResultPacket {
    PacketType type = PacketType::SquadRankResult;
    uint8_t ok = 0;
    uint8_t evo = 0;
    int32_t pointsAfter = 0;
    char power[48] = {0};
    char reason[48] = {0};
};

// Protocol 426 (v0.13.0 stage 9 §1): the host's story needs a squadmate a player controls (a Kismet
// latent action or running op uses it, the story hid it, or a cutscene/conversation runs). The host hands
// it to its AI and sends its transforms under `slot`; that player watches the host until active = 0.
struct StoryBorrowPacket {
    PacketType type = PacketType::StoryBorrow;
    uint8_t slot = 0;                   // the player whose squadmate is lent
    uint8_t active = 0;                 // 1 lent to the story, 0 given back
    SquadmateID squadmate = SquadmateID::None;
    char reason[64] = {0};              // for the log and the banner, e.g. "Kismet: SeqAct_AIMoveToActor"
};

// Protocol 428 (v0.15.0, 3-player session fix 1): "Take my squadmate back". The host gives it back unless
// it is in a cutscene or conversation (then it answers with StoryBorrow active=1 and the reason).
struct StoryTakeBackPacket {
    PacketType type = PacketType::StoryTakeBack;
    uint8_t reserved = 0;
};

// Protocol 426 (v0.13.0 stage 9 §3): squadmate weapon loadouts through the host, like ranks. Squadmates
// aren't at the armoury locker; the squad screen writes SFXEngine.HenchmanRecords[i].LoadoutWeapons[group]
// and calls CreateWeapons. A client asks for one weapon per group (0 assault rifle, 1 shotgun, 2 sniper
// rifle, 3 SMG, 4 pistol, 5 heavy); the host checks the squadmate may use the group and Shepard owns the
// weapon, does what the squad screen does, and answers with the whole loadout and the weapons on offer.
constexpr int kLoadoutGroups = 6;
constexpr int kMaxLoadoutOptions = 40;
constexpr uint8_t kLoadoutJustState = 0xFF;
struct LoadoutRequestPacket {
    PacketType type = PacketType::LoadoutRequest;
    uint8_t group = kLoadoutJustState;  // 0-5, or kLoadoutJustState: only send me the loadout
    char weapon[64] = {0};              // the weapon's loadout name as offered, e.g. SFXGameContent.SFXWeapon_AssaultRifle_Avenger
};
struct LoadoutOptionWire {
    uint8_t group = 0;
    char weapon[63] = {0};
};
namespace LoadoutResult {
    constexpr uint8_t Info = 0;         // just the state (asked for, or the claim changed)
    constexpr uint8_t Changed = 1;      // the requested weapon is in the loadout now
    constexpr uint8_t Refused = 2;
}
struct LoadoutStatePacket {
    PacketType type = PacketType::LoadoutState;
    SquadmateID squadmate = SquadmateID::None;
    uint8_t allowedMask = 0;            // bit per group the squadmate can use
    uint8_t result = LoadoutResult::Info;
    char reason[48] = {0};
    char current[kLoadoutGroups][64] = {};
    uint8_t optionCount = 0;
    LoadoutOptionWire options[kMaxLoadoutOptions] = {};
};

// Protocol 427 (v0.14.0, stage 9 F3): clients play the mission intro (user decision 2026-10-17: soft hold).
// The host opens squad selection (the game writes ChapterSave.pcsav): phase SquadScreen names that save and
// clients load it; the host's screen shows who is ready. When the host confirms, phase Launch carries its
// squad and every client at its own squad screen picks the same and launches. Off = the host backed out.
namespace IntroPhase {
    constexpr uint8_t Off = 0;
    constexpr uint8_t SquadScreen = 1;
    constexpr uint8_t Launch = 2;
}
struct IntroStatePacket {
    PacketType type = PacketType::IntroState;
    uint8_t phase = IntroPhase::Off;
    char careerFolder[64] = {0};        // SquadScreen: the chapter save
    char saveFileName[64] = {0};
    char party[2][32] = {};             // Launch: the squadmates' tags ("hench_garrus"; "" = none)
    // Protocol 433 (v0.18.2, P8): Launch: the host's outfit for each party member (the value of the squadmate's
    // appearance plot int, set by the screen's Cycle Appearances); kNoAppearance = not known.
    int32_t appearance[2] = { -1, -1 };
};
constexpr int32_t kNoAppearance = -1;
namespace IntroProgress {
    constexpr uint8_t GaveUp = 0;       // the client follows after the intro as before
    constexpr uint8_t Loading = 1;      // loading the chapter save
    constexpr uint8_t AtSquadScreen = 2;
    constexpr uint8_t Launched = 3;
    constexpr uint8_t InMission = 4;    // ME3 protocol 463 (v0.21.203): its mission world is up; the host's start waits for it
}
struct IntroReadyPacket {
    PacketType type = PacketType::IntroReady;
    uint8_t progress = IntroProgress::GaveUp;
};

// Protocol 427 (v0.14.0, stage 9 F1): store purchases through the host (user decision 2026-10-16: shared
// credits, the host buys). The client names the store screen's data objects and the item; price, unlock and
// plot ids come from the host's own copy of that store.
constexpr int kMaxStorePath = 128;
constexpr int kMaxStoreItem = 96;
struct PurchaseRequestPacket {
    PacketType type = PacketType::PurchaseRequest;
    uint8_t itemType = 0;               // SFXGUIData_Store.EItemType
    char store[kMaxStorePath] = {0};    // full path of the screen's StoreGUIData
    char nestedStore[kMaxStorePath] = {0};   // NestedStoreGUIData ("" = none)
    char item[kMaxStoreItem] = {0};     // StoreItemData.ItemClassName
    char itemName[kMaxStoreItem] = {0}; // protocol 430: StoreItemData.ChoiceName (quest items have no class name)
};
struct PurchaseResultPacket {
    PacketType type = PacketType::PurchaseResult;
    uint8_t ok = 0;
    uint8_t itemType = 0;
    int32_t price = 0;
    int32_t creditsAfter = -1;          // the squad's credits on the host afterwards (-1 unknown)
    char item[kMaxStoreItem] = {0};
    char reason[64] = {0};
};

// Protocol 420 (v0.8.0 roadmap item 30): an extra enemy the host added for a bigger squad. Its id
// can't be derived from a spawner on the client, so the client makes a stand-in under this id.
struct ExtraEnemyPacket {
    PacketType type = PacketType::ExtraEnemy;
    uint32_t netID = 0;
    float x = 0, y = 0, z = 0;
    int32_t yaw = 0;
    char archetype[128] = {0};          // full path of the pawn archetype (the factory's template)
};

// Protocol 428 (v0.15.0, 3-player session fix 2: enemies missing for clients). A client asks about host
// enemies it has had no match for (3 s); the host answers each with what it is and where it came from.
// The client logs why its own copy didn't spawn (its copy of the spawner, the ops leading to it) and, with
// the setting on, spawns a stand-in from the archetype that CombatSync drives like any other enemy.
constexpr int kMaxEnemyInfoIds = 16;
struct EnemyInfoRequestPacket {
    PacketType type = PacketType::EnemyInfoRequest;
    uint8_t count = 0;
    uint32_t ids[kMaxEnemyInfoIds] = {};
};
namespace EnemyInfoFlags {
    constexpr uint8_t FromSpawner = 0x01;   // source is an SFXSeqAct_AIFactory2 path, else the actor's own path
    constexpr uint8_t Combat = 0x02;        // a fighting AI (stand-ins are made only for these)
    constexpr uint8_t Unknown = 0x04;       // the host has no live enemy with this id (any more)
    // ME3 protocol 447 (v0.18.27, PowerPets): a drone, turret or decoy a player's character cast. Also sent unasked when the
    // host first sees it. spawnerActivations = its caster (0 the host's Shepard, else SquadmateID; -1 unknown) and source =
    // "pet|<power name>|<duration s>". The ports never set it.
    constexpr uint8_t Pet = 0x08;
}
struct EnemyInfoPacket {
    PacketType type = PacketType::EnemyInfo;
    uint32_t netID = 0;
    uint8_t flags = 0;
    int32_t spawnerActivations = -1;    // the host's spawner ActivateCount (-1: no spawner)
    float x = 0, y = 0, z = 0;
    int32_t yaw = 0;
    char cls[48] = {0};                 // e.g. SFXPawn_Cerberus_Trooper
    char archetype[160] = {0};          // full path of the pawn's archetype
    char source[256] = {0};             // spawner path (FromSpawner) or the pawn's own path
};

// Protocol 420 (v0.8.0 roadmap item 27): melee and sync kills.
struct MeleeActionPacket {
    PacketType type = PacketType::MeleeAction;
    uint8_t action = 0;                 // BioPawn custom action (58, 62, 64-71, 73, 75, 78: SFXGameModeDefault.TryMelee)
    uint32_t victimNetID = 0;           // CombatSync::NetIdOf of the sync partner / target, 0 = none
};
struct SyncGrabPacket {
    PacketType type = PacketType::SyncGrab;
    uint8_t slot = 0;                   // the player whose squadmate is grabbed
    uint8_t active = 0;                 // 1 while the grab runs, 0 when it ends
    uint32_t enemyNetID = 0;
    float x = 0, y = 0, z = 0;          // where the host's copy of the squadmate is
    int32_t yaw = 0;
    char enemyClass[32] = {0};          // for the banner (e.g. SFXPawn_Brute)
};

// Protocol 422 (v0.10.0 stage 6): dialogue voting. reply = index into the DialogueStatePacket's list
// (the entry's ReplyListNew order).
struct DialogueVotePacket {
    PacketType type = PacketType::DialogueVote;
    uint8_t reply = 0;
    int32_t conversationResRef = 0;
    int32_t entry = -1;
};

// Protocol 421 (v0.9.0 stage 5.3): plot variables. Deltas while connected; a client that just loaded
// a save asks for everything (bools as raw 32-bit words, ints/floats as entries).
namespace PlotKind {
    constexpr uint8_t Bool = 0;
    constexpr uint8_t Int = 1;
    constexpr uint8_t Float = 2;
}
constexpr int kMaxPlotEntries = 24;
struct PlotEntry {
    int32_t index = 0;
    int32_t value = 0;                  // bool 0/1, int, or float bits
};
struct PlotDeltaPacket {
    PacketType type = PacketType::PlotDelta;
    uint8_t kind = 0;
    uint8_t count = 0;
    PlotEntry entries[kMaxPlotEntries] = {};
};
constexpr int kMaxPlotWords = 48;
struct PlotBoolWordsPacket {
    PacketType type = PacketType::PlotBoolWords;
    uint16_t firstWord = 0;
    uint8_t count = 0;
    uint32_t words[kMaxPlotWords] = {};
};
struct PlotResyncRequestPacket {
    PacketType type = PacketType::PlotResyncRequest;
};

// Protocol 420 (v0.8.0 roadmap item 29): where the host is on the galaxy map (once a second while
// it is open; active = 0 once when it closes). Names are the game's display names.
// v0.18.115 (ME3 protocol 457; the user's request 11 Nov, agreed with me1-code/me2-code): `active` also says what the
// host does there. Any non-zero value means "on the map", so a client that reads only that keeps working.
// cluster = the galaxy or cluster flown through, system = the system, planet = the planet orbited or scanned.
constexpr uint8_t kGalaxyOff = 0;
constexpr uint8_t kGalaxyOn = 1;           // on the map, no detail
constexpr uint8_t kGalaxyFlying = 2;       // "Flying through <system or cluster>"
constexpr uint8_t kGalaxyOrbiting = 3;     // "Orbiting <planet>"
constexpr uint8_t kGalaxyScanning = 4;     // "Scanning <planet, or the system>"
struct GalaxyStatePacket {
    PacketType type = PacketType::GalaxyState;
    uint8_t active = 0;
    char cluster[40] = {0};
    char system[40] = {0};
    char planet[40] = {0};
};

// Protocol 420 (v0.8.0 roadmap item 26): pickups. Treasure (medi-gel, credits, grenades) and dropped
// weapons only work for an SFXPawn_Player, so a client's squadmate can't take them. The client names
// the pickup (FNV-1a of its path; spawned pickups also by kind + position) and the host takes it with
// its own Shepard, then tells everyone it is gone.
namespace PickupKind {
    constexpr uint8_t Treasure = 1;        // an actor with an SFXTreasureUseModule
    constexpr uint8_t DroppedWeapon = 2;   // SFXDroppedPickup
    constexpr uint8_t Factory = 3;         // SFXPickupFactory (weapon/mod pickups placed in levels)
    constexpr uint8_t Armor = 4;           // protocol 432: an SFXArmorNode's SFXArmorUseModule (armor pieces, e.g. 230Lockers)
    constexpr uint8_t Node = 5;            // protocol 435: a weapon or weapon mod node (SFXWeaponUseModule / SFXWeaponModUseModule)
}
struct PickupRequestPacket {
    PacketType type = PacketType::PickupRequest;
    uint8_t kind = 0;
    uint32_t pathHash = 0;
    float x = 0, y = 0, z = 0;
};
struct PickupTakenPacket {
    PacketType type = PacketType::PickupTaken;
    uint8_t kind = 0;
    uint8_t byPlayer = 0;                  // slot that took it (0 = the host)
    uint32_t pathHash = 0;
    float x = 0, y = 0, z = 0;
};

// Protocol 435 (v0.18.4, WORKLIST_2026-10-20d S5): every lasting pickup ends in a few engine stores the save carries.
// The host sends what changed in two of them as it happens: a GUID added to SFXEngine.UseModuleList (a used node; the
// GUIDs are authored in the level, the same on every PC) and SFXEngine.PlayerVariables (weapon and mod unlock levels,
// which the nodes' DisabilityCheck reads). Plot goes through PlotSync; credits and the like come with the next save.
namespace PickupStoreKind {
    constexpr uint8_t UsedGuid = 1;        // guid[] was added to UseModuleList
    constexpr uint8_t PlayerVariable = 2;  // name = value
}
struct PickupStorePacket {
    PacketType type = PacketType::PickupStore;
    uint8_t kind = 0;
    uint8_t byPlayer = 0;                  // who took the pickup that changed it (kSlotNone: not known)
    int32_t guid[4] = {0, 0, 0, 0};
    int32_t value = 0;
    char name[64] = {0};                   // player variable name (a class path, e.g. SFXGameContent.SFXWeapon_Shotgun_Raider)
};
static_assert(sizeof(PickupStorePacket) == 87, "PickupStorePacket wire size");

// Protocol 437 (v0.18.6, WORKLIST_2026-10-21 T2: the host hosted from the main menu and the client's 15 s join fallback
// loaded a 2-day-old AutoSave while the host stayed there): where the host is when it isn't in a game. Sent on every
// change, to a player that joins, and every 5 s while it isn't in a game.
namespace HostMenuWhere {
    constexpr uint8_t InGame = 0;
    constexpr uint8_t MainMenu = 1;
    constexpr uint8_t CharacterCreation = 2;
    // v0.18.17 (protocol 443, WORKLIST_2026-10-25b M5.1): in a game, but a joining player's save can't be made here yet and
    // the host's last save is from another part of the map; the joiner waits instead of loading it
    constexpr uint8_t CantSaveHere = 3;
}
struct HostMenuStatePacket {
    PacketType type = PacketType::HostMenuState;
    uint8_t where = 0;
};
static_assert(sizeof(HostMenuStatePacket) == 2, "HostMenuStatePacket wire size");

// StoryBorrowTime (0x5B, protocol 437-440: the time a lend had left) was dropped in protocol 441 (v0.18.15, the user on
// 25 Oct: the countdown "is not reliable enough and just confuses players"); the number stays unused.

// Protocol 437 (v0.18.6, the user's decision D-b): how a player's squadmate gets its health back (host settings), so the
// client's copy uses the same timer. 0 = the game's own (the delay) / at once (the refill).
struct SquadRegenRulesPacket {
    PacketType type = PacketType::SquadRegenRules;
    uint8_t delaySec = 0;               // SFXModule_DamageParty.HealthRegenDelay on players' squadmates
    uint8_t refillSec = 0;              // RegenFullHealth becomes a ramp over this long
};
static_assert(sizeof(SquadRegenRulesPacket) == 3, "SquadRegenRulesPacket wire size");

// Protocol 439 (v0.18.10, WORKLIST_2026-10-23 B6): the host's copy of a player's squadmate took a hit whose damage type
// has a player frame-buffer effect (explosions, fire: SFXDamageType.CE_PlayerFrameBufferEffect). Sent to that player only;
// its screen flashes as Shepard's does (SFXPawn_Player.PlayHit). Cosmetic.
constexpr size_t kHitFlashTypeName = 48;
struct HitFlashPacket {
    PacketType type = PacketType::HitFlash;
    SquadmateID squadmate = SquadmateID::None;   // the hit pawn (the client checks it is the one it plays)
    char damageType[kHitFlashTypeName] = {0};   // the damage type's class name ("SFXDamageType_Explosion")
};
static_assert(sizeof(HitFlashPacket) == 50, "HitFlashPacket wire size");

// Protocol 439 (v0.18.10, WORKLIST_2026-10-23 B4 / WORKLIST_2026-10-20c S6): extra powers for a player's squadmate from
// the game's own power classes. The host checks its setting, the pool, the limit and the talent points, adds the power
// on its copy (SFXPowerManager.AddPower, rank 1, the rank-1 cost spent) and answers; the client does the same on its
// copy. Remove refunds what the power's ranks cost. The result packet with action kLearnRules carries only the rules.
// Protocol 440 (v0.18.13, WORKLIST_2026-10-24 J5: a player who joined after the host learned an extra power never got it):
// kLearnSync, host -> clients every 10 s for each party squadmate's extra power on the host (squadmate, class, points); a
// client adds it to its copy when missing. Results only; a request with it is refused.
// Protocol 442 (v0.18.16, WORKLIST_2026-10-25 "After the bug fixes" 3: an extra power the host removed stayed on the other
// players' copies until their next load): each squadmate's kLearnSync list ends with kLearnSyncEnd (the squadmate, maxExtra =
// how many were listed); a client removes from its copy every extra that wasn't listed. The host sends the lists at once
// after any learn or remove, and every 10 s.
constexpr uint8_t kLearnPower = 0, kLearnRemove = 1, kLearnRemoveAll = 2, kLearnRules = 3, kLearnSync = 4, kLearnSyncEnd = 5;
constexpr size_t kLearnPowerClass = 64, kLearnReason = 48;
struct LearnPowerRequestPacket {
    PacketType type = PacketType::LearnPowerRequest;
    uint8_t action = kLearnPower;       // kLearnPower / kLearnRemove / kLearnRemoveAll
    char powerClass[kLearnPowerClass] = {0};   // "SFXGameContent.SFXPowerCustomAction_Warp" ("" for remove all)
};
static_assert(sizeof(LearnPowerRequestPacket) == 66, "LearnPowerRequestPacket wire size");
struct LearnPowerResultPacket {
    PacketType type = PacketType::LearnPowerResult;
    uint8_t action = kLearnPower;       // what was asked, or kLearnRules
    uint8_t ok = 0;
    SquadmateID squadmate = SquadmateID::None;
    uint8_t allowed = 0;                // the host lets co-op players learn extra powers
    uint8_t maxExtra = 0;               // per squadmate
    int16_t points = -1;                // the squadmate's unspent talent points after it (-1 unknown)
    char powerClass[kLearnPowerClass] = {0};
    char reason[kLearnReason] = {0};    // why it was refused, or what was done
};
static_assert(sizeof(LearnPowerResultPacket) == 120, "LearnPowerResultPacket wire size");

// Protocol 403. Stage 3 run 2: the host's copy of the client's companion held the wrong weapon.
struct CompanionWeaponPacket {
    PacketType type = PacketType::CompanionWeapon;
    uint8_t playerIndex = 0;           // host overwrites with the sender's real slot; host -> clients (ME3 438): whose weapon
    char weaponClass[64] = {0};        // class name of Pawn.Weapon, e.g. SFXWeapon_SniperRifle_Mantis
};

// Protocol 404. Stage 3 run 4: the client's copy of a conversation sat on its reply wheel. The
// host reports each choice where its wheel makes it (BioSFHandler_Conversation.SelectEntry /
// SelectInterrupt); the client answers its own wheel with it when it reaches the same entry.
struct DialogueChoicePacket {
    PacketType type = PacketType::DialogueChoice;
    uint8_t kind = 0;                  // 0 = reply index, 1 = interrupt, 2 = reply node index (v0.4.6, what the host sends)
    uint16_t seq = 0;                  // host counter, for logs
    int32_t conversationResRef = 0;    // BioConversation.m_nResRefID
    int32_t entry = -1;                // controller's m_nCurrentEntry when the host chose
    int32_t reply = -1;                // kind 0: reply index (QueueReply); 1: 1 = paragon, 0 = renegade; 2: reply node
};

// ME3 protocol 448 (v0.18.34, WORKLIST_2026-10-31 H1, the Eva chase crash): the host's BioWorldInfo.m_WorldStreamingStates
// (the names BioSeqAct_SetStreamingState turns on and off, e.g. Mars's "ChaseStarted"). A client in a mission skips its own
// SetStreamingState ops (v0.18.4), so its BioTriggerStreams chose their default state and streamed the pre-chase levels back.
// Sent with the streaming state (on a change, else every 3 s); the client sets the same names, nothing else.
constexpr int kMaxWorldStreamStates = 32;            // enabledBits is 32 bits
constexpr size_t kWorldStreamStateName = 40;
struct WorldStreamStatesPacket {
    PacketType type = PacketType::WorldStreamStates;
    uint8_t count = 0;                               // <= kMaxWorldStreamStates
    uint8_t truncated = 0;                           // 1: more names are on than fit (the client then adds, never clears). v0.18.35: only names that are on are sent
    uint8_t pad = 0;
    uint32_t enabledBits = 0;                        // bit i = names[i] Enabled
    char mapName[64] = {0};                          // the host's persistent map; applied only on the same map
    char names[kMaxWorldStreamStates][kWorldStreamStateName] = {};
};
static_assert(sizeof(WorldStreamStatesPacket) == 8 + 64 + kMaxWorldStreamStates * kWorldStreamStateName, "WorldStreamStatesPacket wire size");

// ME3 protocol 449 (v0.18.68, X2, user decision 4 Nov: "the clients own squadmate drink on all screens is optimal"): a co-op
// player's own hub scene (the Flux bar drink) plays on its walk body instead of its hidden Shepard; this is the animation
// that body plays, so every other screen's copy of the body plays it too. Client -> host ~10 Hz while it plays (unreliable),
// and playing = 0 once at its end (reliable); the host fills playerIndex and passes it to the other clients. Names, not FName
// numbers (those differ between machines).
constexpr size_t kBodyAnimName = 48;
struct BodyAnimPacket {
    PacketType type = PacketType::BodyAnim;
    uint8_t playerIndex = 0;          // host overwrites with the sender's slot
    uint8_t playing = 0;              // 1 = play seqName at time; 0 = the scene is over (back to walking)
    uint8_t reserved = 0;
    float time = 0;                   // seconds into the sequence
    float rate = 1;                   // seconds of sequence per second (the receiver runs it on until the next packet)
    char setName[kBodyAnimName] = {}; // the AnimSet the sender's mesh plays it from (a hint; any loaded set holding it will do)
    char seqName[kBodyAnimName] = {};
};
static_assert(sizeof(BodyAnimPacket) == 12 + 2 * kBodyAnimName, "BodyAnimPacket wire size");

// ME3 protocol 455 (v0.18.92, docs/LE3/WORKLIST_2026-11-07_census.md C2): a host check or random pick (CheckIfInVolume,
// IsVolumeEmpty, ConeCheck, SwitchWeighted, RandomSwitch) ran; these are the outputs it fired. In a mission a client's own
// copy of the op (same path) takes them instead of asking its own player or its own random numbers. Reliable, CH_WORLD.
struct KismetOpResultPacket {
    PacketType type = PacketType::KismetOpResult;
    uint8_t reserved[3] = {0, 0, 0};
    uint32_t outputMask = 0;           // bit i = OutputLinks[i] fired on the host (never 0 on the wire)
    uint32_t pathHash = 0;             // Fnv1a32(path)
    char path[kMaxKismetPath] = {0};   // the op's full path, runtime copy numbers removed (KismetSync::NormalizePath)
};
static_assert(sizeof(KismetOpResultPacket) == 12 + kMaxKismetPath, "KismetOpResultPacket wire size");

// ME3 protocol 456 (v0.18.94; census step #4, docs/research/DESIGN_level_data_and_op_net.md, all games): the op net. Every 2 s
// each screen sends the Kismet ops that ran since its last digest (client -> host, host -> clients: the host's own only); both
// sides compare and log differences (OpNet.cpp). Diagnostic only: nothing acts on a client's numbers. Variable size:
// header + count entries. pathHash = Fnv1a32(LevelData::NormalizeOpPath(FullPath(op, 12))).
constexpr int kOpNetMaxEntries = 64;
constexpr uint8_t kOpNetWorldStart = 0x01;     // the sender's first digest of this world: the receiver resets its view of it
struct OpNetEntry {
    uint32_t pathHash = 0;
    uint16_t runs = 0;                 // SequenceOp.Activated calls since the last digest; 0 = "ran before your compare window" (v0.18.97)
    uint16_t skipped = 0;              // of those, ones our mod skipped on the sender's screen
};
struct OpNetDigestHeader {
    PacketType type = PacketType::OpNetDigest;
    uint8_t count = 0;                 // entries that follow, 0..kOpNetMaxEntries (0 only with kOpNetWorldStart)
    uint8_t flags = 0;                 // kOpNetWorldStart
    uint8_t reserved = 0;
    uint32_t mapHash = 0;              // Fnv1a32 of the sender's persistent map name, lower case
    uint32_t worldSeq = 0;             // the sender's world number (changes with every new world)
};
static_assert(sizeof(OpNetEntry) == 8, "OpNetEntry wire size");
static_assert(sizeof(OpNetDigestHeader) == 12, "OpNetDigestHeader wire size");

// ME3 protocol 460 (v0.21.23; automation plan item 1, DECISIONS 054549c3; the ports bump theirs when they send it): the state net.
// Every second each screen sends the newest values its game layer reported for the actors it tracks (client -> host, host ->
// clients: the host's own only); both sides compare and log lasting differences (StateNet.cpp, "DIVERGE"). Diagnostic only:
// nothing acts on a client's numbers. Variable size: header + count entries. key = Fnv1a32(lower-case name), field = StateNet::Field.
constexpr int kStateNetMaxEntries = 48;
constexpr uint8_t kStateNetWorldStart = 0x01;  // the sender's first digest of this world: the receiver drops its view of it
struct StateNetEntry {
    uint32_t key = 0;                  // Fnv1a32 of the actor's stable name, lower case
    uint8_t field = 0;                 // StateNet::Field
    uint8_t flags = 0;                 // reserved, 0
    uint16_t reserved = 0;
    int32_t v[3] = {0, 0, 0};          // the field's values
};
struct StateNetDigestHeader {
    PacketType type = PacketType::StateDigest;
    uint8_t count = 0;                 // entries that follow, 0..kStateNetMaxEntries (0 only with kStateNetWorldStart)
    uint8_t flags = 0;                 // kStateNetWorldStart
    uint8_t reserved = 0;
    uint32_t mapHash = 0;              // Fnv1a32 of the sender's persistent map name, lower case
    uint32_t worldSeq = 0;             // the sender's world number (changes with every new world)
};
static_assert(sizeof(StateNetEntry) == 20, "StateNetEntry wire size");
static_assert(sizeof(StateNetDigestHeader) == 12, "StateNetDigestHeader wire size");

// ME1 protocol 506 (v0.20.113, D2, the user's decisions 11 Nov; docs/LE1/DESIGN_mako_gunner_2026-11-11.md): the Mako gunner seat.
// While the host drives the Mako, one co-op player takes the seat with a key press (op Take) and leaves it the same way (op Leave);
// seated, it sends its aim and fire keys ~30 times a second (op Aim, unreliable) and the host's Mako turret and guns follow them
// while the host only drives. The host sends the seat state (op State, reliable) on each change and every second; it fills
// gunnerSlot from the connection. ME2 and ME3 don't send or handle it.
// ME1 protocol 510 (v0.21.2, DECISIONS 2683d765 item 2): Shot (H -> the gunner): the host's Mako fired for the gunner; fire = the
// weapons that fired (bit k = the vehicle's weapon k), sequence = how many shots, aim = where they went. Played on the gunner's copy.
enum class MakoGunnerOp : uint8_t { Aim = 0, Take = 1, Leave = 2, State = 3, Shot = 4,
                                    OnFoot = 5, Board = 6 };   // ME1 v0.21.41 (protocol 514, G6): a client stays on foot / gets back in (C -> H)
constexpr uint8_t kMakoFireGun = 0x01;         // the machine gun (Controller.bFire)
constexpr uint8_t kMakoFireCannon = 0x02;      // the cannon (BioPlayerController.bFireCannon)
constexpr uint8_t kMakoSeatPaused = 0x01;      // State: the gunner's aim stopped for 1 s; the host has the guns until it comes back
constexpr uint8_t kMakoSeatVitals = 0x02;      // ME1 v0.21.275 (protocol 517 kept: unused State fields): State: aim[0..2] = the host's Mako health, its maximum, its shields
struct MakoGunnerPacket {
    PacketType type = PacketType::MakoGunner;
    MakoGunnerOp op = MakoGunnerOp::Aim;
    uint8_t gunnerSlot = 0xFF;         // State: the seated player's slot, 0xFF = nobody (the host fires)
    uint8_t fire = 0;                  // Aim: kMakoFire*; State: kMakoSeat* flags
    uint32_t sequence = 0;             // Aim: increases with each packet (stale ones are dropped)
    uint32_t targetNetId = 0;          // Aim: the host enemy under the gunner's aim (its census id), 0 = none; State (v0.21.41): bit s = Player s+1 on foot
    float aim[3] = { 0, 0, 0 };        // Aim: the point the gunner's view centre hits (or 20000 units out)
};
static_assert(sizeof(MakoGunnerPacket) == 24, "MakoGunnerPacket wire size");

// ME3 protocol 458, ME1/ME2 508 (the user's decisions 11 Nov ~18:45 and ~20:05; agreed by me1-code, me2-code, me3-code): the galaxy
// map's helm, one pilot at a time, in all three games. Every player flies their own map; only one player at a time is at it.
// * The host holds the lock. A client that wants to open its map sends op Request; closing it (or giving up) sends op Release.
// * The host answers everyone with op State on each change and every 5 s: pilotSlot = the player at the map (0 the host), or
//   kHelmNobody. It fills the slot from the connection, never from the packet.
// * The first to ask gets the helm. The host is bound too: its own console use waits while a client holds it ("the host waits").
//   It frees when the pilot releases, disconnects, or its GalaxyState stays off for 3 s (the map's own transitions pass through a
//   cinematic mode).
// * While a client holds the helm it sends its own GalaxyState (now C <-> H). The host relays it to the other clients only when that
//   connection's slot holds the helm. A refusal is op State with the holder's slot and kHelmRefused.
enum class HelmOp : uint8_t { Request = 1, Release = 2, State = 3 };
constexpr uint8_t kHelmNobody = 0xFF;
constexpr uint8_t kHelmRefused = 0x01;     // State: your Request was refused (pilotSlot holds the helm)
struct HelmPacket {
    PacketType type = PacketType::Helm;
    HelmOp op = HelmOp::State;
    uint8_t pilotSlot = kHelmNobody;   // State: the slot at the map (0 the host), kHelmNobody = nobody
    uint8_t flags = 0;                 // State: kHelmRefused
};
static_assert(sizeof(HelmPacket) == 4, "HelmPacket wire size");

// The same protocols: what a client pilot does at its own galaxy map that the host decides or pays for (me1-code's and me3-code's
// "galaxy request / result", agreed 11 Nov). The meaning of a, b, c and the path is each game's own (its Code session documents it
// beside its handler). The host answers each request with GalaxyActionResult (the same op and requestId).
// * Travel: ME1 a/b/c = the plot ints to set.
// * Survey: fire the BioSeqEvt_GalaxyMap named by path / pathHash (pays once, on the host).
// * Land: a = the planet's row, b = TravelConfirm's nContext; the host prompts its player and lands on its own map.
// * Resource: ME2 a = EInventoryResourceTypes, b = the amount found or spent (a scan, a probe launch), c = the planet's string ref.
// * Buy: ME2 fuel or probes, a = the resource, b = how many, c = the credits it costs.
enum class GalaxyActionOp : uint8_t { Travel = 1, Survey = 2, Land = 3, Resource = 4, Buy = 5, Other = 6,
                                      ProbeHit = 7, Deplete = 8 };   // ME2 510: a,b,c = the hit's planet-local pos (float bits) / feature, amount, count; path = the BioPlanet
enum class GalaxyActionCode : uint8_t { Ok = 0, Declined = 1, Busy = 2, Failed = 3 };
constexpr size_t kGalaxyActionPathLen = 160;
struct GalaxyActionPacket {
    PacketType type = PacketType::GalaxyAction;
    GalaxyActionOp op = GalaxyActionOp::Other;
    uint8_t requestId = 0;             // the client's counter; the host's result echoes it
    uint8_t reserved = 0;
    int32_t a = 0, b = 0, c = 0;
    uint32_t pathHash = 0;             // Fnv1a32 of path (lower case), 0 = none
    char path[kGalaxyActionPathLen] = {0};   // read with SafeString
};
static_assert(sizeof(GalaxyActionPacket) == 180, "GalaxyActionPacket wire size");
struct GalaxyActionResultPacket {
    PacketType type = PacketType::GalaxyActionResult;
    GalaxyActionOp op = GalaxyActionOp::Other;
    uint8_t requestId = 0;
    GalaxyActionCode result = GalaxyActionCode::Ok;
    int32_t a = 0;                     // per op (e.g. ME2: the party's new count of that resource)
};
static_assert(sizeof(GalaxyActionResultPacket) == 8, "GalaxyActionResultPacket wire size");
// ME2 protocol 512 (v0.19.180, the user 36ee848c: the host decides a client's Hammerhead's destruction): the host's copy of the
// receiving client's own vehicle. health/healthMax as the host's copy has them; kOwnVehicleDestroyed: the host's world destroyed it
// (the client replaces its own). serial counts the host's copies for that player.
constexpr uint8_t kOwnVehicleDestroyed = 0x01;
struct OwnVehicleStatePacket {
    PacketType type = PacketType::OwnVehicleState;
    uint8_t flags = 0;
    uint8_t serial = 0;
    uint8_t reserved = 0;
    int32_t health = 0;
    int32_t healthMax = 0;
};
static_assert(sizeof(OwnVehicleStatePacket) == 12, "OwnVehicleStatePacket wire size");
// ME2 protocol 519 (v0.21.101, me2-qa 002704, the coordinator's go 12 Dec): the host's game showed its mission-failed screen
// (failed = 1: BioSPGame.SpawnGameOverGUI ran on the host), or left it with a load (failed = 0). serial counts the host's game overs.
// A client shows a notice only; its own game never fails (ClientEndGameLE2) and it follows the host's Resume or Load.
struct HostMissionFailedPacket {
    PacketType type = PacketType::HostMissionFailed;
    uint8_t failed = 0;
    uint16_t serial = 0;
};
static_assert(sizeof(HostMissionFailedPacket) == 4, "HostMissionFailedPacket wire size");

// ME1 protocol 521 (v0.21.290, DECISIONS bc8cb9c4: a player joins a running cutscene partway): where a host matinee is now, sent
// right after its start to a player who came into the host's world while it plays (a join, a reload); the player's copy plays from
// there (SeqAct_Interp.ForceStartPosition) instead of from the start
struct KismetOpSeekPacket {
    PacketType type = PacketType::KismetOpSeek;
    uint8_t reserved[3] = {0, 0, 0};
    uint32_t opPathHash = 0;     // Fnv1a32 of the matinee's full path (KismetOpStartPacket.pathHash)
    float position = 0.0f;       // SeqAct_Interp.Position on the host when sent (seconds)
    float playRate = 1.0f;       // SeqAct_Interp.PlayRate on the host
};
static_assert(sizeof(KismetOpSeekPacket) == 16, "KismetOpSeekPacket wire size");

// ME1 protocol 511 (v0.21.3, the user's fix list 2683d765 item 3): the host's Shepard's look, to the clients when it changes and
// every 5 s. armor = the equipped armour's item key "i<id>.m<manufacturer>.l<level>" (empty: none); kShepLookHelmet = the helmet
// shown (BioPawn.GetHeadGearVisiblePreference). A client puts both on its copy of the host's Shepard.
constexpr uint8_t kShepLookHelmet = 0x01;
constexpr uint8_t kShepLookCrew = 0x02;     // ME1 523 (v0.21.307): the crew outfit over the armour (IsArmorOverridden)
struct ShepardLookPacket {
    PacketType type = PacketType::ShepardLook;
    uint8_t flags = 0;
    uint8_t reserved[2] = {};
    char armor[28] = {0};
};
static_assert(sizeof(ShepardLookPacket) == 32, "ShepardLookPacket wire size");

// ME1/ME2 protocol 515 (ME1 v0.21.143, the 25 Nov session's H3: "P2 doesn't see the survey results P3 triggers"; DECISIONS 324106cf):
// a message the host's game showed from the galaxy map's planet events (BioSeqAct_ShowMessage), to every client. strRef = the
// message's string id (a client shows it in its own language), text = the host's text (shown if the client can't read the id).
// slot = the player whose action it answers (0 = the host's own). A client that showed the same message itself just now skips it.
namespace GalaxyNoticeKind {
    constexpr uint8_t Message = 0;     // a planet event's message box (a survey's result)
}
constexpr int kGalaxyNoticeTextLen = 120;
struct GalaxyNoticePacket {
    PacketType type = PacketType::GalaxyNotice;
    uint8_t kind = GalaxyNoticeKind::Message;
    uint8_t slot = 0;
    uint8_t reserved = 0;
    int32_t strRef = 0;
    char text[kGalaxyNoticeTextLen] = {0};
};
static_assert(sizeof(GalaxyNoticePacket) == 128, "GalaxyNoticePacket wire size");

// ME1/ME2 protocol 516 (ME1 v0.21.144, the 25 Nov session's G3: "turrets don't visibly fire on clients"; DECISIONS 324106cf): a host
// enemy started a power (ME1: a turret's TURRET_AntiTank_LR is one); the clients play it on their copy of that enemy as a fake (its
// impacts swallowed: the host's damage stays the truth). casterNetID/targetNetID = PortCombat ids (0 = none: the client aims it).
// v0.21.145 (me1-qa 001838: the turrets' target, the host's Mako, has no census id): flags name a party target instead; aim = where
// the cast aims (the target's location when the event gave none). reserved[0] = the squad id with kEnemyCastAtSquad.
constexpr uint8_t kEnemyCastAtVehicle = 0x01;   // a vehicle (the client's own copy of it: the nearest vehicle to aim)
constexpr uint8_t kEnemyCastAtShepard = 0x02;   // the host's Shepard
constexpr uint8_t kEnemyCastAtSquad = 0x04;     // a squadmate, id in reserved[0]
struct EnemyCastFxPacket {
    PacketType type = PacketType::EnemyCastFx;
    uint8_t flags = 0;
    uint8_t reserved[2] = {};
    uint32_t casterNetID = 0;
    uint32_t targetNetID = 0;
    float aimX = 0, aimY = 0, aimZ = 0;
    char powerName[kCastFxPowerName] = {0};
};
static_assert(sizeof(EnemyCastFxPacket) == 56, "EnemyCastFxPacket wire size");

// ME1 protocol 524 (v0.21.319, DECISIONS 22 Dec ~11:47, "Grenades should function the same for everyone."). The host's game owns every
// grenade, its damage and the count. State: where one is (10 a second in flight, 1 at rest; the first makes the copy); Blast: it went off
// at pos; Count: how many are left; Refused: id = GrenadeRefusal. Throw (C -> H): the client pressed its key, pos = its aim (its own
// grenade that is out goes off instead). ME2 and ME3 don't send or handle it.
enum class GrenadeOp : uint8_t { State = 0, Blast = 1, Count = 2, Refused = 3, Throw = 4,
                                 Arm = 5 };   // ME1 525 (v0.21.321), H -> C: slot's throw begins: play the arm movement on its body
enum class GrenadeRefusal : uint8_t { NotNow = 0, NoneLeft = 1 };
struct GrenadePacket {
    PacketType type = PacketType::Grenade;
    GrenadeOp op = GrenadeOp::State;
    uint8_t id = 0;                    // the host's number for this grenade
    uint8_t slot = 0;                  // whose it is
    uint8_t stuck = 0;                 // State: it stuck to something
    int8_t left = -1;                  // the squad's grenades, -1 unknown
    uint8_t reserved[2] = {};
    float pos[3] = { 0, 0, 0 };
    float vel[3] = { 0, 0, 0 };
};
static_assert(sizeof(GrenadePacket) == 32, "GrenadePacket wire size");

} // namespace ME3Coop

#pragma pack(pop)
