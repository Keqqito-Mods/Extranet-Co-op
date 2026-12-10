// The Extranet Co-op picture cache (ME3 v0.18.11, WORKLIST_2026-10-23b F6).
// 2.1.0 (13 Nov 2026, the Tier 2 rename, DECISIONS 706e3426): the exe is ExtranetCoop_TextureCache.exe in both games; the default
// cache folder is ASI\<Mod>_cache, <Mod> = ExtranetCoop_ME<n> when that ASI is installed, else the old ME<n>LECoop.
//
// The co-op squad menu (ME3LECoop.asi) draws the game's own weapon and outfit pictures. The game's live textures can't be
// reached from the overlay (RUNT 000230: no D3D11 texture within reach of the resource, "route 2"), so this tool exports
// them once from the player's own install into PNG files the mod loads:
//   <ME3>\Binaries\Win64\ASI\ME3LECoop_cache\<texture path>.png, plus index.txt (path, file, width, height; read by the
//   mod) and index.json (the same, for people and tools).
// The keys are the texture paths the game's data names: a weapon's GUIImage ("GUI_Codex_Weapons_Images.Weapons.
// asl_avenger_512x256") and an outfit's AvailableImage ("GUI_Henchmen_Images.Garrus0").
// The PNGs are the game's own art, made on each PC from that PC's installed game: never ship them.
// Run it with the game closed. Usage: ME3LECoop_TextureCache [--game <dir>] [--out <dir>] [--max <px>] [--full] [--list] [--wait]
//   --game  the Legendary Edition folder, its Game\ME3, or ME3's BioGame (default: found like the relay watcher does)
//   --out   where the cache goes (default <ME3>\Binaries\Win64\ASI\ME3LECoop_cache)
//   --max   the longest side of a picture (default 512; the menu draws them at 256 px or less)
//   --full  look in every package, not only the GUI ones (slow; for when an update moves the pictures)
//   --list  only say what would be exported
//   --wait  wait for the game to close first, and for a key at the end (the overlay's "Build the picture cache" button)
// 2.0.1 (the user's decision 12 Nov ~20:35): no ImageSharp either; PNG files and the Lanczos3 resize are the tool's own (Raster.cs).
// 2.0.0 (the user's decision 12 Nov): no LegendaryExplorerCore (GPLv3) any more. Packages, textures and the GFx movies are read by
// this tool's own code (Package.cs, Texture.cs, Oodle.cs; clean room, docs/CLEANROOM_texturecache.md), BC decoding by BCnEncoder.Net
// (MIT). Same output as 1.2.0: folders, file names, sizes, index.txt/index.json. The game's Oodle DLL is loaded from the game's own
// Binaries\Win64 folder and never copied.
using System.Collections.Concurrent;
using System.Diagnostics;
using System.Text;
using Microsoft.Win32;

namespace ME3Coop.TextureCache;

internal static class Program
{
    // the texture packages the squad menu's pictures come from; 1.0.1 (WORKLIST_2026-10-23c G4.1): no dot after the outfits'
    // prefix, so the appearance packs' pictures (GUI_Henchmen_Images_App01.Garrus3 in DLC_CON_APP01) come too
    private static readonly string[] Prefixes = { "GUI_Codex_Weapons_Images.", "GUI_Henchmen_Images" };
    // the packages that hold them in ME3 LE (CookedPCConsole and every DLC's; a --full scan on Runt, 23 Oct: 68 weapons in
    // SFXGUI_WeaponUIDataSF, the heavy weapons in SFXWeaponImages_HeavyWeapons, the outfits in SFXHenchImages<Name>*);
    // --full looks everywhere (about a minute)
    private static readonly string[] PackagePatterns = { "SFXGUI*.pcc", "SFXWeaponImages*.pcc", "SFXHenchImages*.pcc" };

    private static StreamWriter s_log;
    private static readonly object s_sayLock = new();
    private static string ToolVersion => typeof(Program).Assembly.GetName().Version is Version v ? $"{v.Major}.{v.Minor}.{v.Build}" : "?";
    private const string PowerIconMovie = "GUI_SF_PowerIcons.PowerIcons";   // 1.1.0: the power icons are this movie's frames
    private const int PowerIconPx = 128;

    private static int Main(string[] args)
    {
        int code = Run(args, out bool wait);
        if (wait && !Console.IsInputRedirected)
        {
            Console.WriteLine("Press any key to close this window.");
            Console.ReadKey(true);
        }
        return code;
    }

    private static int Run(string[] args, out bool wait)
    {
        wait = false;
        string game = null, outDir = null, gfxOut = null, iconsFrom = null, movieArg = null, gfxInfo = null, pccArg = null;
        bool me2 = false, me1 = false, movies = false, mostLabels = false;   // 1.2.0 (ME2 Code): developer modes for ME2's power pictures
        int maxPx = 512, spriteArg = -1;
        bool full = false, listOnly = false;
        for (int i = 0; i < args.Length; i++)
        {
            switch (args[i].ToLowerInvariant())
            {
                case "--game" when i + 1 < args.Length: game = args[++i]; break;
                case "--out" when i + 1 < args.Length: outDir = args[++i]; break;
                case "--max" when i + 1 < args.Length: maxPx = Math.Clamp(int.TryParse(args[++i], out int m) ? m : 512, 32, 4096); break;
                case "--full": full = true; break;
                case "--list": listOnly = true; break;
                case "--wait": wait = true; break;
                case "--gfx" when i + 1 < args.Length: gfxOut = args[++i]; break;   // developer: the power icon movie's GFx bytes
                case "--iconsfrom" when i + 1 < args.Length: iconsFrom = args[++i]; break;   // developer: render the icons of a dumped movie into --out
                case "--sprite" when i + 1 < args.Length: spriteArg = int.TryParse(args[++i], out int sp) ? sp : -1; break;   // developer (2.2.0): --iconsfrom renders this sprite's frames
                case "--me1": me1 = true; break;                                             // developer (2.2.0, ME1 Code J5): Mass Effect LE's files
                case "--me2": me2 = true; break;                                            // developer (1.2.0): Mass Effect 2 LE's files
                case "--mostlabels": mostLabels = true; break;                               // developer (1.2.0): --iconsfrom as ME2's movie
                case "--movies": movies = true; break;                                       // developer (1.2.0): list SFXGame.pcc's GFx movies
                case "--movie" when i + 1 < args.Length: movieArg = args[++i]; break;           // developer (1.2.0): the movie --gfx dumps
                case "--gfxinfo" when i + 1 < args.Length: gfxInfo = args[++i]; break;       // developer (1.2.0): sprites of a dumped movie
                case "--pcc" when i + 1 < args.Length: pccArg = args[++i]; break;            // developer (1.2.0): the package --me2 reads (SFXGame.pcc)
                case "-h": case "--help": case "/?":
                    Console.WriteLine("ExtranetCoop_TextureCache [--game <dir>] [--out <dir>] [--max <px>] [--full] [--list] [--wait]");
                    return 0;
                default: Console.WriteLine($"Unknown argument '{args[i]}' (--help lists them)"); return 2;
            }
        }

        if (gfxInfo != null)
        {
            PowerIcons.Describe(File.ReadAllBytes(gfxInfo), Console.WriteLine);
            return 0;
        }
        if (me1 && (movies || movieArg != null || pccArg != null)) return RunMe2Dev(game, movies, movieArg, gfxOut, pccArg, "ME1", "MassEffect1.exe");
        // 2.2.0 (ME1 Code, J5): ME1's mod starts this tool with --game <Game\ME1>, as ME2's does
        if (me1 || (game != null && File.Exists(Path.Combine(game.Trim('"'), "Binaries", "Win64", "MassEffect1.exe")))) return RunMe1(game, outDir, wait);
        if (me2 || movies || movieArg != null || pccArg != null) { if (me2 && !movies && movieArg == null && gfxOut == null) return RunMe2(game, outDir, wait); return RunMe2Dev(game, movies, movieArg, gfxOut, pccArg); }
        // 1.2.0 (ME2 Code): ME2's mod starts this tool with --game <Game\ME2> (PictureCache::StartTool): that folder means ME2
        if (game != null && File.Exists(Path.Combine(game.Trim('"'), "Binaries", "Win64", "MassEffect2.exe"))) return RunMe2(game, outDir, wait);

        if (iconsFrom != null)
        {
            string dir = outDir ?? Path.GetDirectoryName(Path.GetFullPath(iconsFrom));
            var icons = spriteArg >= 0 ? PowerIcons.Export(File.ReadAllBytes(iconsFrom), dir, PowerIconPx, Console.WriteLine, "sprite#", allFrames: true, sprite: spriteArg)
                      : mostLabels ? PowerIcons.Export(File.ReadAllBytes(iconsFrom), dir, PowerIconPx, Console.WriteLine, Me2IconMovie + "#", mostLabels: true, allFrames: true)
                                   : PowerIcons.Export(File.ReadAllBytes(iconsFrom), dir, PowerIconPx, Console.WriteLine);
            // a contact sheet on the game's panel colour (frame order), to look at them all at once
            const int cols = 12, cell = 72;
            int rows = (icons.Count + cols - 1) / cols;
            // 2.0.1: Lanczos3 (was ImageSharp's default bicubic), so the sheet's pixels differ a little from 1.x's
            var sheet = new Rgba(cols * cell, Math.Max(1, rows) * cell, 5, 24, 49, 255);
            for (int n = 0; n < icons.Count; n++)
            {
                Rgba icon = Rgba.LoadPng(Path.Combine(dir, icons[n].file)).Resize(cell - 8, cell - 8);
                sheet.DrawOver(icon, (n % cols) * cell + 4, (n / cols) * cell + 4);
            }
            sheet.SavePng(Path.Combine(dir, "_sheet.png"));
            File.WriteAllLines(Path.Combine(dir, "_sheet.txt"), icons.Select((e, n) => $"{n / cols},{n % cols}	{e.key}	{e.label}"));
            Console.WriteLine($"{icons.Count} power icons in {dir} (_sheet.png)");
            return icons.Count > 0 ? 0 : 1;
        }

        string me3 = ResolveMe3(game);
        if (me3 == null)
        {
            Console.WriteLine("Could not find Mass Effect 3 Legendary Edition. Give its folder: --game \"<...>\\Mass Effect Legendary Edition\"");
            return 3;
        }
        if (wait && Process.GetProcessesByName("MassEffect3").Length > 0)
        {
            Console.WriteLine("Waiting for Mass Effect 3 to close (quit the game; this window builds the picture cache then)...");
            while (Process.GetProcessesByName("MassEffect3").Length > 0) Thread.Sleep(2000);
            Thread.Sleep(2000);   // let the game's files close
        }
        if (Process.GetProcessesByName("MassEffect3").Length > 0)
        {
            Console.WriteLine("Mass Effect 3 is running. Close the game, then run this again.");
            return 4;
        }
        string mod3 = ModName(me3, 3);
        outDir ??= Path.Combine(me3, "Binaries", "Win64", "ASI", mod3 + "_cache");
        try { Directory.CreateDirectory(outDir); }
        catch (Exception e)
        {
            Console.WriteLine($"Can't write {outDir}: {e.Message}\nRun this as administrator if the game is under Program Files.");
            return 5;
        }
        s_log = new StreamWriter(Path.Combine(outDir, "TextureCache.log"), false, new UTF8Encoding(false)) { AutoFlush = true };
        Say($"{mod3} picture cache {ToolVersion}, {DateTime.Now:yyyy-MM-dd HH:mm:ss}");
        Say($"Game: {me3}");
        Say($"Cache: {outDir} (longest side {maxPx} px)");

        var watch = Stopwatch.StartNew();
        // 2.0.0: the game's decompressor, loaded from the game's own folder (never copied next to the tool, nor into a zip)
        if (!Oodle.Load(me3))
        {
            Say("The game's decompressor (oo2core_8_win64.dll) wasn't found next to MassEffect3.exe.");
            return 6;
        }

        if (gfxOut != null)
        {
            string sfx = Path.Combine(me3, "BioGame", "CookedPCConsole", "SFXGame.pcc");
            byte[] gfx = MovieBytes(sfx, PowerIconMovie);
            if (gfx == null) { Say($"{PowerIconMovie} not found in {sfx}"); return 7; }
            File.WriteAllBytes(gfxOut, gfx);
            Say($"Wrote {gfx.Length} bytes of {PowerIconMovie} to {gfxOut}");
            return 0;
        }

        var packages = FindPackages(Path.Combine(me3, "BioGame"), full);
        Say($"{packages.Count} packages to look in");
        Func<string, string> tfc = TfcFinder(Path.Combine(me3, "BioGame"));
        var found = new Dictionary<string, Entry>(StringComparer.OrdinalIgnoreCase);
        int failed = 0;
        var par = new ParallelOptions { MaxDegreeOfParallelism = Math.Clamp(Environment.ProcessorCount, 1, 8) };

        // 2.0.0: pass 1 (in parallel) finds every copy and its top mip; the winners are picked in package order as 1.2.0 did
        // (a texture can sit in several packages, or only its low mips: keep the largest copy, the first one on a tie)
        var copies = new ConcurrentBag<Copy>();
        Parallel.For(0, packages.Count, par, i =>
        {
            string pcc = packages[i];
            Package pkg;
            try { pkg = Package.Open(pcc); }
            catch (Exception e) { Say($"  {Path.GetFileName(pcc)}: can't read it ({e.Message})"); return; }
            using (pkg)
            {
                foreach (Package.ExportEntry exp in pkg.Exports)
                {
                    if (exp.SerialSize <= 0 || pkg.ClassName(exp) != "Texture2D") continue;
                    string path = pkg.FullPath(exp.Index);
                    if (!Wanted(path)) continue;
                    try
                    {
                        Texture tex = Texture.Read(pkg, exp);
                        Texture.Mip top = tex.TopMip;
                        if (top != null) copies.Add(new Copy(i, exp.Index, path, top.Width, top.Height));
                    }
                    catch (Exception e)
                    {
                        Interlocked.Increment(ref failed);
                        Say($"  {path} in {Path.GetFileName(pcc)}: FAILED ({e.Message})");
                    }
                    pkg.DropCache();
                }
            }
        });
        var winners = new Dictionary<string, Copy>(StringComparer.OrdinalIgnoreCase);
        foreach (Copy c in copies.OrderBy(c => c.Package).ThenBy(c => c.Export))
            if (!winners.TryGetValue(c.Path, out Copy have) || have.Width < c.Width) winners[c.Path] = c;

        if (listOnly)
            foreach (Copy c in winners.Values)
                found[c.Path] = new Entry(c.Path, "", c.Width, c.Height, c.Width, Path.GetFileName(packages[c.Package]));
        else
        {
            // pass 2 (in parallel, one package per worker at a time): decode and write the winners
            var made = new ConcurrentBag<Entry>();
            Parallel.ForEach(winners.Values.GroupBy(c => c.Package), par, group =>
            {
                string pcc = packages[group.Key];
                try
                {
                    using Package pkg = Package.Open(pcc);
                    foreach (Copy c in group.OrderBy(c => c.Export))
                    {
                        try
                        {
                            Entry e = Export(pkg, pkg.Exports[c.Export - 1], c.Path, outDir, maxPx, tfc, Path.GetFileName(pcc));
                            if (e != null) made.Add(e);
                        }
                        catch (Exception e)
                        {
                            Interlocked.Increment(ref failed);
                            Say($"  {c.Path} in {Path.GetFileName(pcc)}: FAILED ({e.Message})");
                        }
                        pkg.DropCache();
                    }
                }
                catch (Exception e) { Say($"  {Path.GetFileName(pcc)}: can't read it ({e.Message})"); }
            });
            foreach (Entry e in made) found[e.Path] = e;
        }

        // 1.1.0 (v0.18.16): the power icons, rendered from the GFx movie (PowerIcons.cs)
        int iconCount = 0;
        if (!listOnly)
        {
            try
            {
                string sfx = Path.Combine(me3, "BioGame", "CookedPCConsole", "SFXGame.pcc");
                byte[] gfx = MovieBytes(sfx, PowerIconMovie);
                if (gfx == null) Say($"  {PowerIconMovie} not found in SFXGame.pcc: no power pictures");
                else
                    foreach (var (key, file, label) in PowerIcons.Export(gfx, outDir, PowerIconPx, Say))
                    {
                        found[key] = new Entry(key, file, PowerIconPx, PowerIconPx, PowerIconPx, "SFXGame.pcc");
                        ++iconCount;
                    }
            }
            catch (Exception e) { Say($"  power icons: FAILED ({e.Message})"); }
        }

        var list = found.Values.OrderBy(e => e.Path, StringComparer.OrdinalIgnoreCase).ToList();
        foreach (Entry e in list) Say($"  {e.Path} -> {e.File} {e.Width}x{e.Height} (from {e.Package}, {e.SourceWidth} px wide there)");
        if (!listOnly) WriteIndex(outDir, list, "LE3", mod3);
        Say($"{(listOnly ? "Found" : "Exported")} {list.Count} pictures ({list.Count(e => e.Path.StartsWith(Prefixes[0], StringComparison.OrdinalIgnoreCase))} weapons, " +
            $"{list.Count(e => e.Path.StartsWith(Prefixes[1], StringComparison.OrdinalIgnoreCase))} outfits, {iconCount} power icons), {failed} failed, in {watch.Elapsed.TotalSeconds:0.0} s.");
        if (!listOnly) Say("Start the game again: the squad menu shows them from its next launch.");
        return list.Count > 0 ? 0 : 1;
    }

    // 1.2.0 (ME2 Code, the user's decision 7 Nov): ME2's squad menu power pictures. ME2 LE keeps its GUI movies in
    // Startup_INT.pcc; the squad screen's GUI_SF_RecordScreen.RecordScreen holds the power icons (a rank's Icon is its frame).
    // Output as ME3's: <out>\PowerIcon_<frame>.png and index.txt/json, keys "GUI_SF_RecordScreen.RecordScreen#<frame>";
    // default <out> = <ME2>\Binaries\Win64\ASI\ME2LECoop_cache. No weapon or outfit pictures for ME2 yet.
    private const string Me2IconMovie = "GUI_SF_RecordScreen.RecordScreen";
    private static string ResolveMe2(string given)
    {
        if (given != null)
        {
            string g = given.Trim('"');
            foreach (string c in new[] { g, Path.Combine(g, "Game", "ME2"), Path.Combine(Path.GetDirectoryName(g) ?? "", "ME2") })
                if (File.Exists(Path.Combine(c, "Binaries", "Win64", "MassEffect2.exe"))) return Path.GetFullPath(c);
        }
        string me3 = ResolveMe3(given);
        string me2 = me3 == null ? null : Path.Combine(Path.GetDirectoryName(me3) ?? "", "ME2");
        return me2 != null && File.Exists(Path.Combine(me2, "Binaries", "Win64", "MassEffect2.exe")) ? Path.GetFullPath(me2) : null;
    }

    private static int RunMe2(string given, string outDir, bool wait)
    {
        string me2 = ResolveMe2(given);
        if (me2 == null) { Console.WriteLine("Could not find Mass Effect 2 Legendary Edition. Give its folder: --game \"<...>\\Mass Effect Legendary Edition\""); return 3; }
        if (wait && Process.GetProcessesByName("MassEffect2").Length > 0)
        {
            Console.WriteLine("Waiting for Mass Effect 2 to close (quit the game; this window builds the picture cache then)...");
            while (Process.GetProcessesByName("MassEffect2").Length > 0) Thread.Sleep(2000);
            Thread.Sleep(2000);
        }
        if (Process.GetProcessesByName("MassEffect2").Length > 0) { Console.WriteLine("Mass Effect 2 is running. Close the game, then run this again."); return 4; }
        string mod2 = ModName(me2, 2);
        outDir ??= Path.Combine(me2, "Binaries", "Win64", "ASI", mod2 + "_cache");
        try { Directory.CreateDirectory(outDir); }
        catch (Exception e) { Console.WriteLine($"Can't write {outDir}: {e.Message}\nRun this as administrator if the game is under Program Files."); return 5; }
        s_log = new StreamWriter(Path.Combine(outDir, "TextureCache.log"), false, new UTF8Encoding(false)) { AutoFlush = true };
        Say($"{mod2} picture cache {ToolVersion}, {DateTime.Now:yyyy-MM-dd HH:mm:ss}");
        Say($"Game: {me2}");
        Say($"Cache: {outDir}");
        var watch = Stopwatch.StartNew();
        if (!Oodle.Load(me2)) { Say("The game's decompressor (oo2core_*) wasn't found next to MassEffect2.exe."); return 6; }
        var list = new List<Entry>();
        string pcc = Path.Combine(me2, "BioGame", "CookedPCConsole", "Startup_INT.pcc");
        try
        {
            byte[] gfx = MovieBytes(pcc, Me2IconMovie);
            if (gfx == null) Say($"  {Me2IconMovie} not found in Startup_INT.pcc: no power pictures");
            else
                foreach (var (key, file, label) in PowerIcons.Export(gfx, outDir, PowerIconPx, Say, Me2IconMovie + "#", mostLabels: true, allFrames: true))
                    list.Add(new Entry(key, file, PowerIconPx, PowerIconPx, PowerIconPx, "Startup_INT.pcc"));
        }
        catch (Exception e) { Say($"  power icons: FAILED ({e.Message})"); }
        foreach (Entry e in list) Say($"  {e.Path} -> {e.File}");
        WriteIndex(outDir, list, "LE2", mod2);
        Say($"Exported {list.Count} power icons in {watch.Elapsed.TotalSeconds:0.0} s. Start the game again: the squad menu shows them from its next launch.");
        return list.Count > 0 ? 0 : 1;
    }

    // 2.2.0 (ME1 Code, J5, DECISIONS b40fbc57: ME3-style weapon mods with pictures in ME1's squad menu). ME1 has no weapon or mod
    // textures: its inventory draws vector icons from the movie GUI_SF_Inventory.PCInventory, choosing the frame with
    // gotoAndStop(<the game's number>) (the movie's ActionScript, measured): ItemIcon = the item category's GuiIcon (sprite 88,
    // frames labelled Pistols, Shotguns, Rifles, Sniper, ..., weaponmod, ammomod), IconCompanies = the manufacturer's nIcon
    // (sprite 56, 48 logos), the XMod icons = the mod's item property Icon (sprite 181, 119 frames; 0 = none). Keys are
    // "GUI_SF_Inventory.PCInventory#cat<n>", "#maker<n>", "#mod<n>", n being the game's number (= the frame).
    private const string Me1InvMovie = "PCInventory";
    private const string Me1KeyPrefix = "GUI_SF_Inventory.PCInventory#";
    private static readonly (string kind, int sprite, int frames)[] Me1IconSets = { ("cat", 88, 29), ("maker", 56, 48), ("mod", 181, 119) };

    private static string ResolveMe1(string given)
    {
        if (given != null)
        {
            string g = given.Trim('"');
            foreach (string c in new[] { g, Path.Combine(g, "Game", "ME1"), Path.Combine(Path.GetDirectoryName(g) ?? "", "ME1") })
                if (File.Exists(Path.Combine(c, "Binaries", "Win64", "MassEffect1.exe"))) return Path.GetFullPath(c);
        }
        string me3 = ResolveMe3(given);
        string me1 = me3 == null ? null : Path.Combine(Path.GetDirectoryName(me3) ?? "", "ME1");
        return me1 != null && File.Exists(Path.Combine(me1, "Binaries", "Win64", "MassEffect1.exe")) ? Path.GetFullPath(me1) : null;
    }

    private static int RunMe1(string given, string outDir, bool wait)
    {
        string me1 = ResolveMe1(given);
        if (me1 == null) { Console.WriteLine("Could not find Mass Effect Legendary Edition (ME1). Give its folder: --game \"<...>\\Mass Effect Legendary Edition\""); return 3; }
        if (wait && Process.GetProcessesByName("MassEffect1").Length > 0)
        {
            Console.WriteLine("Waiting for Mass Effect to close (quit the game; this window builds the picture cache then)...");
            while (Process.GetProcessesByName("MassEffect1").Length > 0) Thread.Sleep(2000);
            Thread.Sleep(2000);
        }
        if (Process.GetProcessesByName("MassEffect1").Length > 0) { Console.WriteLine("Mass Effect is running. Close the game, then run this again."); return 4; }
        string mod1 = ModName(me1, 1);
        outDir ??= Path.Combine(me1, "Binaries", "Win64", "ASI", mod1 + "_cache");
        try { Directory.CreateDirectory(outDir); }
        catch (Exception e) { Console.WriteLine($"Can't write {outDir}: {e.Message}\nRun this as administrator if the game is under Program Files."); return 5; }
        s_log = new StreamWriter(Path.Combine(outDir, "TextureCache.log"), false, new UTF8Encoding(false)) { AutoFlush = true };
        Say($"{mod1} picture cache {ToolVersion}, {DateTime.Now:yyyy-MM-dd HH:mm:ss}");
        Say($"Game: {me1}");
        Say($"Cache: {outDir}");
        var watch = Stopwatch.StartNew();
        if (!Oodle.Load(me1)) { Say("The game's decompressor (oo2core_*) wasn't found next to MassEffect1.exe."); return 6; }
        var list = new List<Entry>();
        string pcc = Path.Combine(me1, "BioGame", "CookedPCConsole", "GUI_SF_Inventory.pcc");
        try
        {
            byte[] gfx = MovieBytes(pcc, Me1InvMovie);
            if (gfx == null) Say($"  {Me1InvMovie} not found in GUI_SF_Inventory.pcc: no item pictures");
            else
                foreach (var (kind, sprite, frames) in Me1IconSets)
                    foreach (var (key, file, label) in PowerIcons.Export(gfx, outDir, PowerIconPx, Say, Me1KeyPrefix + kind, allFrames: true,
                                                                         sprite: sprite, filePrefix: "Item_" + kind + "_", expectFrames: frames))
                        list.Add(new Entry(key, file, PowerIconPx, PowerIconPx, PowerIconPx, "GUI_SF_Inventory.pcc"));
        }
        catch (Exception e) { Say($"  item icons: FAILED ({e.Message})"); }
        foreach (Entry e in list) Say($"  {e.Path} -> {e.File}");
        WriteIndex(outDir, list, "LE1", mod1);
        Say($"Exported {list.Count} item icons in {watch.Elapsed.TotalSeconds:0.0} s. Start the game again: the squad menu shows them from its next launch.");
        return list.Count > 0 ? 0 : 1;
    }

    // 1.2.0 (ME2 Code): developer modes on ME2 LE (Game\ME2, MassEffect2.exe); ME3's run is unchanged
    // 2.2.0 (ME1 Code, J5): the same modes on ME1 LE (Game\ME1, MassEffect1.exe) with --me1
    private static int RunMe2Dev(string given, bool movies, string movie, string gfxOut, string pcc, string folder = "ME2", string exe = "MassEffect2.exe")
    {
        string me3 = ResolveMe3(given);
        string root = me3 == null ? null : Path.GetDirectoryName(me3);
        string me2 = root == null ? null : Path.Combine(root, folder);
        if (me2 == null || !File.Exists(Path.Combine(me2, "Binaries", "Win64", exe)))
        {
            Console.WriteLine($"Could not find {folder} LE next to Mass Effect 3 LE (Game\\{folder}). Give the LE folder: --game \"<...>\\Mass Effect Legendary Edition\"");
            return 3;
        }
        if (!Oodle.Load(me2)) { Console.WriteLine($"The game's decompressor (oo2core_*) wasn't found next to {exe}."); return 6; }
        string sfx = Path.Combine(me2, "BioGame", "CookedPCConsole", pcc ?? "SFXGame.pcc");
        if (movies)
        {
            using Package p = Package.Open(sfx);
            foreach (var (path, size) in p.Exports.Where(e => p.ClassName(e) == "GFxMovieInfo").Select(e => (p.FullPath(e.Index), e.SerialSize))
                                                  .OrderBy(e => e.Item1, StringComparer.Ordinal))
                Console.WriteLine($"  {path}  ({size} bytes)");
            return 0;
        }
        if (gfxOut != null && movie != null)
        {
            byte[] gfx = MovieBytes(sfx, movie);
            if (gfx == null) { Console.WriteLine($"{movie} not found in {sfx}"); return 7; }
            File.WriteAllBytes(gfxOut, gfx);
            Console.WriteLine($"Wrote {gfx.Length} bytes of {movie} to {gfxOut}");
            PowerIcons.Describe(gfx, Console.WriteLine);
            return 0;
        }
        Console.WriteLine("--me2 takes --movies, or --gfx <file> --movie <path>");
        return 2;
    }

    private sealed record Entry(string Path, string File, int Width, int Height, int SourceWidth, string Package);
    private sealed record Copy(int Package, int Export, string Path, int Width, int Height);

    // 2.0.0: a GFx movie's bytes (its RawData byte array), or null when the package has no export of that path
    private static byte[] MovieBytes(string pcc, string fullPath)
    {
        using Package p = Package.Open(pcc);
        Package.ExportEntry e = p.Exports.FirstOrDefault(x => p.FullPath(x.Index) == fullPath);
        if (e == null) return null;
        byte[] data = p.ExportData(e);
        return Package.ByteArrayValue(data, Package.Get(p.ReadProperties(data, out _), "RawData"));
    }

    // 2.0.0: <name>.tfc in CookedPCConsole or any DLC's CookedPCConsole (for textures whose top mips are stored there)
    private static Func<string, string> TfcFinder(string bioGame)
    {
        var map = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        var dirs = new List<string> { Path.Combine(bioGame, "CookedPCConsole") };
        string dlc = Path.Combine(bioGame, "DLC");
        if (Directory.Exists(dlc)) dirs.AddRange(Directory.GetDirectories(dlc).Select(d => Path.Combine(d, "CookedPCConsole")).OrderBy(d => d));
        foreach (string d in dirs.Where(Directory.Exists))
            foreach (string f in Directory.GetFiles(d, "*.tfc"))
                map.TryAdd(Path.GetFileNameWithoutExtension(f), f);
        return name => map.TryGetValue(name, out string f) ? f : null;
    }

    private static bool Wanted(string path) => path != null && Prefixes.Any(p => path.StartsWith(p, StringComparison.OrdinalIgnoreCase));

    private static void Say(string line)
    {
        lock (s_sayLock)
        {
            Console.WriteLine(line);
            s_log?.WriteLine(line);
        }
    }

    // The smallest mip whose longest side still reaches maxPx (no upscaling, little downscaling), as a PNG.
    private static Entry Export(Package pkg, Package.ExportEntry exp, string path, string outDir, int maxPx, Func<string, string> tfc, string package)
    {
        Texture tex = Texture.Read(pkg, exp);
        Texture.Mip top = tex.TopMip;
        if (top == null) return null;
        Texture.Mip use = top;
        foreach (Texture.Mip m in tex.Mips)
        {
            if (m.Empty) continue;
            if (Math.Max(m.Width, m.Height) >= maxPx && Math.Max(m.Width, m.Height) < Math.Max(use.Width, use.Height)) use = m;
        }
        byte[] raw = tex.MipBytes(use, tfc);
        Rgba img = Texture.Decode(raw, use.Width, use.Height, tex.Format);
        if (Math.Max(img.Width, img.Height) > maxPx)
        {
            double k = (double)maxPx / Math.Max(img.Width, img.Height);
            img = img.Resize(Math.Max(1, (int)(img.Width * k)), Math.Max(1, (int)(img.Height * k)));
        }
        string file = FileNameOf(path);
        img.SavePng(Path.Combine(outDir, file));
        return new Entry(path, file, img.Width, img.Height, top.Width, package);
    }

    private static string FileNameOf(string path)
    {
        var sb = new StringBuilder();
        foreach (char c in path) sb.Append(char.IsLetterOrDigit(c) || c == '_' || c == '.' || c == '-' ? c : '_');
        return sb + ".png";
    }

    // 2.1.0: the mod's name in that game: ExtranetCoop_ME<n> once its ASI is renamed (Tier 2), else ME<n>LECoop
    private static string ModName(string gameDir, int n) =>
        File.Exists(Path.Combine(gameDir, "Binaries", "Win64", "ASI", $"ExtranetCoop_ME{n}.asi")) ? $"ExtranetCoop_ME{n}" : $"ME{n}LECoop";

    // index.txt: one picture a line, "path<TAB>file<TAB>width<TAB>height" (the mod reads this); index.json for people
    private static void WriteIndex(string outDir, List<Entry> list, string gameId = "LE3", string mod = "ME3LECoop")
    {
        var txt = new StringBuilder("# " + mod + " picture cache 1\n");
        var json = new StringBuilder("{\n  \"version\": 1,\n  \"game\": \"" + gameId + "\",\n  \"made\": \"" + DateTime.Now.ToString("s") + "\",\n  \"textures\": [\n");
        for (int i = 0; i < list.Count; i++)
        {
            Entry e = list[i];
            txt.Append(e.Path).Append('\t').Append(e.File).Append('\t').Append(e.Width).Append('\t').Append(e.Height).Append('\n');
            json.Append("    { \"path\": \"").Append(e.Path).Append("\", \"file\": \"").Append(e.File).Append("\", \"width\": ").Append(e.Width)
                .Append(", \"height\": ").Append(e.Height).Append(", \"package\": \"").Append(e.Package).Append("\" }").Append(i + 1 < list.Count ? ",\n" : "\n");
        }
        json.Append("  ]\n}\n");
        File.WriteAllText(Path.Combine(outDir, "index.txt"), txt.ToString(), new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(outDir, "index.json"), json.ToString(), new UTF8Encoding(false));
    }

    private static List<string> FindPackages(string bioGame, bool full)
    {
        var dirs = new List<string> { Path.Combine(bioGame, "CookedPCConsole") };
        string dlc = Path.Combine(bioGame, "DLC");
        if (Directory.Exists(dlc))
            dirs.AddRange(Directory.GetDirectories(dlc).Select(d => Path.Combine(d, "CookedPCConsole")).Where(Directory.Exists).OrderBy(d => d));
        var files = new List<string>();
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (string d in dirs)
            foreach (string pattern in full ? new[] { "*.pcc" } : PackagePatterns)
                foreach (string f in Directory.GetFiles(d, pattern))
                    if (seen.Add(f)) files.Add(f);
        return files;
    }

    // --game: the LE folder, Game\ME3 or BioGame; otherwise Steam's libraries, the EA app's registry key, common folders
    private static string ResolveMe3(string given)
    {
        static string Me3Of(string dir)
        {
            if (string.IsNullOrEmpty(dir)) return null;
            foreach (string c in new[] { dir, Path.Combine(dir, "Game", "ME3"), Path.GetDirectoryName(dir) ?? "" })
                if (File.Exists(Path.Combine(c, "Binaries", "Win64", "MassEffect3.exe"))) return Path.GetFullPath(c);
            return null;
        }
        if (given != null) return Me3Of(given.Trim('"'));
        var cands = new List<string>();
        try
        {
            if (Registry.GetValue(@"HKEY_CURRENT_USER\Software\Valve\Steam", "SteamPath", null) is string steam)
            {
                cands.Add(Path.Combine(steam, "steamapps", "common", "Mass Effect Legendary Edition"));
                string vdf = Path.Combine(steam, "steamapps", "libraryfolders.vdf");
                if (File.Exists(vdf))
                    foreach (System.Text.RegularExpressions.Match m in System.Text.RegularExpressions.Regex.Matches(File.ReadAllText(vdf), "\"path\"\\s+\"([^\"]+)\""))
                        cands.Add(Path.Combine(m.Groups[1].Value.Replace(@"\\", @"\"), "steamapps", "common", "Mass Effect Legendary Edition"));
            }
            foreach (string key in new[] { @"HKEY_LOCAL_MACHINE\SOFTWARE\BioWare\Mass Effect Legendary Edition", @"HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\BioWare\Mass Effect Legendary Edition" })
                if (Registry.GetValue(key, "Install Dir", null) is string ea) cands.Add(ea);
        }
        catch { }
        foreach (DriveInfo d in DriveInfo.GetDrives().Where(d => d.DriveType == DriveType.Fixed))
        {
            cands.Add(Path.Combine(d.RootDirectory.FullName, "SteamLibrary", "steamapps", "common", "Mass Effect Legendary Edition"));
            cands.Add(Path.Combine(d.RootDirectory.FullName, "Program Files", "EA Games", "Mass Effect Legendary Edition"));
            cands.Add(Path.Combine(d.RootDirectory.FullName, "Program Files (x86)", "Steam", "steamapps", "common", "Mass Effect Legendary Edition"));
        }
        return cands.Select(Me3Of).FirstOrDefault(c => c != null);
    }
}
