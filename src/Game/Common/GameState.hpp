#pragma once
// GameState: the read-only view of the game that non-game threads are allowed to see.
//
// The game thread publishes a GameSnapshot at the end of every tick. The overlay
// (render thread) and anything else outside the game thread read a copy of it and never
// touch engine memory. User actions from the overlay go back through
// EngineBridge::QueueGameThreadTask().

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "Network/PacketDefs.hpp"

namespace ME3Coop {

// Feature switches, editable from the overlay. Plain atomics: safe from any thread.
// The mod's ping key as shipped. ME1 v0.21.322 (the user, 22 Dec): B there, since G is ME1's own grenade key (free in all of ME1's default binds).
#if ME_GAME == 1
constexpr uint32_t kDefaultPingKey = 'B';
#else
constexpr uint32_t kDefaultPingKey = 'G';
#endif
struct CoopSettings {
    std::atomic<bool> enemyAuthority{true};      // client: puppet enemies from host snapshots
    std::atomic<bool> hideOrphanEnemies{true};   // client: hide enemies the host does not have
    std::atomic<bool> enemyStandIns{ME_GAME == 3};   // v0.15.0 client: stand-ins for host enemies that never spawned here (v0.20.62: off by default in the ports, D3)
    std::atomic<bool> autoFollowMap{true};       // client: follow the host into missions through its save
    std::atomic<bool> autoLoadHostSave{true};    // client: load the host's save by itself (join, mission follow)
    std::atomic<bool> kismetSync{true};          // client: run the host's Kismet events in missions
    std::atomic<bool> hostRevive{true};          // v0.4.9: the host goes down instead of dying; co-op players revive
    std::atomic<bool> medigelRevive{true};       // v0.5.0: clients get Unity (medi-gel) on their wheel while the host is down
    std::atomic<bool> downedRagdoll{true};       // v0.5.0: a downed Shepard falls (ragdoll) on every machine
#if ME_GAME == 3
    std::atomic<int> bleedOutSeconds{60};        // v0.6.0: a downed host dies after this long without a revive (0 = never)
#else
    std::atomic<int> bleedOutSeconds{45};        // v0.19.1 (R5, user decision 2026-10-20): 45 s in ME1/ME2
#endif
    std::atomic<bool> noPauseInCoop{true};       // v0.4.5: menus, wheels and focus loss don't pause the world (ME3 MP rules)
    std::atomic<bool> streamingSync{true};
    std::atomic<bool> doorSync{true};
    std::atomic<bool> cinematicMirror{true};
    std::atomic<bool> dialogueMirror{true};
    std::atomic<bool> powerHotkeys{true};        // Alt+1..Alt+4 on clients
    std::atomic<bool> autoFetchHostSave{true};   // client: download the host's save when the host loads one
    std::atomic<bool> menuOnSessionEnd{true};    // client: back to the main menu when the session ends
    std::atomic<bool> useHostDifficulty{true};   // client: play on the host's difficulty (v0.6.0)
    std::atomic<bool> hideClientWheel{true};     // client: hide the reply wheel in the host's conversations (v0.6.0)
    std::atomic<bool> showNameTags{true};        // v0.6.0: name over each other player's character
    std::atomic<bool> showHealthRows{true};      // v0.6.0: health/shield row per player (top right)
    // v0.6.0 (item 15) key bindings, from ME3LECoop.ini (Util/KeyNames.hpp packing: VK | Alt<<8 | Ctrl<<9 |
    // Shift<<10). Defaults avoid the game's own binds (BioInput: middle mouse = Cover Turn).
    std::atomic<uint32_t> keyOverlay{0x7A};                  // F11
    std::atomic<uint32_t> keyOverlay2{0x2D};                 // Insert
    std::atomic<uint32_t> keyUse{1u << 16};                  // v0.11.1: kKeyFollowGame ("Game": the game's own action key): loot pickups
    std::atomic<uint32_t> gameActionKey{0x20};               // v0.11.1: the key the game binds to PC_Action (LootSync reads it; default Space)
    std::atomic<uint32_t> keyPing{kDefaultPingKey};
    std::atomic<uint32_t> keyChat{0x0D};                     // Enter
    std::atomic<uint32_t> keyHubAccept{0x76};                // v0.18.2 (P6): F7, host: accept a co-op player's hub use (the game binds no F7)
    std::atomic<uint32_t> keyHubDecline{0x77};               // F8: decline it
    std::atomic<uint32_t> keySquadMenu{'K'};                // v0.18.5 (S1): the squad menu (K: unbound in every ME3 mode)
    std::atomic<uint32_t> keyPower[4] = { {'1' | (1u << 8)}, {'2' | (1u << 8)}, {'3' | (1u << 8)}, {'4' | (1u << 8)} };   // Alt+1..4
    std::atomic<bool> showRemoteFiring{true};               // v0.7.0: replay other players' shots on their characters
    std::atomic<bool> showRemoteCover{true};                // v0.10.0: other players' characters take cover where they do
    std::atomic<bool> stillRemoteHeads{true};               // v0.10.0 item 6.6: other players' characters stop turning their head to your camera
    std::atomic<bool> matchShepardCamera{true};             // v0.7.0: client: Shepard's camera distance on the possessed squadmate
    std::atomic<int> squadCameraHookPct{130};               // v0.7.1: squadmate camera hook scale vs Shepard's (Cowork: x1.3 pulls back/up)
    std::atomic<bool> snapSquadYaw{true};                   // v0.8.1: possessed squadmate faces where you look every frame (Cowork R5)
    std::atomic<bool> walkaroundBodies{true};               // v0.7.0: Normandy: everyone walks own Shepard, others shown as bodies
    std::atomic<bool> walkaroundHubs{true};                 // v0.8.0 item 28: also in the Citadel hubs
    std::atomic<bool> walkAsSquadmate{true};                // v0.18.1 (user decision 2026-10-18): a client sees itself as its squadmate there
    std::atomic<bool> galaxyView{true};                     // v0.8.0 item 29: clients see where the host is on the galaxy map
    std::atomic<bool> plotSync{true};                       // v0.9.0 (5.3): plot variables follow the host during a session
    // v0.9.0 (5.5) blockShipUses replaced in v0.18.2 (P6, user decisions 2026-10-19 17:45): a client's own uses in hubs.
    // 0 sorted (default): local ones run here, story and mission ones go to the host with a prompt; 1 all off (the old
    // rule: elevators, doors, lifts, ladders, stairs and stores only); 2 off (every use runs here, as without the mod).
    std::atomic<int> hubUseMode{0};
    std::atomic<bool> hostOnlyTriggers{true};               // v0.11.0: client: Shepard-only story triggers fire only from the host
    std::atomic<bool> storyBorrow{true};                    // v0.13.0 (stage 9 §1), host: hand a player's squadmate to the story when it needs it
    std::atomic<bool> clientPurchases{true};                // v0.14.0 (stage 9 F1), host: clients' store purchases are bought by the host for the squad
    std::atomic<bool> introCoop{true};                      // v0.14.0 (stage 9 F3), host: clients play the mission intro; v0.18.2 (P8): on, hard hold (experimental)
    // v0.12.0 (stage 8): Steam networking (optional; ENet/IP always works).
    std::atomic<bool> steamNetworking{true};                // use Steam when it is running (host listens, client can join by Steam ID)
    std::atomic<bool> hostAlsoOnIp{true};                   // host: also listen on LAN/IP (ENet) while on Steam
    std::atomic<bool> steamJoinable{true};                  // host: rich presence so Steam friends see and join the session
    std::atomic<bool> dialogueVoting{true};                 // v0.10.0: clients vote on replies; majority picked after voteSeconds. v0.18.2 (P7): on by default, plain 1-6 in conversation mode
    std::atomic<int> voteSeconds{5};                        // 10 until 27 Dec 2026 (user decision)
    std::atomic<bool> hotbarSquadPowers{true};              // v0.17.0 (P6): client hotbar shows the controlled squadmate's powers
    std::atomic<bool> powerSync{true};                      // v0.7.0 item 20: host re-casts client powers; ragdolls mirrored
#if ME_GAME == 3
    std::atomic<bool> powerCastFx{true};                    // v0.18.4 D1: show other players' (and the host's squad's) casts
#endif
    std::atomic<bool> mirrorInterrupts{true};               // v0.8.0 item 23: host's mid-line interrupts happen on clients too
    std::atomic<bool> squadVoices{true};                    // v0.8.0 item 31: host: player squadmates call out powers, weapon swaps
    std::atomic<bool> sharedLoot{true};                     // v0.8.0 item 26: clients pick up medi-gel, credits, grenades, weapons for the party
    std::atomic<bool> syncMelee{true};                      // v0.8.0 item 27: client melee plays on the host; enemy grabs reach the client
    std::atomic<int> extraEnemyPct{0};                      // v0.8.0 item 30 (host): chance per spawner enemy to add one more (0 = off)
    std::atomic<int> extraEnemyMinPlayers{3};               // ... only with at least this many players in
    std::atomic<bool> padEnabled{true};                      // XInput controller 0..3, first connected
    std::atomic<uint32_t> padUse{0x1000};                    // A (the game's action button): loot pickups
    std::atomic<uint32_t> padPing{0x0001};                   // D-pad up (free in gameplay)
    std::atomic<bool> chatEnabled{true};         // v0.6.0: Enter opens the chat line
    std::atomic<bool> showNetStatsHud{false};    // v0.6.0: one-line ping/loss per player in a corner
    std::atomic<bool> me3Style{true};            // v0.10.0 item 6.7: ME3-styled overlay (off = the v0.9 blue theme)
    std::atomic<bool> menuHint{true};            // v0.10.0 item 6.7: "Co-op: F11" hint on the main menu while the overlay is hidden
    // v0.6.0 enemy scaling (host, off by default): percent of the game's own values.
    std::atomic<bool> enemyScaling{false};
    std::atomic<int> enemyHealthPct{130};
    std::atomic<int> enemyDamagePct{100};
    // v0.18.6 (WORKLIST_2026-10-21 D-b, ME3, host): players' squadmates get their health back this long after the last
    // hit (the game: 3 s), refilling over this long (0 = at once, as the game does). Shields keep the game's regen.
    std::atomic<int> squadRegenDelaySec{12};
    std::atomic<int> squadRegenRefillSec{10};
    // v0.18.10 (WORKLIST_2026-10-23 B4 / S6, ME3, host): co-op players may learn powers beyond their squadmate's own (the
    // game's power classes), at most this many per squadmate. 12 Nov (DECISIONS ad429ccc): on by default
    std::atomic<bool> extraPowers{true};
    std::atomic<int> extraPowerMax{2};
    std::atomic<bool> requireMatchingMods{false}; // host: reject clients whose mods differ (v0.6.0)
    std::atomic<bool> shareLogWithClients{true};  // host: a client's log bundle may include our log (v0.6.0)
    std::atomic<bool> coopSavesApart{false};      // client: downloaded host saves go to Save\ME3\Coop_<career> (v0.6.0, experimental)
};

// v0.6.0 (roadmap stage 1 item 8): one row per player for the name tags and the health rows. Head
// position and the camera POV are copied on the game thread; the render thread projects them.
// v0.10.0 (stage 6, rest of item 25): one power of our squadmate for the overlay's rank buttons.
struct SquadPowerRow {
    std::string power;                           // PowerName FName (what the host needs)
    std::string label;                           // without the SFXPower_ prefix
    int rank = 0;
    int nextCost = -1;                           // -1: maxed or unknown
    bool locked = false;                         // squadmate level too low for rank 1
    bool passive = false;
    std::string picture;                         // v0.19.117 (ports): the picture cache key of its icon ("" = none)
    // v0.21.13 (B3, the ports' squad menu in ME3's layout): the game's own text, where the game has it ("" = none). Cells: the
    // rank track as the squad screen draws it (ME2: ranks 1-3 and the two rank-4 evolutions, evo 1/2; ME1: one per rank)
    std::string name, desc;
    struct Cell { std::string name, desc; int rank = 0; int evo = 0; };
    std::vector<Cell> cells;
    int evolved = 0;                             // the evolution taken (0 none, 1 A, 2 B)
};

// v0.13.0 (stage 9 §3): one weapon group of our squadmate's loadout for the overlay.
struct LoadoutGroupRow {
    int group = 0;
    std::string current;                         // loadout name ("" = the game's default)
    std::vector<std::string> options;            // owned weapons the host offers for this group
};

// v0.19.71 (ME2; user decision 5 Nov: every game its own squad menu): one outfit of our squadmate (the ports' squad menu).
// v0.20.49 (ME1): one upgrade slot of an item our squadmate has (the squad menu's Mods tab); strings are "<key>|<shown>"
struct SquadModRow {
    int group = 0;
    std::string item;
    int slot = 0;
    std::string slotLabel;
    std::string current;
    std::vector<std::string> options;
};

struct SquadOutfitRow {
    int id = 0;
    std::string label;
    bool unlocked = false;
    bool current = false;
};

struct HudPlayer {
    uint8_t slot = 0;
    std::string name;                            // player name ("Player N" if unknown)
    std::string squad;                           // "Shepard" or the claimed squadmate
    bool me = false;
    bool hasVitals = false;
    float health = 0, healthMax = 0, shields = 0, shieldsMax = 0;
    bool downed = false;
    bool hasHead = false;                        // world position of the head (not for our own pawn)
    float headX = 0, headY = 0, headZ = 0;
};

// v0.6.0 (items 9-10): pings and chat lines, newest last.
struct HudPing {
    std::string who;
    uint8_t kind = 0;                            // PingKind
    float x = 0, y = 0, z = 0;
    float ageSeconds = 0;
};
struct HudChatLine {
    std::string who, text;
    float ageSeconds = 0;
    bool system = false;
};

// v0.6.0 (item 12): one row per player, from the host's measurements.
struct HudNetStat {
    uint8_t slot = 0;
    std::string name;
    int rttMs = 0;
    float lossPct = 0;
    int snapshotsPerSec = 0, transformsPerSec = 0;
};

struct RosterEntry {
    SquadmateID id = SquadmateID::None;
    std::string name;
    std::string role;
    bool available = false;
    uint8_t claimedBySlot = 0xFF;                // 0..2, 0xFF = unclaimed
};

struct GameSnapshot {
    // Engine
    bool gameThreadAlive = false;
    bool hooked = false;
    std::string mapName = "None";
    bool inGame = false;
    bool inMission = false;
    bool inCinematic = false;
    bool fullScreenGui = false;                  // C6: a full-screen game screen (elevator console, galaxy map, store, squad screen)

    // Network
    int role = 0;                                // NetRole as int
    bool connected = false;
    uint8_t mySlot = 0;
    uint32_t rttMs = 0;
    bool slotConnected[kMaxPlayers] = { true, false, false };
    uint64_t rejectedPackets = 0;

    // Squad
    std::vector<RosterEntry> roster;
    SquadmateID claims[kMaxPlayers] = {};
    bool possessing = false;                     // client controls its companion right now
    std::string possessionStatus;

    // Save sync
    std::string hostSaveCareer;
    std::string hostSaveFile;
    uint32_t hostSaveAgeSeconds = 0;
    std::string lastReceivedSave;
    bool hostSaveKnown = false;                  // client: host told us its save
    bool hostSaveHaveCopy = false;               // client: our copy matches the host's
    bool hostSaveLoadedHere = false;             // client: we are playing that save

    // Combat / authority
    int enemiesTracked = 0;                      // host: in snapshot; client: matched
    int enemiesUnmatched = 0;                    // client: host entries with no local pawn
    int enemiesOrphaned = 0;                     // client: local pawns the host does not have
    uint32_t damageReportsSent = 0;
    uint32_t damageReportsApplied = 0;
    std::vector<std::string> myPowers;
    std::string lastPowerResult;
    PlayerVitalsEntry myVitals{};
    bool myDowned = false;
    float selfUpSeconds = -1.0f;                 // client, down where the host can't help: seconds until we get up by ourselves, -1 none
    bool selfBar = false;                        // v0.19.113 (ME2, 3 Nov C6, user yes 6 Nov): our squadmate's own shield/health bar
    bool hostDowned = false;                     // v0.4.9: the host's Shepard is down (host and clients)
    bool medigelReady = false;                   // client: Unity is on our power wheel (v0.5.0)
    float reviverDistance = -1.0f;               // host while down: nearest co-op player still up, units
    float bleedOutSeconds = -1.0f;               // v0.6.0: downed host's seconds left (host and clients), -1 none
#if ME_GAME != 3
    float reviveHoldProgress = -1.0f;            // v0.19.1 (R5): client: holding Use next to the downed host, 0..1 (-1 not)
#endif
    int squadMedigel = -1;                       // v0.6.0: host's medi-gel (host: own, client: mirrored)
    std::string hostSpecialSection;              // v0.7.0 item 21: client: "Atlas mech" etc. while the host is in one
    std::string hostSpecialTitle;                // ME2 v0.21.280: the banner's title instead of "The host is in a special section (...)"
    std::string hostSpecialLine;                 // ME1 v0.20.113 (D2): the ports' banner line in it ("" = "You're watching...")
    std::string grabbedBy;                       // v0.8.0 item 27: client: an enemy holds our squadmate
    std::string hostGalaxy;                      // v0.8.0 item 29: client: where the host is on the galaxy map
    std::string galaxyTitle;                     // v0.19.152 (the ports' helm): the galaxy box's title ("" = "HOST ON THE GALAXY MAP")
    std::string downedPlayers;                   // v0.9.0 (5.1): other players who are down (not the host), "Bob, Alice"
    std::string squadLost;                       // v0.9.0 (5.2): client: why our squadmate was released ("" = none)
    std::string storyBorrow;                     // v0.13.0 (stage 9 §1): client: "Kaidan is needed by the story" ("" = none)
    bool storyHostInScene = false;               // v0.15.0: client: the host is in a cutscene or conversation (no take-back)
    // v0.18.34 (WORKLIST_2026-10-31b, the user: everything the mod would put in the chat is a pop-up): the one notice shown now
    // (v0.21.32: every game; ME1's PortGame::ShowNotice fills it in the ports)
    std::string noticeTitle, noticeText;
    float noticeFrac = -1.0f;                    // time left 0..1; -2: a wait (a moving bar until it ends); -1: none
    std::string screenCoverTitle, screenCoverText;   // v0.21.124 (ME1 H5): a large box over a dimmed screen while set (ports only)
    std::string storePurchase;                   // v0.14.0 (stage 9 F1): client: the purchase line ("press Buy again", "bought ...")
    std::string introLine;                       // v0.14.0 (stage 9 F3): mission intro progress (host: who is ready; client: its step)
    bool introCover = false;                     // v0.18.2 (P8): client: cover our squad screen (the host picks)
    bool introStartWithout = false;              // v0.18.2 (P8): host: offer "Start without them" (held 30 s)
    std::string hubPrompt;                       // v0.18.2 (P6): host: "Player 2 wants to ...: F7 accept, F8 decline (12 s)"
    std::string hubSceneLine;                    // v0.18.2 (P6): client: "Host is talking to Traynor" (not watching)
    std::string hubWaitLine;                     // v0.18.15: client: "Waiting for the host..." / the host's answer for 5 s
    bool hubWaiting = false;                     // v0.18.16: hubWaitLine is the open request (not the answer)
    float hubPromptFrac = -1.0f;                 // v0.18.16: host: the prompt's time left, 0..1 (-1: no prompt)
    std::string hubPromptAccept, hubPromptDecline;   // v0.18.16: host: the keys' names (F7, F8)
    std::string hubPromptWhat;                   // v0.18.16: host: "Player 2 wants to ..." without keys and seconds
    std::string rejoinLine, rejoinKey;           // D34: client: shut out of the host's fight: the offer and its key ("" = none)
    std::string sceneLoadLine;                   // v0.18.15 (L6.2): client: a host scene waits for its level here
    std::vector<std::string> voteLines;          // v0.10.0 voting: client: the replies with their keys; host: who voted for what
    float voteSecondsLeft = -1.0f;               // host: until the majority is picked (-1: no open vote)
    int myVote = -1;                             // client: our vote on the open wheel
    std::vector<SquadPowerRow> mySquadPowers;    // v0.8.0 item 25 (rows since v0.10.0): client: our squadmate's powers
    int myTalentPoints = -1;                     //   unspent points (-1: not controlling a squadmate)
    std::string squadUpgradeStatus;
    std::vector<LoadoutGroupRow> loadoutGroups;  // v0.13.0 (stage 9 §3): client: our squadmate's weapon groups (empty: none yet)
    std::string loadoutSquad, loadoutStatus;
    std::vector<SquadOutfitRow> squadOutfits;    // v0.19.71 (ports): client: our squadmate's outfits (empty: none / not supported)
    std::vector<SquadModRow> squadMods;          // v0.20.49 (ME1): client: our squadmate's upgrade slots (empty: none / not supported)
    std::vector<LoadoutGroupRow> squadGear;      // v0.19.72 (ports): client: our squadmate's loadout per group, as the host sent it
    std::vector<std::pair<std::string, std::string>> weaponShown;   // v0.19.146 (ME2): {weapon name in squadGear/loadoutGroups, the game's own name}
    std::vector<std::pair<std::string, std::string>> itemPictures;  // v0.21.139 (ME1 J5): {item string in squadGear/squadMods, "<picture key>\t<maker key>"}

    // Narrative (client view of the host's conversation)
    bool dialogueActive = false;
    std::string dialogueSubtitle;
    std::vector<std::string> dialogueReplies;
    int dialogueSelected = -1;

    std::string probeStatus;                     // Diagnostics: walkaround body probe

    // v0.6.0 HUD (names, health rows)
    std::vector<HudPlayer> hudPlayers;
    bool camValid = false;
    float camX = 0, camY = 0, camZ = 0, camFov = 70.0f;
    int32_t camPitch = 0, camYaw = 0, camRoll = 0;
    std::vector<HudPing> pings;                  // v0.6.0 item 9
    std::vector<HudChatLine> chat;               // v0.6.0 item 10 (last 8)
    std::vector<HudNetStat> netStats;            // v0.6.0 item 12 (empty until the host's first table)
    int rxSnapshotsPerSec = 0;                   // v0.6.0: client, measured locally

    std::string sessionWarning;                  // v0.6.0: e.g. mods differ (both overlays, amber)
    std::string statusMessage;
};

class GameState {
public:
    static GameState& Get();

    CoopSettings& Settings() { return m_settings; }

    // Game thread only: fills a snapshot from all subsystems and publishes it.
    void PublishFromGameThread();

    // Any thread.
    GameSnapshot Read() const;
    void SetStatus(const std::string& msg);      // also logged
    // v0.18.34 (WORKLIST_2026-10-31b I2): the latest status and how many were set so far (a repeat counts too)
    uint32_t StatusSeq(std::string* text) const;
    // v0.6.0: a standing warning per slot (host: about that client; client: slot 0 = from the host).
    void SetWarning(uint8_t slot, const std::string& text);
    void ClearWarnings();
    // v0.6.0: overlay keyboard state, written by the render/window threads, read by the game thread.
    std::atomic<bool> overlayVisible{false};
#if ME_GAME == 3
    std::atomic<bool> blockConversationInput{false};   // v0.18.4 (S3.1): a client in a conversation the host runs: no wheel clicks
#endif
    // v0.19.70 (ME2 Code; user decision 5 Nov ~10:20, every game gets its own squad menu): the squad menu state in every game.
    // v0.18.5 (WORKLIST_2026-10-20c S1): the co-op squad menu. Window thread opens/closes it (its key, Escape), the
    // render thread draws it and closes it from its button, the game thread holds the squadmate still while it's open.
    std::atomic<bool> squadMenuOpen{false};
    std::atomic<int> squadMenuTab{0};            // 0 Gear, 1 Abilities, 2 Outfits, 3 Mods (v0.20.49): the tab shown last
    std::atomic<int> squadMenuTabRequest{-1};    // a tab to switch to (the overlay's buttons, probes); the render thread takes it
    std::atomic<int> squadMenuPowerRequest{-1};  // v0.21.13 (ports): a power row to show in the Abilities pane (probe squadmenu power)
    std::atomic<bool> chatOpen{false};

private:
    GameState() = default;
    CoopSettings m_settings;
    mutable std::mutex m_mutex;
    GameSnapshot m_snapshot;
    std::string m_status = "Ready. Host a session or join one.";
    uint32_t m_statusSeq = 0;
    std::string m_warnings[kMaxPlayers];
};

} // namespace ME3Coop
