// ME3LECoop picture cache 2.0.0: the game's own Oodle decompressor, called through P/Invoke (clean room, docs/CLEANROOM_texturecache.md).
//
// The Legendary Edition packages and texture caches store their data as Oodle-compressed blocks. The player's install has the
// decompressor next to the game's exe (Binaries\Win64\oo2core_8_win64.dll). This loads that file from the game folder at run time
// (nothing is copied, so the DLL never sits next to the tool or in a zip) and calls its OodleLZ_Decompress export.
using System.Runtime.InteropServices;

namespace ME3Coop.TextureCache;

internal static unsafe class Oodle
{
    // OodleLZ_Decompress(compBuf, compLen, rawBuf, rawLen, fuzzSafe, checkCRC, verbosity, decBufBase, decBufSize, fpCallback,
    //                    callbackUserData, decoderMemory, decoderMemorySize, threadPhase) -> bytes written, 0 on failure
    private static delegate* unmanaged<byte*, long, byte*, long, int, int, int, void*, long, void*, void*, void*, long, int, long> s_decompress;
    private static readonly object s_lock = new();
    public static string LoadedFrom { get; private set; }

    // the DLL in <game>\Binaries\Win64 (oo2core_8_win64.dll, or another oo2core_<n>_win64.dll if a game update renames it)
    public static string Find(string gameDir)
    {
        string bin = Path.Combine(gameDir, "Binaries", "Win64");
        string dll = Path.Combine(bin, "oo2core_8_win64.dll");
        if (File.Exists(dll)) return dll;
        if (!Directory.Exists(bin)) return null;
        return Directory.GetFiles(bin, "oo2core_*_win64.dll").OrderByDescending(f => f, StringComparer.OrdinalIgnoreCase).FirstOrDefault();
    }

    // loads the game's decompressor once per process (ME2's and ME3's are the same library; the first one found stays)
    public static bool Load(string gameDir)
    {
        lock (s_lock)
        {
            if (s_decompress != null) return true;
            string dll = Find(gameDir);
            if (dll == null) return false;
            if (!NativeLibrary.TryLoad(dll, out IntPtr lib)) return false;
            if (!NativeLibrary.TryGetExport(lib, "OodleLZ_Decompress", out IntPtr fn)) return false;
            s_decompress = (delegate* unmanaged<byte*, long, byte*, long, int, int, int, void*, long, void*, void*, void*, long, int, long>)fn;
            LoadedFrom = dll;
            return true;
        }
    }

    public static void Decompress(ReadOnlySpan<byte> src, Span<byte> dst)
    {
        if (s_decompress == null) throw new InvalidOperationException("the game's Oodle decompressor isn't loaded");
        long got;
        fixed (byte* s = src)
        fixed (byte* d = dst)
            got = s_decompress(s, src.Length, d, dst.Length, 1, 0, 0, null, 0, null, null, null, 0, 3);
        if (got != dst.Length) throw new InvalidDataException($"Oodle block: {got} bytes out of {dst.Length}");
    }
}
