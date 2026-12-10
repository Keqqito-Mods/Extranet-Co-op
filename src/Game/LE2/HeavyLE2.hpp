#pragma once
// v0.19.139 (the user, 10 Nov ~12:55: "general Heavy weapon support in the ME2 mod"; research v0.19.138, QA 001033): a co-op player's
// squadmate carries the party's heavy weapon in missions, and every other copy of that squadmate gets the weapon it switches to.
// ME2 dump SFXGame.txt: squadmates are refused heavy weapons only by SFXPlayerSquadLoadoutData.CanHenchmanUseWeaponGroup (group 5);
// BioPawn.CreateWeapon -> ReplaceWeapon doesn't check. AddWeaponAnimSets takes the body's WeaponAnimSpecs[AnimType]: every human
// squadmate's BioH_*_00 body has the BIOG_HMM_WG_A heavy sets, SFXPawn_Grunt's and SFXPawn_Legion's none (they get none).
// SFXHeavyWeapon.ConsumeAmmo spends only for a human-controlled pawn (ours), SFXTreasureUseModule.GiveAmmo refills the local
// PlayerController's pawn (ours).
#include <string>
#include <vector>

#include "EngineBridge.hpp"

namespace ME3Coop {
namespace HeavyLE2 {
void Tick();                  // game thread (PortGameLE2's ProbeTick)
UClass* PartyHeavyClass();    // the heavy weapon class a Shepard (SFXPawn_Player) carries here, nullptr if none
bool BodyTakesHeavy(const APawn* pawn);   // false for Grunt and Legion (no heavy animation sets)
// v0.19.145 (the user 10 Nov ~19:21, item 3): the squad menu's Gear tab, group 5. HeavyOptions: the heavy weapons the party has
// unlocked (SFXPlayerSquadLoadoutData.HeavyWeapons, each entry's UnlockPlotId plot int), class path names; false = none for this
// body. CurrentHeavyPath: the one chosen for this squadmate (by tag), else the one it carries, else the party's. ChooseHeavy: the
// choice ("" = done); the pawn swaps a heavy weapon we gave it for that one at once. HeavyClassFor: the class it should carry.
bool HeavyOptions(const APawn* pawn, std::vector<std::string>& paths);
std::string CurrentHeavyPath(const APawn* pawn);
std::string ChooseHeavy(APawn* pawn, const std::string& weapon);
UClass* HeavyClassFor(const APawn* pawn);
UClass* LoadHeavyClass(const std::string& path);   // a heavy weapon class by its loadout path name (loaded if need be), nullptr if none
// v0.19.151: the keys bound to a game alias (PC_Action, PC_SwapWeapon) in the Default game mode's bindings, with their names; game
// thread, a settled world that isn't the main menu; false = nothing could be read now (HeavyLE2.cpp)
bool ReadBindKeys(const char* alias, std::vector<uint32_t>& keys, std::string& names);

} // namespace HeavyLE2
} // namespace ME3Coop
