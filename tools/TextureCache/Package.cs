// ME3LECoop picture cache 2.0.0: a reader for Mass Effect 2 and 3 Legendary Edition packages (.pcc), written from the file format
// as measured in the games' own files (clean room: docs/CLEANROOM_texturecache.md; no Legendary Explorer code was read or copied).
//
// What it reads, all little-endian:
//   summary   tag 0x9E2A83C1, version (u16 file version 684 ME2 / 685 ME3, u16 licensee 168 / 205), total header size, folder name
//             (FString), package flags, [ME3 only, with package flag 0x8: one more u32], name count/offset, export count/offset, import count/offset,
//             depends offset, 4 u32, a 16-byte GUID, generations (count, then export/name/net-object counts), engine version,
//             cooker version, 8 more bytes, compression flags (0x400 = Oodle), then the chunk list.
//   chunks    (uncompressed offset, uncompressed size, compressed offset, compressed size) of the stream after the summary; each
//             chunk starts with tag, block size, compressed total, uncompressed total, then (compressed, uncompressed) per block,
//             then the blocks. Offsets everywhere else in the package are offsets in the uncompressed stream.
//   names     FString each (length > 0: Latin-1 with a terminator; < 0: UTF-16 of -length chars).
//   imports   class package, class name (FNames: index + number), outer index, object name: 28 bytes.
//   exports   class, super, outer, object name (FName), archetype, object flags (u64), serial size, serial offset, export flags,
//             a counted list of u32, a 16-byte GUID, package flags.
// Reads are lazy: only the chunks that hold the requested bytes are decompressed (the "partial load").
using System.IO.Compression;
using System.Text;

namespace ME3Coop.TextureCache;

internal sealed class Package : IDisposable
{
    public const uint Tag = 0x9E2A83C1;
    public const uint CompressOodle = 0x400, CompressZlib = 0x1;

    public sealed class ImportEntry { public int ClassName, Outer, Name, Number; }
    public sealed class ExportEntry { public int Index, Class, Super, Outer, Name, Number, Archetype, SerialSize, SerialOffset; public ulong ObjectFlags; }
    private readonly record struct Chunk(long UOffset, int USize, long COffset, int CSize);

    public string FilePath { get; }
    public int FileVersion { get; private set; }
    public int Licensee { get; private set; }
    public uint CompressionFlags { get; private set; }
    public string[] Names { get; private set; }
    public ImportEntry[] Imports { get; private set; }
    public ExportEntry[] Exports { get; private set; }

    private readonly FileStream _fs;
    private Chunk[] _chunks = Array.Empty<Chunk>();
    private readonly Dictionary<int, byte[]> _cache = new();
    private byte[] _head;
    private int _nameCount, _nameOffset, _exportCount, _exportOffset, _importCount, _importOffset, _dependsOffset;

    private Package(string path)
    {
        FilePath = path;
        _fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete, 1 << 16, FileOptions.RandomAccess);
    }

    public static Package Open(string path)
    {
        var p = new Package(path);
        try { p.ReadSummary(); p.ReadTables(); return p; }
        catch { p.Dispose(); throw; }
    }

    public void Dispose() => _fs.Dispose();

    private void ReadSummary()
    {
        int headLen = (int)Math.Min(_fs.Length, 1 << 16);
        _head = new byte[headLen];
        _fs.Position = 0;
        _fs.ReadExactly(_head);
        var r = new SpanReader(_head);
        if (r.U32() != Tag) throw new InvalidDataException("not an Unreal package");
        uint ver = r.U32();
        FileVersion = (int)(ver & 0xFFFF);
        Licensee = (int)(ver >> 16);
        // 2.2.0 (ME1 Code, J5): ME1 LE (684/171) has ME2 LE's summary layout (measured on GUI_SF_Inventory.pcc: same fields, Oodle chunks)
        bool me3 = FileVersion == 685 && Licensee == 205, me2 = FileVersion == 684 && (Licensee == 168 || Licensee == 171);
        if (!me3 && !me2) throw new InvalidDataException($"package version {FileVersion}/{Licensee} is not Mass Effect 1, 2 or 3 Legendary Edition");
        r.U32();                 // total header size
        r.FString();             // folder name
        uint flags = r.U32();    // package flags
        // ME3 LE: one more u32 (0 where seen) when package flag 0x8 is set: 4,440 of 4,454 ME3 packages (the compressed ones);
        // the 14 without the flag (uncompressed, e.g. GuidCache_DLC_UPD_Patch02.pcc) don't have it. ME2 LE never has it.
        if (me3 && (flags & 0x8) != 0) r.U32();
        _nameCount = r.I32(); _nameOffset = r.I32();
        _exportCount = r.I32(); _exportOffset = r.I32();
        _importCount = r.I32(); _importOffset = r.I32();
        _dependsOffset = r.I32();
        r.Skip(16);              // four u32 (the first repeats the header size)
        r.Skip(16);              // package GUID
        int gens = r.I32();
        if (gens < 0 || gens > 4096) throw new InvalidDataException("bad generation count");
        r.Skip(gens * 12);
        r.U32(); r.U32();        // engine version, cooker version
        r.Skip(8);               // two more u32 in both games (constant per game)
        CompressionFlags = r.U32();
        int n = r.I32();
        if (n < 0 || n > 100000) throw new InvalidDataException("bad chunk count");
        var chunks = new Chunk[n];
        for (int i = 0; i < n; i++) chunks[i] = new Chunk(r.U32(), r.I32(), r.U32(), r.I32());
        _chunks = chunks;
        if (n > 0 && CompressionFlags != CompressOodle && CompressionFlags != CompressZlib)
            throw new InvalidDataException($"package compression 0x{CompressionFlags:X} is not handled");
    }

    private void ReadTables()
    {
        int start = Math.Min(_nameOffset, Math.Min(_importOffset, _exportOffset));
        int end = Math.Max(_dependsOffset, Math.Max(_importOffset, _exportOffset));
        if (start < 0 || end < start) throw new InvalidDataException("bad table offsets");
        byte[] t = Read(start, end - start);
        var r = new SpanReader(t) { Pos = _nameOffset - start };
        Names = new string[_nameCount];
        for (int i = 0; i < _nameCount; i++) Names[i] = r.FString();
        r.Pos = _importOffset - start;
        Imports = new ImportEntry[_importCount];
        for (int i = 0; i < _importCount; i++)
        {
            r.Skip(8);   // class package
            var e = new ImportEntry { ClassName = r.I32() };
            r.I32();
            e.Outer = r.I32(); e.Name = r.I32(); e.Number = r.I32();
            Imports[i] = e;
        }
        r.Pos = _exportOffset - start;
        Exports = new ExportEntry[_exportCount];
        for (int i = 0; i < _exportCount; i++)
        {
            var e = new ExportEntry
            {
                Index = i + 1, Class = r.I32(), Super = r.I32(), Outer = r.I32(), Name = r.I32(), Number = r.I32(), Archetype = r.I32(),
                ObjectFlags = r.U64(), SerialSize = r.I32(), SerialOffset = r.I32(),
            };
            r.U32();                   // export flags
            int k = r.I32();
            if (k < 0 || k > 1 << 20) throw new InvalidDataException("bad export entry");
            r.Skip(4 * k + 16 + 4);    // net object counts, package GUID, package flags
            Exports[i] = e;
        }
    }

    // ---- names and paths ---------------------------------------------------------------------------------------------
    public string Name(int index, int number) => (uint)index < (uint)Names.Length ? (number > 0 ? Names[index] + "_" + (number - 1) : Names[index]) : "?";

    public string ObjectName(int idx) => idx > 0 ? Name(Exports[idx - 1].Name, Exports[idx - 1].Number)
                                       : idx < 0 ? Name(Imports[-idx - 1].Name, Imports[-idx - 1].Number) : "";

    // the class of an export: an import's or export's object name, "Class" for 0
    public string ClassName(ExportEntry e) => e.Class == 0 ? "Class" : ObjectName(e.Class);

    // outer-to-inner object names joined by dots, with "_<n-1>" after a name whose number is n > 0
    public string FullPath(int idx)
    {
        var parts = new List<string>();
        for (int guard = 0; idx != 0 && guard < 256; guard++)
        {
            if (idx > 0 && idx > Exports.Length || idx < 0 && -idx > Imports.Length) break;
            parts.Add(ObjectName(idx));
            idx = idx > 0 ? Exports[idx - 1].Outer : Imports[-idx - 1].Outer;
        }
        parts.Reverse();
        return string.Join('.', parts);
    }

    public ExportEntry FindExport(string fullPath) =>
        Exports.FirstOrDefault(e => string.Equals(FullPath(e.Index), fullPath, StringComparison.OrdinalIgnoreCase));

    public byte[] ExportData(ExportEntry e) => e.SerialSize <= 0 ? Array.Empty<byte>() : Read(e.SerialOffset, e.SerialSize);

    // ---- the uncompressed stream ---------------------------------------------------------------------------------------
    public byte[] Read(long offset, int length)
    {
        var buf = new byte[length];
        if (_chunks.Length == 0)
        {
            _fs.Position = offset;
            _fs.ReadExactly(buf);
            return buf;
        }
        long end = offset + length;
        long first = _chunks[0].UOffset;
        if (offset < first)   // before the first chunk: the summary, stored as is
        {
            int n = (int)Math.Min(end, first) - (int)offset;
            if (offset + n > _head.Length) throw new InvalidDataException("read before the first chunk past the header");
            Array.Copy(_head, offset, buf, 0, n);
        }
        int covered = 0;
        for (int i = 0; i < _chunks.Length; i++)
        {
            Chunk c = _chunks[i];
            if (c.UOffset + c.USize <= offset || c.UOffset >= end) continue;
            byte[] data = ChunkData(i);
            long a = Math.Max(offset, c.UOffset), b = Math.Min(end, c.UOffset + c.USize);
            Array.Copy(data, a - c.UOffset, buf, a - offset, b - a);
            covered += (int)(b - a);
        }
        if (covered + Math.Max(0, (int)(Math.Min(end, first) - offset)) < length) throw new InvalidDataException("read past the package's data");
        return buf;
    }

    private byte[] ChunkData(int i)
    {
        lock (_cache)
        {
            if (_cache.TryGetValue(i, out byte[] have)) return have;
            Chunk c = _chunks[i];
            var comp = new byte[c.CSize];
            _fs.Position = c.COffset;
            _fs.ReadExactly(comp);
            byte[] data = DecompressChunk(comp, c.USize, CompressionFlags == CompressOodle);
            _cache[i] = data;
            return data;
        }
    }

    public void DropCache() { lock (_cache) _cache.Clear(); }

    // a compressed chunk (packages and .tfc files): header, block table, blocks; oodle = Oodle blocks, else zlib blocks
    public static byte[] DecompressChunk(ReadOnlySpan<byte> comp, int expected, bool oodle)
    {
        var r = new SpanReader(comp);
        if (r.U32() != Tag) throw new InvalidDataException("compressed chunk without its tag");
        int blockSize = r.I32();
        r.I32();                    // compressed total
        int total = r.I32();
        if (total < 0 || expected >= 0 && total != expected) throw new InvalidDataException($"chunk holds {total} bytes, expected {expected}");
        if (blockSize <= 0) throw new InvalidDataException("bad block size");
        int blocks = (int)((total + (long)blockSize - 1) / blockSize);
        var sizes = new (int c, int u)[blocks];
        for (int b = 0; b < blocks; b++) sizes[b] = (r.I32(), r.I32());
        var output = new byte[total];
        int src = r.Pos, dst = 0;
        foreach (var (cs, us) in sizes)
        {
            if (cs < 0 || us < 0 || src + cs > comp.Length || dst + us > total) throw new InvalidDataException("bad block table");
            ReadOnlySpan<byte> block = comp.Slice(src, cs);
            if (cs == us && !oodle) block.CopyTo(output.AsSpan(dst, us));
            else if (oodle) Oodle.Decompress(block, output.AsSpan(dst, us));
            else
            {
                using var z = new ZLibStream(new MemoryStream(block.ToArray()), CompressionMode.Decompress);
                z.ReadExactly(output, dst, us);
            }
            src += cs; dst += us;
        }
        return output;
    }

    // ---- tagged properties ---------------------------------------------------------------------------------------------
    // An export's data starts with 4 bytes (a net index), then property tags until the name "None": name (FName), type (FName),
    // size, array index, then for StructProperty the struct name and for ByteProperty the enum name (FNames), for BoolProperty
    // one value byte (size 0), then <size> value bytes.
    public sealed class Property
    {
        public string Name, Type, Extra;
        public int ValueOffset, Size;
        public byte BoolValue;
    }

    public List<Property> ReadProperties(byte[] data, out int end)
    {
        var list = new List<Property>();
        var r = new SpanReader(data) { Pos = 4 };
        while (true)
        {
            string name = Name(r.I32(), r.I32());
            if (name == "None") break;
            var p = new Property { Name = name, Type = Name(r.I32(), r.I32()), Size = r.I32() };
            r.I32();   // array index
            if (p.Size < 0 || p.Size > data.Length) throw new InvalidDataException($"bad property {name}");
            if (p.Type == "StructProperty" || p.Type == "ByteProperty") p.Extra = Name(r.I32(), r.I32());
            if (p.Type == "BoolProperty") p.BoolValue = data[r.Pos++];
            p.ValueOffset = r.Pos;
            r.Skip(p.Size);
            list.Add(p);
        }
        end = r.Pos;
        return list;
    }

    public static Property Get(List<Property> props, string name) => props.FirstOrDefault(p => p.Name == name);

    public static int IntValue(byte[] data, Property p) => p == null || p.Size < 4 ? 0 : BitConverter.ToInt32(data, p.ValueOffset);

    public string NameValue(byte[] data, Property p) => p == null || p.Size < 8 ? null : Name(BitConverter.ToInt32(data, p.ValueOffset), BitConverter.ToInt32(data, p.ValueOffset + 4));

    // an ArrayProperty of bytes (a GFx movie's RawData): count, then the bytes
    public static byte[] ByteArrayValue(byte[] data, Property p)
    {
        if (p == null || p.Size < 4) return null;
        int n = BitConverter.ToInt32(data, p.ValueOffset);
        if (n < 0 || n > p.Size - 4) throw new InvalidDataException($"bad byte array {p.Name}");
        return data.AsSpan(p.ValueOffset + 4, n).ToArray();
    }
}

internal ref struct SpanReader
{
    private readonly ReadOnlySpan<byte> _b;
    public int Pos;
    public SpanReader(ReadOnlySpan<byte> b) { _b = b; Pos = 0; }
    public uint U32() { uint v = BitConverter.ToUInt32(_b.Slice(Pos, 4)); Pos += 4; return v; }
    public int I32() { int v = BitConverter.ToInt32(_b.Slice(Pos, 4)); Pos += 4; return v; }
    public ulong U64() { ulong v = BitConverter.ToUInt64(_b.Slice(Pos, 8)); Pos += 8; return v; }
    public void Skip(int n) { if (n < 0 || Pos + n > _b.Length) throw new InvalidDataException("read past the end"); Pos += n; }
    public string FString()
    {
        int n = I32();
        if (n == 0) return "";
        if (n < 0)
        {
            int bytes = checked(-n * 2);
            string s = Encoding.Unicode.GetString(_b.Slice(Pos, bytes));
            Pos += bytes;
            return s.TrimEnd('\0');
        }
        string a = Encoding.Latin1.GetString(_b.Slice(Pos, n));
        Pos += n;
        return a.TrimEnd('\0');
    }
}
