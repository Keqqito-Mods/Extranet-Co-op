<#
.SYNOPSIS
  Builds the squad menu's picture cache tool (tools\TextureCache, v0.18.11 WORKLIST_2026-10-23b F6) and copies it into
  ME3LE_Coop_Mod\ASI\ME3LECoop_TextureCache\ for the zip.

.DESCRIPTION
  Needs the .NET 10 SDK. Since TextureCache 2.0.0 (12 Nov 2026) the tool has its own package reader and no longer needs the
  extern\LegendaryExplorer submodule (docs\CLEANROOM_texturecache.md). Its THIRD_PARTY_NOTICES.txt is copied with it.
  The tool is framework-dependent (players need the .NET 10 runtime; its .exe says where to get it when missing).
  Never copied: the game's Oodle DLL (oo2core_*; the tool loads it from the game's Binaries\Win64 at run time), pdbs.
  build_asi.ps1 -Package (LE3) runs this before zipping.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\build_texturecache.ps1
#>
# 1.2.0 (ME2 Code, 7 Nov): -Game LE2 copies the same tool into ME2LE_Coop_Mod\ASI\ME2LECoop_TextureCache\, its exe also as
# ME2LECoop_TextureCache.exe (the name ME2's mod starts; the apphost keeps loading ME3LECoop_TextureCache.dll). LE3 as before.
# 2.2.0 (ME1 Code, J5, 26 Nov): -Game LE1 too (ME1's squad menu item icons; the tool runs ME1 when --game names Game\ME1)
param([switch]$NoCopy, [ValidateSet("LE1", "LE2", "LE3")][string]$Game = "LE3")

$ErrorActionPreference = "Stop"
$Root = Split-Path $PSScriptRoot -Parent
$proj = "$Root\tools\TextureCache\TextureCache.csproj"

$dotnet = $null
foreach ($c in @("$env:DOTNET_ROOT\dotnet.exe", "$env:ProgramFiles\dotnet\dotnet.exe")) { if ($c -and (Test-Path $c)) { $dotnet = $c; break } }
if (-not $dotnet) { $cmd = Get-Command dotnet.exe -ErrorAction SilentlyContinue; if ($cmd) { $dotnet = $cmd.Source } }
if (-not $dotnet) { throw "dotnet.exe not found (install the .NET 10 SDK)" }

$out = "$Root\build\TextureCache"
# a fresh output folder: files an older build left there (1.x: LegendaryExplorerCore and its natives) would be copied along
if (Test-Path $out) { Remove-Item -Recurse -Force $out }
Write-Host "Building $proj -> build\TextureCache"
& $dotnet build $proj -c WinRelease -o $out -v q -nologo
if ($LASTEXITCODE -ne 0) { throw "TextureCache build failed" }
Get-ChildItem $out -Filter "oo2core_*" -ErrorAction SilentlyContinue | Remove-Item -Force   # never keep the game's DLL

if ($NoCopy) { return }
$n = $Game.Substring(2)
# Tier 2 rename: the folder is <Mod>_TextureCache, <Mod> = that game's ME_COOP_MOD_NAME in GameInfo.hpp (as build_asi.ps1)
$giText = Get-Content -Raw "$Root\src\Core\GameInfo.hpp"
$giMatch = [regex]::Match($giText, "ME_GAME == $n\s*\r?\n(?:(?!#elif|#else|#endif)[\s\S])*?#define ME_COOP_MOD_NAME ""([^""]+)""")
$modName = if ($giMatch.Success) { $giMatch.Groups[1].Value } else { "ME${n}LECoop" }
foreach ($old in @("ME${n}LECoop_TextureCache", "ExtranetCoop_ME${n}_TextureCache") | Where-Object { $_ -ne "${modName}_TextureCache" }) {
    $p = "$Root\ME${n}LE_Coop_Mod\ASI\$old"
    if (Test-Path $p) { Remove-Item -Recurse -Force $p }   # one tool folder in the package folder
}
$dest = "$Root\ME${n}LE_Coop_Mod\ASI\${modName}_TextureCache"
if (Test-Path $dest) { Remove-Item -Recurse -Force $dest }
New-Item -ItemType Directory -Force -Path $dest | Out-Null
Get-ChildItem $out -File | Where-Object {
    $_.Extension -ne ".pdb" -and $_.Name -notlike "oo2core_*"
} | Copy-Item -Destination $dest
& powershell -ExecutionPolicy Bypass -File "$Root\scripts\check_no_gpl.ps1" $dest
if ($LASTEXITCODE -ne 0) { throw "check_no_gpl.ps1 failed on $dest" }
# ME2's mod before the rename starts ME2LECoop_TextureCache.exe (the apphost loads the tool's own dll); from picture tool 2.1.0
# every game starts ExtranetCoop_TextureCache.exe (PictureCache.cpp tries it first), so the copy is only made for an old tool
if ($Game -eq "LE2" -and (Test-Path "$dest\ME3LECoop_TextureCache.exe")) { Copy-Item "$dest\ME3LECoop_TextureCache.exe" "$dest\ME2LECoop_TextureCache.exe" -Force }
# picture tool 2.1.0 is ExtranetCoop_TextureCache.exe; a game not renamed yet starts <Mod>_TextureCache.exe, so it goes in under that name too
if ($modName -like "ME*LECoop" -and (Test-Path "$dest\ExtranetCoop_TextureCache.exe")) { Copy-Item "$dest\ExtranetCoop_TextureCache.exe" "$dest\${modName}_TextureCache.exe" -Force }
Write-Host ("Copied {0} files ({1:N0} bytes) to ME${n}LE_Coop_Mod\ASI\${modName}_TextureCache\" -f @(Get-ChildItem $dest).Count, (Get-ChildItem $dest | Measure-Object Length -Sum).Sum)
