#pragma once
// PictureCache (v0.18.11, WORKLIST_2026-10-23b F6, "route 2"): the game's own pictures for the co-op squad menu, from the
// PNG cache tools\TextureCache (ME3LECoop_TextureCache.exe) makes on each PC from that PC's install, with the game closed:
// <ASI folder>\<Mod>_cache\index.txt ("path<TAB>file<TAB>width<TAB>height" a line) and the PNGs it names. The key is the
// texture path the game's data gives (a weapon's GUIImage, an outfit's AvailableImage). The live textures can't be used
// (RUNT 000230: no D3D11 texture within reach of the engine's resource).
// Each PNG is decoded once with WIC into an immutable D3D11 texture + shader view, a few a frame, when the menu first asks
// for it. No cache, a missing file or a failed decode = no picture (the menu keeps its tiles), logged once.
// Render thread only (D3D11 and ImGui; the RUNT 000220 lesson), except Release (any thread, at shutdown).

#include <string>

namespace ME3Coop {
namespace PictureCache {

// the picture's shader view (an ImTextureID) for a game texture path, or 0 (no cache, not in it, not loaded yet, failed);
// w / h: its size in pixels; quiet: a miss isn't logged (v0.18.12: asking for an optional variant such as "<outfit>Glow")
unsigned long long Find(const std::string& path, int& w, int& h, bool quiet = false);
// "137 pictures", "no cache (...)", for the Settings line
std::string Status();
// the folder the tool writes to (also where the mod reads)
std::wstring Folder();
// frees every texture and forgets the index (the next Find reads it again)
void Release();
// the overlay's "Build the picture cache": starts <ASI folder>\<Mod>_TextureCache\<Mod>_TextureCache.exe --wait in a window
// of its own (it builds once the game has closed); what happened, for the overlay
bool StartTool(std::string& message);

} // namespace PictureCache
} // namespace ME3Coop
