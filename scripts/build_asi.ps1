<#
.SYNOPSIS
  Builds ME3LECoop.asi, ME2LECoop.asi or ME1LECoop.asi (and optionally the protocol tests) with MinGW-w64 (w64devkit).

.DESCRIPTION
  Paths are relative to this repository, so the script works from any checkout
  (v0.3.x hard-coded "e:\ME LE" and silently built a different copy of the source).

  Toolchain lookup order: -Toolchain argument, $env:W64DEVKIT, <repo>\tools\w64devkit\bin, PATH.

  v0.16.0 (ME1/ME2 port, step 2): -Game picks the game layer (default LE3). Every build compiles the shared
  code (src\Core, src\Network, src\Util, src\UI, src\Game\Common) plus src\Game\<Game>, with ME_GAME=1/2/3
  and src\Game\<Game> on the include path (so "SdkLayout.hpp" is that game's).
  v0.19.0 (ME1/ME2 core loop): LE1 and LE2 also compile src\Game\Port, the co-op modules the two ports share
  (each game's engine specifics stay in its own EngineBridgeGame.cpp / PortGame.cpp). ME3 never builds it.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\build_asi.ps1
  powershell -ExecutionPolicy Bypass -File scripts\build_asi.ps1 -Test        # also build + run tests
  powershell -ExecutionPolicy Bypass -File scripts\build_asi.ps1 -Clean -Package
  powershell -ExecutionPolicy Bypass -File scripts\build_asi.ps1 -Game LE2 -Test   # ME2LECoop.asi
#>
param(
    [string]$Toolchain = "",
    [ValidateSet("LE1", "LE2", "LE3")][string]$Game = "LE3",
    [switch]$Clean,
    [switch]$Test,
    [switch]$Package
)

$ErrorActionPreference = "Stop"
$Root = Split-Path $PSScriptRoot -Parent
$GameNum = $Game.Substring(2)                       # "1", "2" or "3"
# Tier 2 rename (13 Nov 2026, DECISIONS 706e3426): the ASI's name is that game's ME_COOP_MOD_NAME in src\Core\GameInfo.hpp
# (ME<n>LECoop, ExtranetCoop_ME<n> once its Code session flips it), so the file follows the code.
$giText = Get-Content -Raw (Join-Path $Root "src\Core\GameInfo.hpp")
$giMatch = [regex]::Match($giText, "ME_GAME == $GameNum\s*\r?\n(?:(?!#elif|#else|#endif)[\s\S])*?#define ME_COOP_MOD_NAME ""([^""]+)""")
$ModName = if ($giMatch.Success) { $giMatch.Groups[1].Value } else { "ME${GameNum}LECoop" }
$OldModName = "ME${GameNum}LECoop"                  # the name before the rename
$ModDir = "ME${GameNum}LE_Coop_Mod"
# LE3 keeps build\ (scripts and the watcher read build\ME3LECoop.asi); the others build in build\LE1, build\LE2.
$Out = if ($Game -eq "LE3") { Join-Path $Root "build" } else { Join-Path $Root "build\$Game" }

function Find-Tool([string]$name) {
    $candidates = @()
    if ($Toolchain) { $candidates += (Join-Path $Toolchain "$name.exe") }
    if ($env:W64DEVKIT) { $candidates += (Join-Path $env:W64DEVKIT "$name.exe") }
    $candidates += (Join-Path $Root "tools\w64devkit\bin\$name.exe")
    foreach ($c in $candidates) { if (Test-Path $c) { return $c } }
    $cmd = Get-Command "$name.exe" -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    throw "Could not find $name.exe. Install w64devkit into tools\w64devkit or pass -Toolchain <bin dir>."
}

$gcc = Find-Tool "gcc"
$gpp = Find-Tool "g++"
Write-Host "Repository : $Root"
Write-Host "Compiler   : $gpp"
Write-Host "Game       : $Game ($ModName.asi)"

if ($Clean -and (Test-Path $Out)) { Remove-Item -Recurse -Force $Out }
New-Item -ItemType Directory -Force -Path $Out | Out-Null

$inc = @(
    "-I$Root\src",
    "-I$Root\src\Game\Common",
    "-I$Root\src\Game\$Game",
    "-I$Root\src\Game\Port",                   # v0.19.0: ME1/ME2 only (no Port sources exist for LE3)
    "-I$Root\extern\enet\include",
    "-I$Root\extern\minhook\include",
    "-I$Root\extern\imgui",
    "-I$Root\extern\imgui\backends",
    "-I$Root\extern\steamworks_sdk\sdk\public"   # v0.12.0: Steam headers (types only; the DLL is loaded at run time)
)
$defs = @("-DWIN32", "-D_WIN32", "-DWIN32_LEAN_AND_MEAN", "-DME_GAME=$GameNum")

function Compile([string]$compiler, [string]$src, [string]$obj, [string[]]$extra) {
    & $compiler -c -O2 @extra @defs @inc $src -o $obj
    if ($LASTEXITCODE -ne 0) { throw "Failed to compile $src" }
}

# Third-party objects are cached; delete build\ (or use -Clean) to rebuild them.
$thirdParty = @()
foreach ($f in "callbacks","compress","host","list","packet","peer","protocol","win32") {
    $o = "$Out\enet_$f.o"
    if (-not (Test-Path $o)) { Write-Host "  enet/$f.c"; Compile $gcc "$Root\extern\enet\$f.c" $o @() }
    $thirdParty += $o
}
foreach ($f in "buffer","hook","trampoline","hde\hde64") {
    $n = Split-Path $f -Leaf
    $o = "$Out\mh_$n.o"
    if (-not (Test-Path $o)) { Write-Host "  minhook/$f.c"; Compile $gcc "$Root\extern\minhook\src\$f.c" $o @() }
    $thirdParty += $o
}
foreach ($f in "imgui","imgui_draw","imgui_tables","imgui_widgets","backends\imgui_impl_dx11","backends\imgui_impl_win32") {
    $n = Split-Path $f -Leaf
    $o = "$Out\imgui_$n.o"
    if (-not (Test-Path $o)) { Write-Host "  imgui/$f.cpp"; Compile $gpp "$Root\extern\imgui\$f.cpp" $o @("-std=c++17") }
    $thirdParty += $o
}

# Mod sources: every .cpp under the shared folders and src\Game\<Game> (always rebuilt).
$modObjects = @()
$srcList = @("Core", "Network", "Util", "UI", "Game\Common", "Game\$Game")
if ($Game -ne "LE3") { $srcList += "Game\Port" }   # v0.19.0: the ME1/ME2 shared co-op modules
$srcDirs = $srcList | ForEach-Object { "$Root\src\$_" } | Where-Object { Test-Path $_ }
Get-ChildItem -Path $srcDirs -Recurse -Filter *.cpp | Sort-Object FullName | ForEach-Object {
    $rel = $_.FullName.Substring($Root.Length + 5) -replace '[\\/]', '_' -replace '\.cpp$', ''
    $o = "$Out\coop_$rel.o"
    Write-Host "  src\$($_.FullName.Substring($Root.Length + 5))"
    Compile $gpp $_.FullName $o @("-std=c++17", "-Wall", "-Wextra", "-Wno-unused-parameter")
    $modObjects += $o
}

$libs = @("-lws2_32", "-lwinmm", "-lpsapi", "-ld3d11", "-ldxgi", "-ld3dcompiler", "-lgdi32", "-ldwmapi", "-lshell32", "-lole32", "-luuid", "-lversion")
$asi = "$Out\$ModName.asi"
Write-Host "Linking $asi"
& $gpp -shared -O2 -static -static-libgcc -static-libstdc++ -o $asi @thirdParty @modObjects @libs
if ($LASTEXITCODE -ne 0) { throw "Link failed" }

$modAsiDir = "$Root\$ModDir\ASI"
New-Item -ItemType Directory -Force -Path $modAsiDir | Out-Null
Copy-Item $asi "$modAsiDir\$ModName.asi" -Force
# never two ASIs in a package folder (both would load): the other name's ASI from an earlier build goes
foreach ($other in @("$OldModName.asi", "ExtranetCoop_ME$GameNum.asi") | Where-Object { $_ -ne "$ModName.asi" }) {
    Remove-Item -LiteralPath (Join-Path $modAsiDir $other) -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath (Join-Path $Out $other) -ErrorAction SilentlyContinue
}
# v0.12.0 (stage 8): steam_api64.dll from the Steamworks SDK goes next to the ASI (loaded at run time; without
# it Steam networking stays off and IP works as before). Redistributable under the Steamworks SDK agreement;
# shipping it in the public zip is the user's call (HANDOFF_steam_networking.md: in the zip until decided).
$steamDll = "$Root\extern\steamworks_sdk\sdk\redistributable_bin\win64\steam_api64.dll"
if (Test-Path $steamDll) {
    Copy-Item $steamDll "$Out\steam_api64.dll" -Force
    Copy-Item $steamDll "$modAsiDir\steam_api64.dll" -Force
} else {
    Write-Host "Note: $steamDll not found; Steam networking will be off unless steam_api64.dll is installed by hand"
}
Write-Host ("Built $ModName.asi ({0:N0} bytes) -> $($Out.Substring($Root.Length + 1))\ and $ModDir\ASI\" -f (Get-Item $asi).Length)

if ($Test) {
    Write-Host "Building tests\ProtocolTests.exe"
    $testExe = "$Out\ProtocolTests.exe"
    $enetObjs = $thirdParty | Where-Object { $_ -like "*enet_*" }
    & $gpp -O1 -std=c++17 -Wall @defs @inc "$Root\tests\ProtocolTests.cpp" "$Root\src\Network\NetTransport.cpp" "$Root\src\Network\PacketInject.cpp" @enetObjs -lws2_32 -lwinmm -o $testExe
    if ($LASTEXITCODE -ne 0) { throw "Test build failed" }
    & $testExe
    if ($LASTEXITCODE -ne 0) { throw "Protocol tests FAILED" }
}

if ($Package) {
    # v0.19.0: the ports package too (ME<n>LE_Coop_Mod, their own version). VERSION_STRINGs in PacketDefs.hpp, in order:
    # ME3 (#if ME_GAME == 3), ME1 (#elif ME_GAME == 1, from ME1 v0.20.0), ME2 (#else). ME3's package is made as before.
    $folder = "ME3LE_Coop_Mod"
    $verIndex = 0
    if ($Game -ne "LE3") { $folder = "ME$($Game.Substring(2))LE_Coop_Mod" }
    if ($Game -eq "LE1") { $verIndex = 1 }
    if ($Game -eq "LE2") { $verIndex = 2 }
    if ($Game -eq "LE3") { & "$Root\scripts\known_issues.ps1" -Root $Root }   # v0.9.0: KNOWN_ISSUES.txt from TESTING.md (ME3)
    # v0.18.11 (WORKLIST_2026-10-23b F6): the squad menu's picture cache tool goes into ASI\ME3LECoop_TextureCache\ (never the
    # pictures themselves: each PC makes them from its own install)
    if ($Game -eq "LE3") {
        try { & "$Root\scripts\build_texturecache.ps1" }
        catch { Write-Host "Note: the picture cache tool wasn't built ($($_.Exception.Message)); the zip has no ME3LECoop_TextureCache" }
    }
    if ($Game -eq "LE2") {   # v0.19.117 (ME2 Code): ME2's power pictures come from the same tool (1.2.0)
        try { & "$Root\scripts\build_texturecache.ps1" -Game LE2 }
        catch { Write-Host "Note: the picture cache tool wasn't built ($($_.Exception.Message)); the zip has no ME2LECoop_TextureCache" }
    }
    $ver = @(Select-String -Path "$Root\src\Network\PacketDefs.hpp" -Pattern 'ME3LE_COOP_VERSION_STRING "([^"]+)"')[$verIndex].Matches[0].Groups[1].Value
    $zip = "$Root\$($folder)_v$ver.zip"
    if (Test-Path $zip) { Remove-Item $zip }
    # v0.10.1 (Cowork fix 3): Compress-Archive in Windows PowerShell 5.1 stores "ASI\ME3LECoop.asi"
    # (backslashes; other unzip tools make a file with that literal name). Write the entries ourselves
    # with forward slashes, inside one ME3LE_Coop_Mod/ folder (v0.11.0: no moddesc.ini any more, see below).
    Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
    $src = "$Root\$folder"
    $stream = [System.IO.File]::Open($zip, [System.IO.FileMode]::CreateNew)
    $archive = New-Object System.IO.Compression.ZipArchive($stream, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        # v0.11.0 (two-PC: Mod Manager refuses .asi files in its mod packages): ship a plain zip, no moddesc.ini.
        Get-ChildItem -Path $src -Recurse -File | Where-Object { $_.Name -ne "moddesc.ini" } | ForEach-Object {
            $rel = "$folder/" + $_.FullName.Substring($src.Length + 1).Replace('\', '/')
            [void][System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $_.FullName, $rel, [System.IO.Compression.CompressionLevel]::Optimal)
        }
    } finally {
        $archive.Dispose()
        $stream.Dispose()
    }
    Write-Host "Packaged $zip"
}
