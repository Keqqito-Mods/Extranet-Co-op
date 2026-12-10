// ME3LECoop picture cache 2.0.0: Texture2D exports of ME2/ME3 LE packages (clean room: docs/CLEANROOM_texturecache.md).
//
// Layout, measured on the games' files: the tagged properties (SizeX, SizeY, Format = an EPixelFormat name such as PF_BC7,
// TextureFileCacheName = the .tfc file's name), [ME2 only: one empty bulk-data header, 16 bytes], then a mip count and per mip:
//   bulk-data flags (u32), element count (= uncompressed bytes), size on disk, offset in the file, [the bytes, when stored in
//   the package], SizeX, SizeY.
// Flags seen: 0 = in the package, uncompressed; 0x1 = in the .tfc named by TextureFileCacheName; 0x20 = no data (a mip that
// isn't cooked); 0x1000 = Oodle-compressed (the bytes are a compressed chunk, as in the packages). 0x2 is taken as zlib.
// A .tfc file is a 16-byte GUID followed by such chunks; a mip's offset points at its chunk.
// Decoding: BC7 (and BC6) through BCnEncoder.Net (MIT); DXT1/DXT3/DXT5/BC4/BC5 and the uncompressed formats here. The BC1-BC5
// palettes use 5/6-bit endpoints widened by bit replication and integer interpolation rounded to nearest, (2a + b + 1) / 3 and
// (6a + b + 3) / 7 etc.: measured on Runt, that rule gives 1.2.0's pixels exactly (2048x4096 DXT5 outfit, 0 of 8.4 M pixels off),
// where truncation or float interpolation leave pixels 1 off.
using BCnEncoder.Decoder;
using BCnEncoder.Shared;

namespace ME3Coop.TextureCache;

internal sealed class Texture
{
    public const uint FlagExternal = 0x1, FlagZlib = 0x2, FlagEmpty = 0x20, FlagOodle = 0x1000;

    public sealed class Mip
    {
        public uint Flags;
        public int ElementCount, SizeOnDisk, OffsetInFile, Width, Height;
        public int DataPos = -1;    // where the bytes start in the export's data (stored in the package)
        public bool Empty => (Flags & FlagEmpty) != 0 || ElementCount <= 0 || (Flags & FlagExternal) == 0 && DataPos < 0;
    }

    public string Format, CacheName;
    public int SizeX, SizeY;
    public List<Mip> Mips = new();
    public byte[] Data;

    public Mip TopMip => Mips.FirstOrDefault(m => !m.Empty);

    public static Texture Read(Package pkg, Package.ExportEntry e) => Read(pkg, pkg.ExportData(e));

    public static Texture Read(Package pkg, byte[] data)
    {
        List<Package.Property> props = pkg.ReadProperties(data, out int pos);
        var t = new Texture
        {
            Data = data,
            SizeX = Package.IntValue(data, Package.Get(props, "SizeX")),
            SizeY = Package.IntValue(data, Package.Get(props, "SizeY")),
            Format = pkg.NameValue(data, Package.Get(props, "Format")),
            CacheName = pkg.NameValue(data, Package.Get(props, "TextureFileCacheName")),
        };
        var r = new SpanReader(data) { Pos = pos };
        if (pkg.Licensee == 168)
        {
            // ME2 LE: one more bulk-data header before the mips (flags, count, size, offset; empty in every texture measured)
            uint f = r.U32(); r.I32(); int size = r.I32(); r.I32();
            if ((f & (FlagExternal | FlagEmpty)) == 0 && size > 0) r.Skip(size);
        }
        int n = r.I32();
        if (n < 0 || n > 32) throw new InvalidDataException($"bad mip count {n}");
        for (int i = 0; i < n; i++)
        {
            var m = new Mip { Flags = r.U32(), ElementCount = r.I32(), SizeOnDisk = r.I32(), OffsetInFile = r.I32() };
            if ((m.Flags & (FlagExternal | FlagEmpty)) == 0 && m.SizeOnDisk > 0)
            {
                m.DataPos = r.Pos;
                r.Skip(m.SizeOnDisk);
            }
            m.Width = r.I32();
            m.Height = r.I32();
            t.Mips.Add(m);
        }
        return t;
    }

    // a mip's uncompressed bytes; tfcs maps a cache name (no extension) to its file
    public byte[] MipBytes(Mip m, Func<string, string> tfcPath)
    {
        byte[] stored;
        if ((m.Flags & FlagExternal) != 0)
        {
            string file = CacheName == null ? null : tfcPath(CacheName);
            if (file == null) throw new FileNotFoundException($"texture cache {CacheName}.tfc not found");
            stored = new byte[m.SizeOnDisk];
            using var fs = new FileStream(file, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            fs.Position = (uint)m.OffsetInFile;
            fs.ReadExactly(stored);
        }
        else stored = Data.AsSpan(m.DataPos, m.SizeOnDisk).ToArray();
        if ((m.Flags & FlagOodle) != 0) return Package.DecompressChunk(stored, m.ElementCount, oodle: true);
        if ((m.Flags & FlagZlib) != 0) return Package.DecompressChunk(stored, m.ElementCount, oodle: false);
        return stored;
    }

    // decodes a mip to RGBA
    public static Rgba Decode(byte[] raw, int w, int h, string format)
    {
        int own = format switch { "PF_DXT1" => 1, "PF_DXT3" => 2, "PF_DXT5" => 3, "PF_BC4" => 4, "PF_BC5" or "PF_ATI2" => 5, _ => 0 };
        if (own != 0) return DecodeBc(raw, w, h, own);
        CompressionFormat? bc = format switch { "PF_BC7" => CompressionFormat.Bc7, _ => null };
        if (bc != null)
        {
            // BC data covers whole 4x4 blocks: decode the padded size, then crop
            int bw = Math.Max(4, (w + 3) & ~3), bh = Math.Max(4, (h + 3) & ~3);
            ColorRgba32[] px = new BcDecoder().DecodeRaw(raw, bw, bh, bc.Value);
            var img = new Rgba(w, h);
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++)
                {
                    ColorRgba32 c = px[y * bw + x];
                    img.Set(x, y, c.r, c.g, c.b, c.a);
                }
            return img;
        }
        int bytes = format switch { "PF_A8R8G8B8" => 4, "PF_G8" => 1, "PF_V8U8" => 2, _ => throw new NotSupportedException($"pixel format {format}") };
        if (raw.Length < w * h * bytes) throw new InvalidDataException($"mip data too short ({raw.Length} bytes for {w}x{h})");
        var o = new Rgba(w, h);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
                int i = y * w + x;
                if (bytes == 4) o.Set(x, y, raw[i * 4 + 2], raw[i * 4 + 1], raw[i * 4], raw[i * 4 + 3]);   // B, G, R, A in memory
                else if (bytes == 1) o.Set(x, y, raw[i], raw[i], raw[i], 255);
                else o.Set(x, y, (byte)(raw[i * 2] ^ 0x80), (byte)(raw[i * 2 + 1] ^ 0x80), 255, 255);       // signed -> 0..255
            }
        return o;
    }

    // kind 1 DXT1 (8-byte blocks, punch-through alpha when colour0 <= colour1), 2 DXT3 (explicit 4-bit alpha + colour),
    // 3 DXT5 (interpolated alpha + colour), 4 BC4 (one interpolated channel, shown grey), 5 BC5 (two: red, green)
    private static Rgba DecodeBc(byte[] raw, int w, int h, int kind)
    {
        int blockBytes = kind == 1 || kind == 4 ? 8 : 16;
        int bw = Math.Max(1, (w + 3) / 4), bh = Math.Max(1, (h + 3) / 4);
        if (raw.Length < bw * bh * blockBytes) throw new InvalidDataException($"mip data too short ({raw.Length} bytes for {w}x{h})");
        var img = new Rgba(w, h);
        var px = new Px4[16];
        byte[] a = new byte[16], g = new byte[16];
        {
            for (int by = 0; by < bh; by++)
                for (int bx = 0; bx < bw; bx++)
                {
                    ReadOnlySpan<byte> b = raw.AsSpan((by * bw + bx) * blockBytes, blockBytes);
                    switch (kind)
                    {
                        case 1: Colour(b, px, true); break;
                        case 2:
                            Colour(b[8..], px, false);
                            for (int i = 0; i < 16; i++) { int v = (b[i / 2] >> (4 * (i & 1))) & 15; px[i].A = (byte)(v << 4 | v); }
                            break;
                        case 3:
                            Colour(b[8..], px, false);
                            Channel(b, a);
                            for (int i = 0; i < 16; i++) px[i].A = a[i];
                            break;
                        case 4:
                            Channel(b, a);
                            for (int i = 0; i < 16; i++) px[i] = new Px4(a[i], a[i], a[i], 255);
                            break;
                        default:
                            Channel(b, a);
                            Channel(b[8..], g);
                            for (int i = 0; i < 16; i++) px[i] = new Px4(a[i], g[i], 0, 255);
                            break;
                    }
                    for (int y = 0; y < 4 && by * 4 + y < h; y++)
                        for (int x = 0; x < 4 && bx * 4 + x < w; x++)
                        {
                            Px4 p = px[y * 4 + x];
                            img.Set(bx * 4 + x, by * 4 + y, p.R, p.G, p.B, p.A);
                        }
                }
        }
        return img;
    }

    private struct Px4
    {
        public byte R, G, B, A;
        public Px4(byte r, byte g, byte b, byte a) { R = r; G = g; B = b; A = a; }
    }

    // a BC1-style colour block (8 bytes): two RGB565 endpoints, 2-bit indices
    private static void Colour(ReadOnlySpan<byte> b, Px4[] px, bool dxt1)
    {
        int c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
        Span<int> r = stackalloc int[4], g = stackalloc int[4], bl = stackalloc int[4], al = stackalloc int[4];
        Rgb565(c0, out r[0], out g[0], out bl[0]);
        Rgb565(c1, out r[1], out g[1], out bl[1]);
        al[0] = al[1] = al[2] = al[3] = 255;
        if (c0 > c1 || !dxt1)
        {
            r[2] = (2 * r[0] + r[1] + 1) / 3; g[2] = (2 * g[0] + g[1] + 1) / 3; bl[2] = (2 * bl[0] + bl[1] + 1) / 3;
            r[3] = (r[0] + 2 * r[1] + 1) / 3; g[3] = (g[0] + 2 * g[1] + 1) / 3; bl[3] = (bl[0] + 2 * bl[1] + 1) / 3;
        }
        else
        {
            r[2] = (r[0] + r[1] + 1) / 2; g[2] = (g[0] + g[1] + 1) / 2; bl[2] = (bl[0] + bl[1] + 1) / 2;
            r[3] = g[3] = bl[3] = al[3] = 0;
        }
        uint idx = (uint)(b[4] | b[5] << 8 | b[6] << 16 | b[7] << 24);
        for (int i = 0; i < 16; i++)
        {
            int k = (int)(idx >> (2 * i)) & 3;
            px[i] = new Px4((byte)r[k], (byte)g[k], (byte)bl[k], (byte)al[k]);
        }
    }

    private static void Rgb565(int c, out int r, out int g, out int b)
    {
        r = c >> 11; g = (c >> 5) & 63; b = c & 31;
        r = r << 3 | r >> 2; g = g << 2 | g >> 4; b = b << 3 | b >> 2;
    }

    // a BC3/BC4-style channel block (8 bytes): two 8-bit endpoints, 3-bit indices
    private static void Channel(ReadOnlySpan<byte> b, Span<byte> outv)
    {
        int a0 = b[0], a1 = b[1];
        Span<int> p = stackalloc int[8];
        p[0] = a0; p[1] = a1;
        if (a0 > a1)
            for (int i = 1; i < 7; i++) p[i + 1] = ((7 - i) * a0 + i * a1 + 3) / 7;
        else
        {
            for (int i = 1; i < 5; i++) p[i + 1] = ((5 - i) * a0 + i * a1 + 2) / 5;
            p[6] = 0; p[7] = 255;
        }
        ulong bits = 0;
        for (int i = 0; i < 6; i++) bits |= (ulong)b[2 + i] << (8 * i);
        for (int i = 0; i < 16; i++) outv[i] = (byte)p[(int)(bits >> (3 * i)) & 7];
    }
}
