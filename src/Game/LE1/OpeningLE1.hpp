#pragma once
// v0.21.405 (DECISIONS 29 Dec ~08:27; docs/LE1/RESEARCH_opening_before_first_save_2026-12-27.md): a new career's opening on BIOA_PRO00 (the film,
// then Joker's talk 205) for every player. PortSave::OpeningTick has the host's steps; this file asks and saves.
#include <string>

namespace ME3Coop::OpeningLE1 {
bool Plays();                // we are on BIOA_PRO00 and plot state 3497 isn't set: the level plays its opening
float WorldSeconds();        // WorldInfo.TimeSeconds (0: unknown)
// our career's folder holds no save at all: its id and the AutoSave the game will write; else why not (a career that has a save is never written to)
bool NewCareer(std::string& career, std::wstring& path, std::string& why);
// v0.21.420: the game numbers a new career by its profile's list (BioGamerProfile.CreateNewCharacterProfile, exe 0xa004f0), not by the folders: "John02" can
// be a folder with a downloaded career's saves. A new career (engineSave, the engine's current save, isn't one of it) then gets the next free number, as
// the game's own StartNewGameEx takes one; nothing in the old folder is touched. Returns what to log, empty if there was nothing to do.
std::string TakeFreeId(const std::string& engineSave);
bool Save();                 // the call of the level's own AutoSave op: BioSaveGame.AutoSave(TRUE, TRUE)
int SaveDone();              // -1 not yet, 0 the game says it failed, 1 written
} // namespace ME3Coop::OpeningLE1
