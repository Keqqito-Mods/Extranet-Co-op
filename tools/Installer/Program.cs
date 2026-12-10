// The Extranet Co-op installer: Mass Effect 1, 2 and 3 Legendary Edition (ME1LECoop / ME2LECoop / ME3LECoop).
// 1.1.0 (13 Nov 2026, DECISIONS a1b70116, Tier 1 rename): "Install Extranet Co-op.exe", the package folders "Extranet Co-op ME<n>"
// (the old ME<n>LE_Coop_Mod still found); the files it installs keep their names (ME<n>LECoop.asi ...).
// 2.0.0 (13 Nov 2026, DECISIONS 706e3426, the Tier 2 rename): a game's mod is ExtranetCoop_ME<n> (ME<n>LECoop in older packages).
// It installs whichever name the package has and never leaves both ASIs (both would load): the other name's ASI becomes .asi.bak.
// From the old name it carries the settings (<old>.ini -> <new>.ini when the new one is missing), moves the picture cache
// (<old>_cache -> <new>_cache) and removes the old picture tool folder (never a .png or oo2core*).
// User decisions 8 Nov 2026 (via the coordinator): a .NET 10 program (~08:40) in one combined zip beside the per-game zips (~09:45);
// it just does it: finds the game (asks for the folder only if it can't), copies every mod the zip carries into its game, runs the
// picture cache, ends with "press any key". A missing ASI loader is installed past with a clear warning.
//
// Rules: it never copies into a game that is running; it ships no pictures and never the game's Oodle DLL (the cache is made from
// the player's own game files; TextureCache 2.0.0 loads the game's oo2core_8_win64.dll from its Binaries\Win64 and copies nothing); it touches only the
// games' Binaries\Win64\ASI folders and its own log next to the exe; it never installs or changes the ASI loader.
// 2.1.0 (26 Nov 2026, DECISIONS 324106cf, ME1 Code): the picture cache for ME1 too (picture tool 2.2.0 exports ME1's item icons; the tool takes Game\ME1).
using System.Diagnostics;
using System.Reflection;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using Microsoft.Win32;

namespace ME3Coop.Installer;

internal static class Program
{
    private sealed record GameInfo(int N, string Exe, string Title, bool Pictures)
    {
        public string NewMod => $"ExtranetCoop_ME{N}";   // 2.0.0: the name from the Tier 2 rename
        public string OldMod => $"ME{N}LECoop";          // the name before it
    }

    private static readonly GameInfo[] Games =
    {
        new(1, "MassEffect1.exe", "Mass Effect 1 LE", true),    // 2.1.0: ME1 too (picture tool 2.2.0, DECISIONS 324106cf)
        new(2, "MassEffect2.exe", "Mass Effect 2 LE", true),
        new(3, "MassEffect3.exe", "Mass Effect 3 LE", true),
    };

    private static string s_here;
    private static StreamWriter s_log;
    private static readonly List<string> s_warnings = new();

    [STAThread]
    private static int Main(string[] args)
    {
        string game = null;
        bool noPictures = false, elevated = false, noWait = false;
        for (int i = 0; i < args.Length; i++)
        {
            switch (args[i].ToLowerInvariant())
            {
                case "--game" when i + 1 < args.Length: game = args[++i]; break;
                case "--nopictures": noPictures = true; break;
                case "--elevated": elevated = true; break;
                case "--nowait": noWait = true; break;
                case "-h": case "--help": case "/?":
                    Console.WriteLine("Install Extranet Co-op [--game \"<Mass Effect Legendary Edition folder>\"] [--nopictures] [--nowait]");
                    return 0;
            }
        }
        s_here = Path.GetDirectoryName(Environment.ProcessPath) ?? AppContext.BaseDirectory;
        try { s_log = new StreamWriter(Path.Combine(s_here, "install.log"), true, new UTF8Encoding(false)) { AutoFlush = true }; } catch { }
        int code;
        try { code = Run(game, noPictures, elevated); }
        catch (Exception e) { Say("The installer stopped on an error: " + e.Message, ConsoleColor.Red); code = 9; }
        if (!noWait && !elevated && !Console.IsInputRedirected)
        {
            Console.WriteLine();
            Console.WriteLine("Press any key to close this window.");
            Console.ReadKey(true);
        }
        s_log?.Dispose();
        return code;
    }

    private static void Say(string text, ConsoleColor? color = null)
    {
        if (color.HasValue) Console.ForegroundColor = color.Value;
        Console.WriteLine(text);
        if (color.HasValue) Console.ResetColor();
        try { s_log?.WriteLine($"{DateTime.Now:yyyy-MM-dd HH:mm:ss} {text}"); } catch { }
    }

    private static void Warn(string text) { s_warnings.Add(text); Say("WARNING: " + text, ConsoleColor.Yellow); }

    // this game's ASI folder in the package: <zip>\Extranet Co-op ME<n>\ASI (the combined zip from 0.21.0), <zip>\ME<n>LE_Coop_Mod\ASI
    // (older zips) or <zip>\ASI (one game's folder)
    private static string FindPackage(GameInfo g)
    {
        foreach (string dir in new[] { Path.Combine(s_here, $"Extranet Co-op ME{g.N}", "ASI"), Path.Combine(s_here, $"ME{g.N}LE_Coop_Mod", "ASI"), Path.Combine(s_here, "ASI") })
            if (File.Exists(Path.Combine(dir, g.NewMod + ".asi")) || File.Exists(Path.Combine(dir, g.OldMod + ".asi"))) return dir;
        return null;
    }

    // 2.0.0: the mod's name in a package or a game's ASI folder: the new name when its ASI is there, else the old one
    private static string ModIn(string asiDir, GameInfo g) => File.Exists(Path.Combine(asiDir, g.NewMod + ".asi")) ? g.NewMod : g.OldMod;

    // a Mass Effect Legendary Edition folder (with Game\ME1..3), or a folder inside it; null if it isn't one
    private static string ResolveLe(string dir)
    {
        if (string.IsNullOrWhiteSpace(dir)) return null;
        try
        {
            dir = Path.GetFullPath(dir.Trim().Trim('"').TrimEnd('\\'));
            for (string c = dir, up = null; c != null && up != c; up = c, c = Path.GetDirectoryName(c))
            {
                for (int n = 1; n <= 3; n++)
                    if (File.Exists(Path.Combine(c, "Game", $"ME{n}", "Binaries", "Win64", $"MassEffect{n}.exe"))) return c;
                if (c.Length <= 3) break;
            }
        }
        catch { }
        return null;
    }

    private static string FindLe()
    {
        var cands = new List<string>();
        try
        {
            foreach (string key in new[] { @"HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\BioWare\Mass Effect Legendary Edition", @"HKEY_LOCAL_MACHINE\SOFTWARE\BioWare\Mass Effect Legendary Edition" })
                if (Registry.GetValue(key, "Install Dir", null) is string ea && ea.Length > 0) cands.Add(ea);
            if (Registry.GetValue(@"HKEY_CURRENT_USER\Software\Valve\Steam", "SteamPath", null) is string steam)
            {
                cands.Add(Path.Combine(steam, "steamapps", "common", "Mass Effect Legendary Edition"));
                string vdf = Path.Combine(steam, "steamapps", "libraryfolders.vdf");
                if (File.Exists(vdf))
                    foreach (Match m in Regex.Matches(File.ReadAllText(vdf), "\"path\"\\s+\"([^\"]+)\""))
                        cands.Add(Path.Combine(m.Groups[1].Value.Replace(@"\\", @"\"), "steamapps", "common", "Mass Effect Legendary Edition"));
            }
        }
        catch { }
        foreach (DriveInfo d in DriveInfo.GetDrives().Where(d => d.DriveType == DriveType.Fixed))
        {
            string r = d.RootDirectory.FullName;
            cands.Add(Path.Combine(r, "SteamLibrary", "steamapps", "common", "Mass Effect Legendary Edition"));
            cands.Add(Path.Combine(r, "Program Files", "EA Games", "Mass Effect Legendary Edition"));
            cands.Add(Path.Combine(r, "Program Files (x86)", "Steam", "steamapps", "common", "Mass Effect Legendary Edition"));
            cands.Add(Path.Combine(r, "Program Files (x86)", "Origin Games", "Mass Effect Legendary Edition"));
        }
        return cands.Select(c => Directory.Exists(c) ? ResolveLe(c) : null).FirstOrDefault(c => c != null);
    }

    private static string AskLe()
    {
        while (true)
        {
            using var dlg = new FolderBrowserDialog
            {
                Description = "Where is Mass Effect Legendary Edition installed? Pick the \"Mass Effect Legendary Edition\" folder (the one with the Game folder in it).",
                UseDescriptionForTitle = true,
                ShowNewFolderButton = false,
            };
            if (dlg.ShowDialog() != DialogResult.OK) return null;
            string le = ResolveLe(dlg.SelectedPath);
            if (le != null) return le;
            MessageBox.Show("That folder doesn't have Mass Effect Legendary Edition in it (no Game\\ME3\\Binaries\\Win64\\MassEffect3.exe).\n" +
                            "Pick the folder named \"Mass Effect Legendary Edition\".", "Extranet Co-op installer");
        }
    }

    private static bool Writable(string dir)
    {
        try
        {
            Directory.CreateDirectory(dir);
            string probe = Path.Combine(dir, ".coop_write_test_" + Guid.NewGuid().ToString("N"));
            File.WriteAllText(probe, "x");
            File.Delete(probe);
            return true;
        }
        catch { return false; }
    }

    private static string Md5(string path)
    {
        using var md5 = MD5.Create();
        using var f = File.OpenRead(path);
        return Convert.ToHexString(md5.ComputeHash(f));
    }

    private static int Run(string game, bool noPictures, bool elevated)
    {
        Say($"Extranet Co-op installer {(typeof(Program).Assembly.GetName().Version is Version v ? $"{v.Major}.{v.Minor}.{v.Build}" : "?")}, {DateTime.Now:yyyy-MM-dd HH:mm}{(elevated ? " (as administrator)" : "")}", ConsoleColor.Cyan);
        var todo = Games.Where(g => FindPackage(g) != null).ToList();
        if (todo.Count == 0) { Say("This folder has no mod to install (no \"Extranet Co-op ME<n>\\ASI\" folder next to the installer).", ConsoleColor.Red); return 2; }
        Say("This package has: " + string.Join(", ", todo.Select(g => $"{ModIn(FindPackage(g), g)} for {g.Title}")));

        string le = game != null ? ResolveLe(game) : FindLe();
        if (game != null && le == null) Say($"The folder given ({game}) isn't a Mass Effect Legendary Edition install.", ConsoleColor.Yellow);
        if (le == null)
        {
            Say("Mass Effect Legendary Edition wasn't found where Steam or the EA app put it. Choose its folder in the window that opens.");
            le = AskLe();
            if (le == null) { Say("No folder chosen: nothing was installed.", ConsoleColor.Red); return 3; }
        }
        Say("Game folder: " + le);

        // administrator rights only when a game's folder isn't writable (e.g. under Program Files): one restart, elevated
        bool needAdmin = todo.Any(g =>
        {
            string win64 = Path.Combine(le, "Game", $"ME{g.N}", "Binaries", "Win64");
            return Directory.Exists(win64) && !Writable(Path.Combine(win64, "ASI"));
        });
        if (needAdmin && !elevated)
        {
            Say("The game folder needs administrator rights to write to; asking Windows for them (a UAC prompt).");
            var psi = new ProcessStartInfo(Environment.ProcessPath!) { UseShellExecute = true, Verb = "runas" };
            psi.ArgumentList.Add("--game"); psi.ArgumentList.Add(le); psi.ArgumentList.Add("--elevated");
            if (noPictures) psi.ArgumentList.Add("--nopictures");
            try { using var p = Process.Start(psi); p.WaitForExit(); return p.ExitCode; }
            catch { Say("Administrator rights were refused: nothing was installed. Run the installer again and accept the prompt, or copy the files by hand (each folder's INSTALL.txt).", ConsoleColor.Red); return 4; }
        }

        var installed = new List<GameInfo>();
        foreach (GameInfo g in todo)
        {
            string pkg = FindPackage(g);
            string win64 = Path.Combine(le, "Game", $"ME{g.N}", "Binaries", "Win64");
            Say("");
            Say(g.Title + ":", ConsoleColor.Cyan);
            if (!File.Exists(Path.Combine(win64, g.Exe))) { Say($"  not installed in this folder: skipped."); continue; }
            if (Process.GetProcessesByName(Path.GetFileNameWithoutExtension(g.Exe)).Length > 0)
            {
                Warn($"{g.Title} is running. Close it and run the installer again: its files were NOT changed (the mod is never replaced while the game runs).");
                continue;
            }
            // the ASI loader (ME3Tweaks Mod Manager's bink2w64 proxy): reported, never installed or changed here
            if (File.Exists(Path.Combine(win64, "bink2w64.dll")) && File.Exists(Path.Combine(win64, "bink2w64_original.dll"))) Say("  ASI loader: found.");
            else Warn($"{g.Title} has no ASI loader, so the game won't load the mod. Install ME3Tweaks Mod Manager (https://me3tweaks.com/modmanager/), " +
                      $"open its ASI Manager for {g.Title} and install the ASI loader; the files below work once it is there.");
            string asiDir = Path.Combine(win64, "ASI");
            Directory.CreateDirectory(asiDir);
            string mod = ModIn(pkg, g), other = mod == g.NewMod ? g.OldMod : g.NewMod;
            // the mod and the other files INSTALL.txt lists (steam_api64.dll, for playing over Steam)
            foreach (string f in new[] { mod + ".asi", "steam_api64.dll" })
            {
                string src = Path.Combine(pkg, f), dst = Path.Combine(asiDir, f);
                if (!File.Exists(src)) continue;
                if (File.Exists(dst) && Md5(src) == Md5(dst)) { Say($"  {f} is already this version."); continue; }
                if (f.EndsWith(".asi", StringComparison.OrdinalIgnoreCase) && File.Exists(dst))
                {
                    File.Copy(dst, dst + ".bak", true);                  // one backup of the copy it replaces (the loader skips .bak)
                    Say($"  the previous {f} is kept as {f}.bak");
                }
                File.Copy(src, dst, true);
                Say($"  copied {f}");
            }
            try { Migrate(asiDir, g, mod, other); }
            catch (Exception e) { Warn($"{g.Title}: moving over from {other} stopped: {e.Message}. Delete ASI\\{other}.asi by hand if it is still there."); }
            // the picture cache tool's folder (for the overlay's "Build the picture cache"), never any picture or Oodle DLL
            string tool = mod + "_TextureCache";
            if (g.Pictures && Directory.Exists(Path.Combine(pkg, tool)))
            {
                string from = Path.Combine(pkg, tool), to = Path.Combine(asiDir, tool);
                int copied = 0;
                foreach (string file in Directory.EnumerateFiles(from, "*", SearchOption.AllDirectories))
                {
                    string name = Path.GetFileName(file);
                    if (name.EndsWith(".png", StringComparison.OrdinalIgnoreCase) || name.StartsWith("oo2core", StringComparison.OrdinalIgnoreCase)) continue;
                    string dest = Path.Combine(to, Path.GetRelativePath(from, file));
                    // 1.0.1 (QA: "copied the picture cache tool" on every run): only files that differ
                    if (File.Exists(dest) && new FileInfo(dest).Length == new FileInfo(file).Length && Md5(dest) == Md5(file)) continue;
                    Directory.CreateDirectory(Path.GetDirectoryName(dest)!);
                    File.Copy(file, dest, true);
                    ++copied;
                }
                // 1.0.2 (TextureCache 2.0.0): files an older tool left that this one doesn't have (1.x: LegendaryExplorerCore and
                // its native DLLs) are removed; the folder holds only the tool (the cache is <Mod>_cache beside it)
                int removed = 0;
                if (Directory.Exists(to))
                {
                    foreach (string old in Directory.EnumerateFiles(to, "*", SearchOption.AllDirectories).ToList())
                    {
                        string name = Path.GetFileName(old);
                        if (name.EndsWith(".png", StringComparison.OrdinalIgnoreCase) || name.StartsWith("oo2core", StringComparison.OrdinalIgnoreCase)) continue;
                        if (File.Exists(Path.Combine(from, Path.GetRelativePath(to, old)))) continue;
                        try { File.Delete(old); ++removed; Say($"  removed {name} (an older picture cache tool's file)"); }
                        catch (Exception e) { Say($"  couldn't remove {old}: {e.Message}", ConsoleColor.Yellow); }
                    }
                }
                Say(copied > 0 || removed > 0 ? $"  copied the picture cache tool ({tool}, {copied} files)" : $"  the picture cache tool ({tool}) is already this version.");
            }
            installed.Add(g);
        }

        // the picture cache: the squad menu's pictures, made from this PC's own game files by the tool's code inside this exe; only
        // when it is out of date (user decision 8 Nov ~09:50): no cache, another tool version, or the game's packages changed
        var withPictures = installed.Where(g => g.Pictures).ToList();
        if (withPictures.Count > 0 && !noPictures)
        {
            foreach (GameInfo g in withPictures)
            {
                Say("");
                Say($"The picture cache for {g.Title}:", ConsoleColor.Cyan);
                string target = g.N == 3 ? le : Path.Combine(le, "Game", $"ME{g.N}");   // the tool takes Game\ME<n> for ME1/ME2, the LE folder for ME3
                string gameAsi = Path.Combine(le, "Game", $"ME{g.N}", "Binaries", "Win64", "ASI");
                string cache = Path.Combine(gameAsi, ModIn(gameAsi, g) + "_cache");   // the tool picks the same folder
                string stamp = CacheStamp(le, g), stampFile = Path.Combine(cache, "installer_stamp.txt");
                if (File.Exists(Path.Combine(cache, "index.txt")) && File.Exists(stampFile) && File.ReadAllText(stampFile) == stamp)
                {
                    Say("  picture cache up to date (same tool version and game files): skipped.");
                    continue;
                }
                Say("  making it from your game files (about two minutes; nothing is downloaded)...");
                int rc = RunPictureTool(new[] { "--game", target });
                if (rc == 0) { try { File.WriteAllText(stampFile, stamp); } catch { } }
                if (rc == 0) Say("  picture cache done.");
                else Warn($"The picture cache for {g.Title} didn't finish (code {rc}); the squad menu shows tiles until it is made (overlay -> Settings -> \"Build the picture cache\").");
            }
        }

        Say("");
        if (installed.Count > 0) Say("Installed: " + string.Join(", ", installed.Select(g => g.Title)) + ".", ConsoleColor.Green);
        if (s_warnings.Count > 0) Say($"Read the warnings above ({s_warnings.Count}); they are also in install.log next to the installer.", ConsoleColor.Yellow);
        return installed.Count > 0 ? (s_warnings.Count == 0 ? 0 : 1) : 5;
    }

    // 2.0.0 (the Tier 2 rename): after installing <mod>.asi, the other name's ASI goes to .asi.bak (never two copies loading);
    // from the old name: the settings carried over, the picture cache moved, the old picture tool folder removed
    private static void Migrate(string asiDir, GameInfo g, string mod, string other)
    {
        string otherAsi = Path.Combine(asiDir, other + ".asi");
        if (File.Exists(otherAsi))
        {
            string bak = otherAsi + ".bak";
            if (File.Exists(bak)) File.Delete(bak);
            File.Move(otherAsi, bak);
            Say($"  {other}.asi renamed to {other}.asi.bak, so only {mod}.asi loads");
        }
        if (mod != g.NewMod) return;                     // an older package: nothing to carry forward
        string ini = Path.Combine(asiDir, mod + ".ini"), oldIni = Path.Combine(asiDir, other + ".ini");
        if (!File.Exists(ini) && File.Exists(oldIni)) { File.Copy(oldIni, ini); Say($"  your settings carried over ({other}.ini -> {mod}.ini)"); }
        if (!g.Pictures) return;
        string cache = Path.Combine(asiDir, mod + "_cache"), oldCache = Path.Combine(asiDir, other + "_cache");
        if (!Directory.Exists(cache) && Directory.Exists(oldCache)) { Directory.Move(oldCache, cache); Say($"  the picture cache moved to {mod}_cache"); }
        string oldTool = Path.Combine(asiDir, other + "_TextureCache");
        if (Directory.Exists(oldTool))
        {
            foreach (string f in Directory.EnumerateFiles(oldTool, "*", SearchOption.AllDirectories).ToList())
            {
                string name = Path.GetFileName(f);
                if (name.EndsWith(".png", StringComparison.OrdinalIgnoreCase) || name.StartsWith("oo2core", StringComparison.OrdinalIgnoreCase)) continue;
                File.Delete(f);
            }
            if (!Directory.EnumerateFileSystemEntries(oldTool, "*", SearchOption.AllDirectories).Any(e => File.Exists(e)))
                Directory.Delete(oldTool, true);
            Say($"  removed the old picture cache tool ({other}_TextureCache)");
        }
    }

    // what the cache was made from: the picture tool's version and every package of the game (name, size, time). Any game update or
    // DLC change, or a new tool, makes another stamp, so the cache is made again; the same install gives the same stamp.
    private static string CacheStamp(string le, GameInfo g)
    {
        var sb = new StringBuilder();
        string toolVersion = "?";
        try { toolVersion = Assembly.Load("ExtranetCoop_TextureCache").GetName().Version?.ToString() ?? "?"; } catch { }
        sb.Append("tool ").Append(toolVersion).Append('\n');
        string bio = Path.Combine(le, "Game", $"ME{g.N}", "BioGame");
        long count = 0;
        ulong hash = 14695981039346656037UL;   // FNV-1a over "name|size|ticks" of every package, in name order
        if (Directory.Exists(bio))
            foreach (string f in Directory.EnumerateFiles(bio, "*.pcc", SearchOption.AllDirectories).OrderBy(f => f, StringComparer.OrdinalIgnoreCase))
            {
                var fi = new FileInfo(f);
                foreach (byte b in Encoding.UTF8.GetBytes(Path.GetRelativePath(bio, f).ToLowerInvariant() + "|" + fi.Length + "|" + fi.LastWriteTimeUtc.Ticks + "\n"))
                    hash = (hash ^ b) * 1099511628211UL;
                ++count;
            }
        sb.Append("packages ").Append(count).Append(' ').Append(hash.ToString("x16")).Append('\n');
        return sb.ToString();
    }

    // tools/TextureCache's own Main (its exe is built into this one), so no .NET runtime is needed for the pictures
    private static int RunPictureTool(string[] args)
    {
        try
        {
            Type t = Assembly.Load("ExtranetCoop_TextureCache").GetType("ME3Coop.TextureCache.Program", true);
            MethodInfo main = t.GetMethod("Main", BindingFlags.Static | BindingFlags.NonPublic | BindingFlags.Public);
            object r = main.Invoke(null, new object[] { args });
            return r is int i ? i : 0;
        }
        catch (TargetInvocationException e) { Say("  the picture tool failed: " + (e.InnerException?.Message ?? e.Message), ConsoleColor.Yellow); return 8; }
        catch (Exception e) { Say("  the picture tool couldn't start: " + e.Message, ConsoleColor.Yellow); return 7; }
    }
}
