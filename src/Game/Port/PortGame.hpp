#pragma once
// v0.19.0 (user request 2026-10-19: leave ME3 alone, build ME1 & ME2 to the ME3 mod's scope): what the shared ME1/ME2
// co-op modules in src/Game/Port ask of a game. Each port game implements this in src/Game/<game>/PortGame<game>.cpp;
// health, AI, saves, damage and the rest of the engine helpers are EngineBridge members (src/Game/<game>/
// EngineBridgeGame.cpp), as in ME3.
//
// Squadmate ids: 1..N per game (the SquadmateID byte on the wire, cast); 0 = none. ME3's SquadmateID names mean
// nothing in these builds: the handshake's game id keeps the games apart.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "EngineBridge.hpp"
#include "Network/PacketDefs.hpp"

namespace ME3Coop {
namespace PortGame {

// ---- Squad -----------------------------------------------------------------------------------------------------
struct SquadInfo {
    uint8_t id = 0;
    const char* name = "";
    const char* role = "";
    const char* tags[3] = {};       // Actor.Tag values (lower case, number 0)
};
const std::vector<SquadInfo>& SquadTable();
const SquadInfo* Info(uint8_t id);
uint8_t IdFromName(const std::string& name);          // "garrus" / "Garrus" / "3" -> id (0 if none)
// The player's squad object (BioWorldInfo.m_playerSquad) and its member pawns, Shepard included (game thread).
UObject* PlayerSquad();
std::vector<APawn*> SquadMembers();
// Which squadmate a pawn is (0 = not a squadmate): tag + class rules of the game (ME2: Samara vs Morinth).
uint8_t Identify(APawn* pawn);
// A pawn the game counts as the player's party (Shepard or a squadmate), for the host's enemy snapshot.
bool IsPartyPawn(APawn* pawn);
// Where no squad follows (the Normandy), the squadmates stand around as their own pawns. One a client may control there:
// a squadmate with its henchman AI (ME2: SFXAI_Henchman, as in run 000086; ME1: BioAI_Henchman, which ME1's Normandy
// squadmates don't have: possessing one with the crew's plain BioAiController hung ME1, run 000083).
bool IsHubSquadmate(APawn* pawn);
// v0.19.1 (WORKLIST_2026-10-20 R2): a game whose hub squadmates can't be possessed (ME1: the Normandy crew's plain
// BioAiController hung the game, row P13) shows a client as its squadmate with a body instead: the real pawn, frozen and
// moved to the client's own (hidden) Shepard every tick. IsHubBody: such a pawn here.
bool HubBodyMode();
bool IsHubBody(APawn* pawn);
// v0.20.45 (ME1 F3): in ME1's hubs a client's Shepard is its own hidden walker, so the host had no body on a client's screen. A
// copy of our Shepard (spawned from its archetype with our actor type, as probe "shepcopy") stands for the host there, moved to
// the host's transform; its own light environment lights nothing (E62-1/E62-2), so its parts take lightFrom's. want = false
// hides it; a new world drops it. ME2: not in hubs (its hub squadmates are possessed), but see FallbackHostBody.
void HostBodyTick(bool want, const FVector& pos, const FRotator& rot, const FVector& vel, APawn* lightFrom);
APawn* HostBody();
// v0.21.122 (ME2, DECISIONS 15 Dec ~08:00, the Arrival fallback): a game that registers true gets the host body outside ME1's hub
// mode too: on a client playing its own Shepard as the fallback (the host has no squad there, LocalShepard() is our player pawn), so
// the host's Shepard has a body on that screen. PortSquad::HostBodyTick decides when. ME1 doesn't register (false).
void RegisterFallbackHostBody(bool on);
bool FallbackHostBody();
// v0.21.141 (ME2, me2-qa 003260, Arrival's BioP_ArvLvl2: the host has no squad there, so InMission is false and enemy authority was
// off: each screen ran its own guards, 'census 4 vs 6' and 'DIVERGE ... hidden host=0 client=1'): a map where the host fights
// with no squad. PortCombat and PortCensus run there as in a mission. A game registers its test; ME1 doesn't (false).
using SoloCombatMapFn = bool (*)();
void RegisterSoloCombatMap(SoloCombatMapFn fn);
bool SoloCombatMap();
// v0.19.67 (ME2; ME3 v0.18.57 X1, user decision 4 Nov: "if it is a mission start/briefing it should pull the player in regardless
// of location"; carried to ME2 by the 5 Nov back-port decision): a hub conversation whose op lies in such a level (its package name)
// is sent to every player, however far (PortScenes::HubNearSlots). ME1: none yet (false).
bool IsBriefingLevel(const std::string& level);

// ---- Possession --------------------------------------------------------------------------------------------------
// What has to happen to a squadmate before PlayerController.Possess and after the hand-back (ME2: its AI off with
// EnableAI(false, 64) first, or the game crashes; ME1: nothing, Possess works as is).
void BeforePossess(APawn* pawn);
void AfterHandBack(APawn* pawn);
// Put a squadmate back into the player's squad (BioBaseSquad.AddMember): ME2 drops it when the PlayerController hands it
// back (run 000096). Returns the member index, -1 if refused.
int RejoinSquad(APawn* pawn);
// The squad's experience (ME1: BioPlayerSquad.GetPlayerSquadExperience, kills grant it; ME2 grants XP per mission: -1).
int SquadXP();
// The actor type a pawn was made with (ME2 BioPawn.PawnType, ME1 its behavior's m_oActorType): Actor.Spawn's pActorType.
UObject* ActorTypeOf(APawn* pawn);
// v0.19.1 (WORKLIST_2026-10-20 R5, user decision 2026-10-20: a co-op revive of the host): the squad's medi-gel, through
// the player pawn's behavior (BioPawnBehavior.GetMediGel / AdjustMediGel; ME1 a float pool, ME2 a count). -1: unknown.
float SquadMedigel();
bool SpendMedigel(float amount);
// The PC key of the game's own action/Use command, for "follow the game" key settings (ME1 E, ME2 Space by default).
uint32_t DefaultUseKey();
// R5: the game over for the host's Shepard, the game's own way. ME1: BioWorldInfo.EndGame (what BioPlayerSquad.OnDeath
// runs; BioPawn.Died on the player drops the controller first, so OnDeath never reached the squad and the game went on
// without a pawn, 000120). ME2: false (BioPawn.Died gives the "Critical Mission Failure" screen, 000119).
bool EndGameFor(APawn* shepard);
// Whether a pawn can be selected (talked to, used) here. Our Shepard, while it mirrors the host's, must not be: in ME1 it
// showed "John Shepard / Talk" to the client controlling a squadmate (RESEARCH_LE1 B6). Off saves the pawn's own flags,
// on puts them back. ME2: nothing to do.
void SetSelectable(APawn* pawn, bool selectable);
// v0.20.35 (WORKLIST_2026-11-03 F2: Kaidan's hub body slid in his station pose): whether a hub body stands in an action station
// (ME1: BioActorBehavior.m_bInActionStation), and asking it to leave (m_nLeaveActionStation = 1 exit, 2 combat exit). ME2: none.
bool InActionStation(APawn* pawn);
bool LeaveActionStation(APawn* pawn, int how);
// v0.19.10 (overnight Track 3 item 7, the user's 21 Oct decision D-b as ME3 v0.18.6): a player's squadmate gets its
// health back slower. The game's health regen of a squadmate, if it has one the mod can steer: ME2's
// SFXModule_DamageParty (HealthRegenRate = fraction of the max per second, bHealthRegenerates, TimeLastHurt). ME1: false
// (its health only comes back through gear/talent regen stats and medi-gel; nothing to slow down the same way).
struct RegenState {
    UObject* module = nullptr;      // the object the values live on
    float rate = 0;                 // max health per second, as a fraction
    bool regenerates = false;
    float timeLastHurt = 0;         // game time of the last hit that reached health
};
bool ReadRegen(APawn* pawn, RegenState& out);
bool WriteRegen(UObject* module, float rate, bool regenerates);
// v0.19.13 (WORKLIST_0400 Q1): a regen talent outside that module (ME2 SFXGameEffect_Regeneration: Grunt) held at 0 while
// the co-op rule steers the pawn (hold), its own value back (release). Returns how many effects changed. ME1: 0.
int HoldEffectRegen(APawn* pawn, bool hold);

// ---- Loot (v0.19.12, overnight Track 3 item 1) -------------------------------------------------------------------
// The class of the game's one-use pickups whose award the host should make: ME2 "SFXTreasureUseModule" (credits,
// salvage, medi-gel, heavy ammo, probes; its OnUsed ignores who used it). ME1: nullptr (its loot is BioContainer's loot
// screen on the party inventory, not a one-call award; not built).
const char* LootClassName();
struct LootInfo {
    AActor* owner = nullptr;        // the pickup actor the module belongs to
    int percent = 0;                // what's left to give (ME2 ResourcePercent; 0 = taken)
    int type = -1;                  // the game's treasure type
    bool targetable = false;
};
bool ReadLoot(UObject* module, LootInfo& out);
#if ME_GAME == 1
void ForgetLoot(UObject* module);   // v0.21.372: a container seen for the first time: nothing remembered from an earlier one at its address
#endif
const char* LootTypeName(int type);
bool TakeLoot(UObject* module, APawn* user);   // host: the game's own award (OnUsed)
bool HideLoot(UObject* module);                 // a copy taken elsewhere: empty and unselectable (SetTargetable(false))

// ---- Powers ------------------------------------------------------------------------------------------------------
struct PowerInfo {
    Sdk::FNameRaw name{};
    std::string label;              // the FName as text
    float rank = 0;                 // ME2 rank; ME1: 1 when usable
    float cooldown = 0;             // seconds left
    bool passive = false;
    bool suppressed = false;        // v0.21.21 (ME1): the game holds it off (BioPower.m_nSuppressedCount > 0); ME2 never sets it
};
std::vector<PowerInfo> PowersOf(APawn* pawn);
// v0.21.32 (ME1, the 17 Nov H4 decision: "clear prompts on both screens"): an on-screen notice box (ME3's notice, GamePopup) for
// `ms` milliseconds from now; an empty text clears it. Game thread.
void ShowNotice(const std::string& title, const std::string& text, double ms);
// v0.21.124 (ME1, the 25 Nov H5 decision b40fbc57: the automatic landing covers both screens): a large box over a dimmed screen
// ("CLOSING MAP" / "AUTOLAND IN PROGRESS") until cleared with an empty title. Game thread.
void SetScreenCover(const std::string& title, const std::string& text);
// v0.21.133 (ME1 K2, the 25 Nov session: "vertical aim isn't synced"): the sender's aim pitch (rotator units) for the puppet transform
// applied next (PortSquad sets it around ApplyPuppetTransform; the game's EngineBridge reads it). Game thread.
void SetPuppetAimPitch(bool have, int32_t pitch);
bool PuppetAimPitch(int32_t& out);
// The host orders `caster` (a squadmate) to use a power at `target` (may be null): the game's squad order path.
// `why` explains a refusal.
bool OrderPower(APawn* caster, const Sdk::FNameRaw& power, AActor* target, std::string* why);
// Squad ranks the squad screen's way (ME2: SFXPowerLevelUpHelper; ME1: not supported, false / a reason). RankRows: the
// wheel powers with their rank and the next rank's cost (-1: maxed or locked), and the unspent points. BuyRank: one
// rank of `power` (its PowerName); the step to rank 4 is ME2's evolution and needs evo 1 or 2. "" = bought.
// v0.19.117 (ME2, the user's decision 7 Nov): picture = the picture cache key of the power's icon ("" = none; ME1 none)
// v0.21.13 (B3): name/desc/cells/evolved are the game's own text for the squad menu (optional; empty = the menu shows ranks only)
struct RankCell { std::string name, desc; int rank = 0; int evo = 0; };
struct RankRow {
    std::string power; int rank = 0; int nextCost = -1; bool locked = false; bool passive = false; std::string picture;
    std::string name, desc; std::vector<RankCell> cells; int evolved = 0;
};
bool RankRows(APawn* pawn, std::vector<RankRow>& rows, int& points);
std::string BuyRank(APawn* pawn, const std::string& power, int evo, int& pointsAfter);
// v0.19.18 (ME2 WORKLIST_2026-10-27b item 1): a squadmate's unspent points, read and set, so a client's copy takes the
// host's rank result whatever its own points were (the host is the authority). A game that has them registers the pair
// at start-up (ME2: BioPawn.TalentPoints; ME1 since v0.20.5: BioAttributesPawnParty.m_TalentPoints).
struct PointsAccess {
    int (*get)(APawn* pawn);              // -1: not a squadmate with points
    void (*set)(APawn* pawn, int points);
};
const PointsAccess* GetPointsAccess();
void RegisterPointsAccess(const PointsAccess* access);
// v0.20.57 (ME1 review O2: other players' weapon switches weren't shown in ME1): what a pawn holds, as PortSquad's
// CompanionWeapon text, and taking it. A game whose weapon class names tell its weapons apart registers nothing (ME2: the
// class name, EngineBridge::WeaponClassName / EquipWeaponByClass). ME1 (every ranged weapon a BioWeaponRanged) sends its
// quick slot ("slot:<0..3>": pistol, shotgun, assault rifle, sniper rifle; SquadMenuLE1.cpp).
struct WeaponSupport {
    std::string (*held)(APawn* pawn) = nullptr;                      // "" = nothing known
    bool (*take)(APawn* pawn, const std::string& weapon) = nullptr;  // false = it has no such weapon (yet)
    // v0.19.140 (ME2 QA 001039: the host's replay of a client's Blackstorm shot fired a live singularity that damaged enemies):
    // false = a copy's shots of this weapon aren't replayed (ME2's heavy weapons fire real projectiles). nullptr: all replayed.
    bool (*replayable)(UObject* weapon) = nullptr;
};
const WeaponSupport* GetWeaponSupport();
void RegisterWeaponSupport(const WeaponSupport* support);
// v0.20.63 (ME1 review O3: other players' cover): movement flags a game adds for a pawn it sends (InCover, Crouched), and what its
// copy does with a player's flags (ME1: crouches for a crouch or low cover; CoverLE1.cpp). A game registering none sends only Downed.
struct CoverSupport {
    uint16_t (*flags)(APawn* pawn) = nullptr;
    void (*apply)(APawn* copy, uint16_t flags) = nullptr;   // every frame a copy is moved; act on changes only
};
const CoverSupport* GetCoverSupport();
void RegisterCoverSupport(const CoverSupport* support);
// v0.20.113 (ME1 D2, the Mako gunner seat): a game with a seat for co-op players in the host's special section. A client then
// shows the special-section banner with `line()` as its text ("" = the default "You're watching..."). A game registering none
// shows no banner, as before (ME2's Hammerhead).
struct SpecialSupport {
    std::string (*line)() = nullptr;   // game thread (snapshot)
    // v0.21.243 (ME1, me1-qa 002988/003033: Shepard's co-op HUD bars empty while the host drives the Mako): the pawn whose health
    // the host sends for Shepard when its player pawn is this vehicle (ME1: the Mako's driver). nullptr = the pawn as it is (ME2).
    APawn* (*vitalsPawn)(APawn* hostPawn) = nullptr;   // game thread
};
const SpecialSupport* GetSpecialSupport();
void RegisterSpecialSupport(const SpecialSupport* support);
// The solo test mode (PortSolo, the user 30 Dec 2026): what differs per game. A game that registers none doesn't offer the mode. All on
// the host's own Shepard, on foot, game thread; halfHeight, passiveState and setPassive are needed, the rest may stay nullptr.
struct SoloSupport {
    bool (*passiveState)(APawn* shep, uint32_t& old) = nullptr;          // the game's own state of what setPassive changes; false = can't now
    void (*setPassive)(APawn* shep, bool on, uint32_t old) = nullptr;    // enemies' AI doesn't pick him (called every tick); off = `old` back
    bool (*leaveCover)(APawn* shep) = nullptr;                           // in cover: asked to leave it, true
    float (*halfHeight)(APawn* shep) = nullptr;                          // his origin above the floor
    bool (*busy)(APawn* shep, std::string& why) = nullptr;               // the mode must not move him now ("a menu is open here")
    bool (*acting)(APawn* shep) = nullptr;                               // a short action of his own runs (waited for up to 5 s)
    // PortSelfUp (30 Dec): can the host's Shepard, up and on foot, get a downed squadmate up now or soon? nullptr = ME2: 1 medi-gel; ME1: yes
    bool (*hostCanRaise)(APawn* shep, std::string& whyNot) = nullptr;
    bool (*raise)(APawn* squadmate) = nullptr;                           // a player's downed squadmate gets up (host); true = accepted
};
const SoloSupport* GetSoloSupport();
void RegisterSoloSupport(const SoloSupport* support);
#if ME_GAME == 1
// The melee trial (E312-1): the power for the weapon in hand; the host's start of it on its copy of a player's squadmate
std::string MeleePowerLE1(APawn* pawn);
bool IsMeleePowerLE1(const std::string& power);
bool MeleeLE1(APawn* pawn, const Sdk::FNameRaw& power, APawn* target, std::string& how);
#endif
// v0.20.67 (ME1 QA's 000863: a stand-in geth with the enemy's AI still showed "Talk"): a game whose sides live on squads (ME1:
// BioBaseSquad.SquadFaction) names a pawn's side for EnemyInfo, and puts a client's stand-in on that side (a squad of ours of it).
struct StandInSupport {
    std::string (*side)(APawn* pawn) = nullptr;                          // host: "" = none
    std::string (*join)(APawn* standIn, const std::string& side) = nullptr;   // client: what it did, for the log
    bool (*joinHostile)(APawn* pawn, std::string& how) = nullptr;   // ME1 v0.21.347: into a squad hostile to the players
    std::string (*describe)(APawn* pawn) = nullptr;   // v0.20.68 (000874: a copy on the hostile squad still showed "Talk"): for the log
};
const StandInSupport* GetStandInSupport();
void RegisterStandInSupport(const StandInSupport* support);
// v0.19.118 (census N1, ME3 v0.18.34/35's WorldStreamStates): where a game keeps BioWorldInfo's streaming state names
// (m_WorldStreamingStates, set by BioSeqAct_SetStreamingState) and its BioTriggerStreams' states. The host sends the names
// that are on; a client in a mission sets the same, so its stream triggers pick the host's levels. A game that registers
// none sends and applies nothing. `add` turns on a name our world has no entry for (ME2: BioWorldInfo.SetStreamingState);
// null: such a name is only logged.
struct StreamStateSupport {
    size_t worldStates = 0;                                // BioWorldInfo: TArray<FWorldStreamingState>
    size_t entrySize = 0, entryName = 0, entryFlags = 0;   // FWorldStreamingState: FName, bit 0 Enabled
    size_t triggerStates = 0;                              // BioTriggerStream: TArray<FBioStreamingState>
    size_t triggerEntrySize = 0, triggerEntryName = 0;     // FBioStreamingState: FName StateName
    bool (*add)(UObject* worldInfo, const Sdk::FNameRaw& name) = nullptr;
    // v0.21.193 (ME2, me2-qa 003660): what the host's BioSeqAct_SetStreamingState does after its name change (RetouchTriggers), so
    // a stream trigger we already stand in picks again by the new names; "" = done, else why not. Optional (null: no retouch).
    std::string (*retouch)() = nullptr;
};
const StreamStateSupport* GetStreamStateSupport();
void RegisterStreamStateSupport(const StreamStateSupport* support);
// v0.19.71 (user decision 5 Nov ~10:20: every game its own squad menu, with its own variations): what a game's squad menu has
// beyond Abilities and Gear. A game registers it at start-up; a null member (or no registration) means no such tab.
//   outfitRows: the squadmate's outfits (id, label, unlocked) and the one it wears now; false = none here.
//   setOutfit:  host: put outfit `id` on its copy (the plot value the game's squad screen sets); "" = done, else why not.
// (ME1 Code: Mods rows with a parent item go here too, as agreed 5 Nov.)
struct OutfitRow { int id = 0; std::string label; bool unlocked = false; };
struct ModRow {
    uint8_t group = 0;
    std::string item;                   // "<key>|<shown text>" of the item in that group
    int slot = 0;                       // the item's flat slot number
    std::string slotLabel;              // "Ammo", "Upgrade"
    std::string current;                // "<key>|<shown>", "" = empty
    std::vector<std::string> options;   // "<key>|<shown>" (the client's own inventory: the host checks its own)
};
struct SquadMenuSupport {
    bool (*outfitRows)(APawn* pawn, std::vector<OutfitRow>& rows, int& current) = nullptr;
    std::string (*setOutfit)(APawn* pawn, int id) = nullptr;
    // v0.19.110 (ME2; the user's 6 Nov decision, ME3 v0.18.76): show that outfit on that pawn now ("" = started); optional
    std::string (*liveOutfit)(APawn* pawn, int id) = nullptr;
    const char* outfitNote = nullptr;   // shown under the tab (ME2: an outfit shows from the squadmate's next spawn)
    // v0.19.72 (Gear: the squadmate's loadout, ME3's LoadoutRequest/State): groups 0..5 as kLoadoutGroups (assault rifle,
    //   shotgun, sniper rifle, SMG, pistol, heavy). gearState (host): the groups it may use, its loadout weapon per group and
    //   every weapon it may take ({group, loadout name}); false = none. setGear (host, and a client's copy after an OK): put
    //   `weapon` in `group` (the game's own checks); "" = done, else why not.
    bool (*gearState)(APawn* pawn, uint8_t& allowedMask, std::string current[6], std::vector<std::pair<uint8_t, std::string>>& options) = nullptr;
    std::string (*setGear)(APawn* pawn, uint8_t group, const std::string& weapon) = nullptr;
    // v0.20.49 (ME1 Code, agreed with ME2 Code 5 Nov): the Gear tab's 6 group labels (null: ME2's), and the Mods tab (ME1: weapon
    //   and armour upgrades and ammo; null modRows = no tab). Option and current strings may be "<key>|<shown text>": the UI shows
    //   the part after the first '|' and sends the whole string back.
    //   modRows (client, from its own copy): one row per upgrade slot of the items in its groups; false = none.
    //   setMod (host, and a client's copy after an OK): put `xmod` ("" = take it out) in flat slot `slot` of the item in `group`
    //   (`item` as the row named it); "" = done, else why not (the client's copy logs it, it never refuses back).
    const char* const* gearGroupNames = nullptr;
    bool (*modRows)(APawn* pawn, std::vector<ModRow>& rows) = nullptr;
    std::string (*setMod)(APawn* pawn, uint8_t group, const std::string& item, int slot, const std::string& xmod) = nullptr;
    const char* modNote = nullptr;
    // v0.19.146 (ME2 QA 001075: the Gear tab showed class names): the game's own name of a weapon as the Gear tab and the weapon
    //   list name it (a class path or a bare class name); "" = unknown here (the menu shortens the class name). Game thread; optional.
    std::string (*weaponShown)(const std::string& weapon) = nullptr;
    // v0.21.139 (ME1 J5, DECISIONS b40fbc57: weapon mods with pictures): the picture cache keys of a Gear or Mods item string
    //   ("<key>|<shown>") as "<main key>\t<maker key>" (either may be empty; "" = not found here). Client, game thread; optional.
    std::string (*itemPictures)(APawn* pawn, const std::string& item) = nullptr;
};
const SquadMenuSupport* GetSquadMenuSupport();
void RegisterSquadMenuSupport(const SquadMenuSupport* support);

// v0.19.147 (the user 11 Nov ~16:25: the clients' galaxy-map box says where the host is): a game that can read its galaxy map
// registers `where` (game thread): false = the host isn't on the map; else `state` is one of PacketDefs' kGalaxyOn / kGalaxyFlying /
// kGalaxyOrbiting / kGalaxyScanning (GalaxyStatePacket.active) and the names as the game shows them (`cluster` = the galaxy or
// cluster flown through, `system`, `planet` = the planet orbited or scanned; "" when not at one). Without it PortWorld sends
// kGalaxyOn for PortGame::IsGalaxyMode, as before.
struct GalaxyWhere { uint8_t state = 0; std::string cluster, system, planet; };
// v0.19.157: input (optional): the galaxy map's input events while we are a client pilot (PortHooks; ME2: a Land press)
struct GalaxySupport { bool (*where)(GalaxyWhere& out) = nullptr; void (*input)(uint8_t nEvent) = nullptr; };
const GalaxySupport* GetGalaxySupport();
void RegisterGalaxySupport(const GalaxySupport* support);

// v0.19.16 (Track 3 item 5: other players' power casts on every screen). A game that can play a cast without its effect
// registers these at start-up (ME2, PortGameLE2.cpp; ME1 since v0.20.6, PortGameLE1.cpp); a game that doesn't leaves
// CastSupport() null and PortCastFx stays off. A registration rather than a plain function, so the game that lacks it needs no code of its own.
//   readCast: the power a BioPawn.OnPowerCast event names: its PowerName and what it aims at (its script's
//             m_oTargetToAimAt / m_vLocationToAimAt). False if unknown.
//   fakeCast: play `power` on a copy (a puppet whose AI is off) without damage or effects: the game's own fake-cast flag on
//             the copy's power (ME2 BioPower.m_bDisableDamageAndEffects, what BioSeqAct_FakeUsePowerOn sets), its cooldown
//             cleared, then the Disabled state's UsePowerOnTarget (never a squad order: that would wake the squad's AI).
//             `script` / `power` out: the power's script (whose OnImpact / EffectUnapply events PortCastFx swallows while
//             the fake lasts) and the object the flag is on. noFlag: the flag stays off (a probe's comparison).
//   endFakeCast: the flag off again.
// v0.20.6 (ME1, Track 3 item 5): optional members after these three (ME2 leaves them null and keeps its behaviour):
//   castEvent / readEvent: the host's cast signal when it isn't BioPawn.OnPowerCast (ME1 has none: BioBaseSquad's
//             OnMemberCasting(oMember, oTarget, nmPower), called natively); readEvent gets that event's object and parms.
//   scriptPower: ME1 makes a cast's BioPowerScript only when the cast runs, so fakeCast can't name it; an OnImpact /
//             EffectUnapply event on a script whose power (BioPowerScript.m_oPower) is a fake's `power` is that fake's.
//   scriptBeaconOwner (v0.20.11, ME1): a thrown tech power (Damping, EMP, Sabotage) applies nothing in its own script; it
//             spawns a beacon pawn whose own `*_Activation` cast does. For such a script this names the pawn that threw the
//             beacon (null for any other script): its impacts belong to that pawn's newest fake.
//   impactActors (v0.20.12, ME1; user decision 1 Nov: buff glows on other screens): an OnImpact's caster and impacted actor
//             from its parms. A fake's impact on its own copy (caster == impacted == the copy) is let through: every ME1
//             script that acts on itself is a buff (Barrier, Immunity, Shield Boost, Adrenaline, Marksman, ...), and its
//             effect, the glow included, is applied there. Damage scripts do nothing to a friend, so nothing else changes.
struct CastSupport {
    bool (*readCast)(UObject* sfxPower, Sdk::FNameRaw& name, AActor*& target, FVector& aim);
    bool (*fakeCast)(APawn* copy, const Sdk::FNameRaw& powerName, AActor* target, bool noFlag, UObject*& script, UObject*& power, std::string* why);
    void (*endFakeCast)(UObject* power);
    const char* castEvent = nullptr;   // null: "OnPowerCast"
    bool (*readEvent)(UObject* object, void* parms, APawn*& caster, Sdk::FNameRaw& name, AActor*& target, FVector& aim) = nullptr;
    UObject* (*scriptPower)(UObject* script) = nullptr;
    APawn* (*scriptBeaconOwner)(UObject* script) = nullptr;
    bool (*impactActors)(const void* parms, AActor*& caster, AActor*& impacted) = nullptr;
    // v0.20.16 (ME1, 000530 E34-3: the client stalled right after our PlayerController took Shepard back from a cast
    // controller): called before our PlayerController possesses `pawn` again; lets go of any controller the game layer
    // gave that pawn for its fake casts.
    void (*releaseCopy)(APawn* pawn) = nullptr;
    // v0.19.53 (ME2, the 3 Nov session's C4: the host's Throw and Warp came with no target and their fakes showed nothing):
    // a fake that came with no target is aimed at what this returns (null: cast with none). Only the look: the fake's
    // impacts are swallowed as before, and the target's report guard (FakeMayHurt) covers it.
    AActor* (*aimTargetless)(APawn* copy, const Sdk::FNameRaw& powerName) = nullptr;
    // v0.19.53 (ME2, C3: a client saw none of its own squadmate's casts, which the host casts for it): plays our own
    // squadmate's cast on our own screen with no damage (the host's copy casts the real one). Outs as fakeCast's.
    bool (*ownCast)(APawn* me, const Sdk::FNameRaw& powerName, AActor* target, UObject*& script, UObject*& power, std::string* why) = nullptr;
    // v0.19.117 (ME2 O6, 000926: a fake of the host's Combat Drone spawned a live drone of our own, its AI on, which would
    // fight our enemy copies and report damage): a pawn of this class that appears by a fake's caster during the fake is ours
    // only to look at: its AI is switched off (null: none; ME1 none)
    const char* petClass = nullptr;
};
const CastSupport* GetCastSupport();
void RegisterCastSupport(const CastSupport* support);

// ---- Conversations -----------------------------------------------------------------------------------------------
struct ConvState {
    bool active = false;
    UObject* conv = nullptr;
    int32_t resRef = 0;
    int32_t entry = -1;
    int32_t selected = -1;          // the reply the player picked (index into the entry's replies), -1 none
    int32_t reply = -1;             // the reply node playing, -1 none
    bool ended = false;
    std::vector<int32_t> replies;   // the wheel: reply indices offered now
    UObject* owner = nullptr;       // v0.19.1 (R3): who the conversation is with (owner, speaker, listener)
    UObject* speaker = nullptr;
    UObject* listener = nullptr;
    bool ambient = false;           // ME2 v0.21.40 (me2-qa 001969-001971): an ambient conversation (BioConversation.m_bAmbient); ME1: false
};
bool ReadConversation(ConvState& out);
// v0.19.8 (E3.4): a StartConversation op's conversation (BioSeqAct_StartConversation.Conv) played as an ambient one
// (BioConversation.m_bAmbient, transient: known once it has run): 1 ambient, 0 not (yet), -1 no conversation.
int ConversationOpAmbient(UObject* startConversationOp);
// Answer the local wheel with reply list index `index` (BioConversation.QueueReply).
bool ChooseReply(UObject* conv, int32_t index);
// What our player has selected now (the Use / Talk target), nullptr if nothing (v0.19.1 R3).
UObject* SelectionTarget();
// ME2's paragon/renegade interrupts (BioConversation.m_tInterruptInfo): whether the window is open / was taken, and its
// type. ME1 has none (false). TakeInterrupt = BioConversation.SelectInterruption().
bool ReadInterrupt(UObject* conv, bool& enabled, bool& activated, int& type);
bool TakeInterrupt(UObject* conv);
// The game modes (EGameModes numbering differs per game).
bool IsConversationMode(int mode);
bool IsCinematicMode(int mode);
bool IsMenuMode(int mode);          // GUI screens, wheels, galaxy map: not a cutscene
bool IsGalaxyMode(int mode);        // the galaxy map (ME2 mode 9; ME1 mode 9 too, from v0.20.115)
const char* ModeName(int mode);
// A section only the host can play (ME2 Hammerhead, ME1 Mako: the Vehicle mode); clients watch the host meanwhile and
// their squadmates fight under the host's AI. nullptr if `mode` isn't one.
const char* SpecialSectionName(int mode);
UObject* GameModeObject(int mode);  // the SFXGameModeBase for that mode (the manager's GameModes array), nullptr if none
// v0.19.160 (ME2 QA 001219): a vehicle the game made for this player (ME2: probe `hammer spawn`). A client's mirror of the host's
// Shepard moves whatever our PC possesses (so our copy of the host's vehicle follows the host); it skips such a vehicle. Optional,
// registered by the game (PortSquad.cpp holds it); none registered = no vehicle is ours (ME1).
using OwnVehicleFn = bool (*)(APawn* pawn);
void RegisterOwnVehicle(OwnVehicleFn fn);
bool IsOwnVehicle(APawn* pawn);
// v0.19.161 (ME2's Hammerhead for each player): while we drive our own vehicle, our copy of the host's vehicle (the one the host's
// Shepard transforms move) is this; nullptr = none (ME1).
using HostVehicleCopyFn = APawn* (*)();
void RegisterHostVehicleCopy(HostVehicleCopyFn fn);
APawn* HostVehicleCopy();
// v0.20.136 (ME1 QA 001267: after the host left the Mako, a client that took its squadmate kept our copy of the Mako as "our
// Shepard": the host's Shepard's transforms, weapon and holster went to the vehicle). Asked every tick while we hold a squadmate:
// the pawn that stands for our Shepard now, given the one kept (ME1: a vehicle's driver once the host has left the Mako, its
// in-vehicle state cleared). None registered = the pawn itself (ME2).
using OwnShepardFn = APawn* (*)(APawn* playerPawn);
void RegisterOwnShepard(OwnShepardFn fn);
APawn* OwnShepard(APawn* playerPawn);
// v0.21.41 (ME1, the user's G6 option 1, DECISIONS 3463a476 / the coordinator 17 Nov: a co-op player may stay on foot while the
// host drives): whether `slot`'s player is on foot by choice during the host's special section. Then its squadmate stays its own
// (the client keeps it; the host keeps it a puppet) instead of being handed back. None registered = never (ME2).
using OnFootInSpecialFn = bool (*)(uint8_t slot);
void RegisterOnFootInSpecial(OnFootInSpecialFn fn);
bool OnFootInSpecial(uint8_t slot);
// ME1 v0.21.52 (the 23 Nov session: B8's client crash 0.2 s after PortTalk's forced end, B1/A7 stuck after talks): end our
// copy of a conversation the host's has left behind, the way the game itself ends one. Returns whether it was ended; `how`
// says by what. None registered = BioConversation.EndConversation (ME2, as before).
using EndStaleConversationFn = bool (*)(UObject* conv, std::string& how);
void RegisterEndStaleConversation(EndStaleConversationFn fn);
bool EndStaleConversation(UObject* conv, std::string& how);
#if ME_GAME == 1
void EndOrphanModeSoon();   // v0.21.314: after such an end, a Conversation mode left on goes after 0.2 s instead of 3 s
#endif
bool GameOver();   // v0.21.317 (ME1), v0.21.201 (ME2): the mission has failed and no save is loaded yet
// ME2 v0.21.82 (me2-qa 002432, R2432-1: the host loaded an older save, died and pressed Resume; its game loaded the older save again, the
// clients were sent the newest file on disk): the save the game itself goes back to when it reloads the world we play: its career folder
// and file name ("Save_0003.pcsav"). Asked once the new world has settled. False, or none registered = the newest career save on
// disk, as before (logged). Both games resume the save they last loaded or wrote: ME2 by SFXEngine's current save descriptor, ME1 by its
// profile's m_sLastSaveGame (BioSFHandler_GameOver -> BioSaveGame.LoadMostRecentSaveRecord, 002440).
// holdIfUnknown (ME1 v0.21.203, as ME3 v0.21.63): when the function names no save, announce nothing (the clients stay where they are) and
// ask the host to load one, instead of sending the clients to the newest on disk.
using ReloadedSaveFn = bool (*)(std::string& career, std::string& file);
void RegisterReloadedSave(ReloadedSaveFn fn, bool holdIfUnknown = false);
bool HasReloadedSave();
bool HoldIfReloadUnknown();
bool ReloadedSave(std::string& career, std::string& file);
// ME2 v0.21.37 (me2-qa 001945: ReadConversation reads only the world's current conversation; our copy of the host's 492 was pushed
// out of that slot by an ambient 494 and stayed on its wheel, drawn, unread): a given conversation object's state. None registered
// (ME1) = false.
using ReadConversationObjFn = bool (*)(UObject* conv, ConvState& out);
void RegisterReadConversationObj(ReadConversationObjFn fn);
bool ReadConversationObj(UObject* conv, ConvState& out);
// ME2 v0.21.39 (me2-qa 001964: 1 s after the host's 492 ended our own 492 left the world's slot, but its wheel and the Cinematic game
// mode stayed on screen): a conversation's leftovers here (its GUI, a Conversation/Cinematic game mode) cleared; `how` says what was
// done. None registered (ME1) = false.
using ClearConversationLeftoversFn = bool (*)(std::string& how);
void RegisterClearConversationLeftovers(ClearConversationLeftoversFn fn);
bool ClearConversationLeftovers(std::string& how);
// v0.19.177 (ME2: the user 36ee848c, a Hammerhead for each player, stage 2: the host sees each client's and its enemies fight
// it). With a support registered, a client whose PlayerPawn is its own vehicle (IsOwnVehicle) sends that vehicle's transform with
// MovementFlags::OwnVehicle, and a flagged sample goes to `sample` (game thread, in the transform dispatch; the host gets the
// sender's slot, never the packet's) instead of the squadmate's buffer. None registered: nothing changes (ME1).
struct RemoteVehicleSupport {
    void (*sample)(uint8_t slot, const PawnTransformPacket& p) = nullptr;
    // v0.19.182: this game's copy of that player's own vehicle (nullptr = none here). With it registered, a client driving its own
    // vehicle sends that vehicle's shots flagged kShotOwnVehicle, and a flagged shot is replayed on this copy (cosmetic: no
    // replayable check; the game's vehicle weapon effects must not deal damage; the damage stays with the damage reports).
    APawn* (*vehicleFor)(uint8_t slot) = nullptr;
};
const RemoteVehicleSupport* GetRemoteVehicleSupport();
void RegisterRemoteVehicleSupport(const RemoteVehicleSupport* support);

// ---- Pausing -----------------------------------------------------------------------------------------------------
// Clear the pause flags the game sets from script (bPlayersOnly and the focus-loss pause). Returns what was cleared
// ("" if nothing).
std::string ClearPause();

// ---- Doors -------------------------------------------------------------------------------------------------------
struct DoorInfo { AActor* door = nullptr; uint8_t state = 0; };   // state: 0 closed, 1 open, other = game's value + 2
std::vector<DoorInfo> Doors();
bool SetDoorState(AActor* door, uint8_t state);
// ME2 v0.21.126 (the 15 Dec people session, ME2 #4: a client's press of Purgatory's SFXDoor_6 ran the door's story Kismet, its
// SFXSeqEvt_SFXDoorInteraction's UsedWhenUnlocked -> conversation 702, on that screen only: the host's SetDoorState opened its
// door with no interaction, so only 'Opened' fired there and the host had no talk). A game that registers one opens a closed door
// for a client's press through the door's own use, with the host's Shepard as the user; true if the door is open (or opening)
// after it. With none registered (ME1), or when the door stays closed, SetDoorState as before.
using DoorPressFn = bool (*)(AActor* door, AActor* user);
void RegisterDoorPress(DoorPressFn fn);
DoorPressFn DoorPress();

// ---- Plot --------------------------------------------------------------------------------------------------------
UObject* PlotTable();               // BioGlobalVariableTable (nullptr if none)
bool PlotSetBool(int index, bool value);
bool PlotSetInt(int index, int value);
bool PlotSetFloat(int index, float value);

// ---- Kismet ------------------------------------------------------------------------------------------------------
// Fire a SequenceEvent the way the game does (CheckActivate with the event's originator and instigator), on the given
// output links (none = the event's own choice).
bool ActivateEvent(UObject* seqEvent, AActor* originator, AActor* instigator, int32_t* indices, int count);
#if ME_GAME == 1
bool TouchLeftOut(UObject* seqEvent);   // v0.21.372: a touch ActivateEvent only tests, on purpose (it hands on its Instigator)
#endif

// ---- Saves -------------------------------------------------------------------------------------------------------
// A client may not save while connected (its world mirrors the host's). on: called every tick while connected (the game
// can clear the block), off: once when the session ends; restores the game's own value. False: nothing to do here.
bool ClientSaveBlock(bool on);

// ---- World -------------------------------------------------------------------------------------------------------
// The map is a hub (no combat; Normandy, Citadel...): clients walk their own Shepard there when no squad follows.
bool IsHubMap(const std::string& map);
int Difficulty();                   // 0.. as the game numbers it, -1 unknown
// v0.19.11 (overnight Track 3 item 8): the game's black screen (a BioSFHandler_BlackScreen; PortWorld finds it). True =
// it is up (black or fading to black); alpha 0..1 (ME1: 1 when black, 0.5 while fading) and the mode as the game numbers it.
bool ReadBlackScreen(UObject* handler, float& alpha, int& mode);
bool SetBlackScreen(UObject* handler, bool show);   // Show / Hide(bWithFade = true)

// ---- Stage 1 probes (src/Game/<game>/Stage1Probe.cpp) ------------------------------------------------------------
void ProbeTick();
// v0.21.272 (DECISIONS 27 Dec, PortBorrow): this pawn takes no damage here until it is called with off. Once on, once off, for the same pawn;
// after a new world the pawn is just forgotten. False = it didn't take (then no off either)
bool SetNoDamage(APawn* pawn, bool on);
void ProbeRun(const std::string& line);

} // namespace PortGame
} // namespace ME3Coop
