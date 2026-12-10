// ME3LECoop picture cache 2.0.1: the tool's own images (no ImageSharp any more; the user's decision 12 Nov ~20:35).
//
// Rgba: 8-bit RGBA pixels, row by row. Png: writes RGBA PNG files (zlib through .NET's System.IO.Compression, our CRC-32) and
// reads back the tool's own PNGs (8-bit RGBA or RGB, any row filter, not interlaced; for the developer contact sheet).
// Resize: Lanczos3 (a = 3), separable (horizontal, then vertical), on premultiplied alpha. Written from the textbook definition
// (Lanczos kernel sinc(x) sinc(x/3), window scaled by the downscale ratio, weights normalised to 1), then tuned by measurement
// against 1.2.0's pictures (ImageSharp's Lanczos3): weights computed in double and kept as float, sums in double, a float buffer between the two passes,
// colour un-premultiplied whenever alpha isn't 0, rounded to nearest (ties to even). Over all 147 resized weapon and outfit
// pictures it differs from 1.2.0 by at most 1 per channel, on rounding ties only (docs/RESULTS_texturecache_2.0.0.md).
using System.Buffers.Binary;
using System.IO.Compression;

namespace ME3Coop.TextureCache;

internal sealed class Rgba
{
    public readonly int Width, Height;
    public readonly byte[] Px;   // R, G, B, A per pixel

    public Rgba(int w, int h, byte r = 0, byte g = 0, byte b = 0, byte a = 0)
    {
        if (w <= 0 || h <= 0) throw new ArgumentException($"bad image size {w}x{h}");
        Width = w; Height = h;
        Px = new byte[checked(w * h * 4)];
        if (r != 0 || g != 0 || b != 0 || a != 0)
            for (int i = 0; i < Px.Length; i += 4) { Px[i] = r; Px[i + 1] = g; Px[i + 2] = b; Px[i + 3] = a; }
    }

    public void Set(int x, int y, byte r, byte g, byte b, byte a)
    {
        int i = (y * Width + x) * 4;
        Px[i] = r; Px[i + 1] = g; Px[i + 2] = b; Px[i + 3] = a;
    }

    // ---- Lanczos3 ------------------------------------------------------------------------------------------------------
    private static double Sinc(double x)
    {
        if (Math.Abs(x) < 1e-12) return 1;
        x *= Math.PI;
        return Math.Sin(x) / x;
    }

    private static double Lanczos3(double x) => Math.Abs(x) < 3 ? Sinc(x) * Sinc(x / 3) : 0;

    // per destination index: the first source index and the normalised weights (computed in double, kept as float: measured)
    private static (int start, float[] w)[] Weights(int srcLen, int dstLen)
    {
        double ratio = (double)srcLen / dstLen, scale = Math.Max(ratio, 1), radius = 3 * scale;
        var res = new (int, float[])[dstLen];
        for (int i = 0; i < dstLen; i++)
        {
            double center = (i + 0.5) * ratio - 0.5;
            int left = Math.Max(0, (int)Math.Ceiling(center - radius)), right = Math.Min(srcLen - 1, (int)Math.Floor(center + radius));
            var w = new double[right - left + 1];
            double sum = 0;
            for (int j = left; j <= right; j++) sum += w[j - left] = Lanczos3((j - center) / scale);
            res[i] = (left, w.Select(x => (float)(x / sum)).ToArray());
        }
        return res;
    }

    public Rgba Resize(int dw, int dh)
    {
        int sw = Width, sh = Height;
        var src = new float[sw * sh * 4];
        for (int i = 0; i < sw * sh; i++)
        {
            float a = Px[i * 4 + 3] / 255f;
            src[i * 4] = Px[i * 4] / 255f * a;
            src[i * 4 + 1] = Px[i * 4 + 1] / 255f * a;
            src[i * 4 + 2] = Px[i * 4 + 2] / 255f * a;
            src[i * 4 + 3] = a;
        }
        var wx = Weights(sw, dw);
        var wy = Weights(sh, dh);
        var mid = new float[sh * dw * 4];
        Parallel.For(0, sh, y =>
        {
            for (int x = 0; x < dw; x++) Sum(src, (y * sw + wx[x].start) * 4, 4, wx[x].w, mid, (y * dw + x) * 4);
        });
        var fin = new float[dw * dh * 4];
        Parallel.For(0, dh, y =>
        {
            for (int x = 0; x < dw; x++) Sum(mid, (wy[y].start * dw + x) * 4, dw * 4, wy[y].w, fin, (y * dw + x) * 4);
        });
        var o = new Rgba(dw, dh);
        for (int q = 0; q < fin.Length; q += 4)
        {
            float r = fin[q], g = fin[q + 1], b = fin[q + 2], a = fin[q + 3];
            if (a != 0) { r /= a; g /= a; b /= a; }
            o.Px[q] = ToByte(r); o.Px[q + 1] = ToByte(g); o.Px[q + 2] = ToByte(b); o.Px[q + 3] = ToByte(a);
        }
        return o;
    }

    private static void Sum(float[] src, int off, int step, float[] w, float[] dst, int d)
    {
        double r = 0, g = 0, b = 0, a = 0;
        for (int k = 0; k < w.Length; k++)
        {
            int o = off + k * step;
            r += (double)src[o] * w[k]; g += (double)src[o + 1] * w[k]; b += (double)src[o + 2] * w[k]; a += (double)src[o + 3] * w[k];
        }
        dst[d] = (float)r; dst[d + 1] = (float)g; dst[d + 2] = (float)b; dst[d + 3] = (float)a;
    }

    private static byte ToByte(float x) => (byte)MathF.Round(Math.Clamp(x, 0f, 1f) * 255f);

    // `top` drawn over this image at (x, y) ("source over", straight alpha)
    public void DrawOver(Rgba top, int x0, int y0)
    {
        for (int y = 0; y < top.Height; y++)
            for (int x = 0; x < top.Width; x++)
            {
                int tx = x0 + x, ty = y0 + y;
                if (tx < 0 || ty < 0 || tx >= Width || ty >= Height) continue;
                int s = (y * top.Width + x) * 4, d = (ty * Width + tx) * 4;
                double sa = top.Px[s + 3] / 255.0, da = Px[d + 3] / 255.0, oa = sa + da * (1 - sa);
                for (int c = 0; c < 3; c++)
                    Px[d + c] = oa <= 0 ? (byte)0 : (byte)Math.Round((top.Px[s + c] * sa + Px[d + c] * da * (1 - sa)) / oa);
                Px[d + 3] = (byte)Math.Round(oa * 255);
            }
    }

    // ---- PNG -----------------------------------------------------------------------------------------------------------
    private static readonly byte[] Signature = { 137, 80, 78, 71, 13, 10, 26, 10 };
    private static readonly uint[] CrcTable = MakeCrcTable();

    private static uint[] MakeCrcTable()
    {
        var t = new uint[256];
        for (uint n = 0; n < 256; n++)
        {
            uint c = n;
            for (int k = 0; k < 8; k++) c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[n] = c;
        }
        return t;
    }

    private static uint Crc(ReadOnlySpan<byte> a, ReadOnlySpan<byte> b)
    {
        uint c = 0xFFFFFFFFu;
        foreach (byte x in a) c = CrcTable[(c ^ x) & 0xFF] ^ (c >> 8);
        foreach (byte x in b) c = CrcTable[(c ^ x) & 0xFF] ^ (c >> 8);
        return c ^ 0xFFFFFFFFu;
    }

    private static void Chunk(Stream s, string type, ReadOnlySpan<byte> data)
    {
        Span<byte> be = stackalloc byte[4];
        BinaryPrimitives.WriteInt32BigEndian(be, data.Length);
        s.Write(be);
        byte[] t = System.Text.Encoding.ASCII.GetBytes(type);
        s.Write(t);
        s.Write(data);
        BinaryPrimitives.WriteUInt32BigEndian(be, Crc(t, data));
        s.Write(be);
    }

    // RGBA, 8 bits per channel; each row takes the filter (None, Sub, Up, Average, Paeth) with the smallest sum of
    // absolute values, the usual heuristic from the PNG specification
    public void SavePng(string path)
    {
        int stride = Width * 4;
        var raw = new byte[(stride + 1) * Height];
        var cand = new byte[5][];
        for (int f = 0; f < 5; f++) cand[f] = new byte[stride];
        for (int y = 0; y < Height; y++)
        {
            int row = y * stride, prev = row - stride;
            long best = long.MaxValue; int bestF = 0;
            for (int f = 0; f < 5; f++)
            {
                long cost = 0;
                for (int i = 0; i < stride; i++)
                {
                    int a = i >= 4 ? Px[row + i - 4] : 0, b = y > 0 ? Px[prev + i] : 0, c = i >= 4 && y > 0 ? Px[prev + i - 4] : 0;
                    int p = f switch { 0 => 0, 1 => a, 2 => b, 3 => (a + b) >> 1, _ => Paeth(a, b, c) };
                    byte v = (byte)(Px[row + i] - p);
                    cand[f][i] = v;
                    cost += v < 128 ? v : 256 - v;
                }
                if (cost < best) { best = cost; bestF = f; }
            }
            raw[y * (stride + 1)] = (byte)bestF;
            Buffer.BlockCopy(cand[bestF], 0, raw, y * (stride + 1) + 1, stride);
        }
        var z = new MemoryStream();
        using (var zs = new ZLibStream(z, CompressionLevel.Optimal, leaveOpen: true)) zs.Write(raw);
        var ihdr = new byte[13];
        BinaryPrimitives.WriteInt32BigEndian(ihdr, Width);
        BinaryPrimitives.WriteInt32BigEndian(ihdr.AsSpan(4), Height);
        ihdr[8] = 8; ihdr[9] = 6;   // 8 bits, RGBA; compression, filter and interlace methods 0
        using var fs = new FileStream(path, FileMode.Create, FileAccess.Write);
        fs.Write(Signature);
        Chunk(fs, "IHDR", ihdr);
        Chunk(fs, "IDAT", z.GetBuffer().AsSpan(0, (int)z.Length));
        Chunk(fs, "IEND", ReadOnlySpan<byte>.Empty);
    }

    private static int Paeth(int a, int b, int c)
    {
        int p = a + b - c, pa = Math.Abs(p - a), pb = Math.Abs(p - b), pc = Math.Abs(p - c);
        return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
    }

    public static Rgba LoadPng(string path)
    {
        byte[] f = File.ReadAllBytes(path);
        if (f.Length < 8 || !f.AsSpan(0, 8).SequenceEqual(Signature)) throw new InvalidDataException("not a PNG");
        int w = 0, h = 0, colour = 0, pos = 8;
        var idat = new MemoryStream();
        while (pos + 8 <= f.Length)
        {
            int len = BinaryPrimitives.ReadInt32BigEndian(f.AsSpan(pos));
            string type = System.Text.Encoding.ASCII.GetString(f, pos + 4, 4);
            if (len < 0 || pos + 12 + len > f.Length) throw new InvalidDataException("bad PNG chunk");
            ReadOnlySpan<byte> data = f.AsSpan(pos + 8, len);
            if (type == "IHDR")
            {
                w = BinaryPrimitives.ReadInt32BigEndian(data); h = BinaryPrimitives.ReadInt32BigEndian(data[4..]);
                colour = data[9];
                if (data[8] != 8 || (colour != 6 && colour != 2) || data[12] != 0) throw new NotSupportedException("only 8-bit RGB(A), not interlaced");
            }
            else if (type == "IDAT") idat.Write(data);
            else if (type == "IEND") break;
            pos += 12 + len;
        }
        int bpp = colour == 6 ? 4 : 3, stride = w * bpp;
        var raw = new byte[(stride + 1) * h];
        idat.Position = 0;
        using (var zs = new ZLibStream(idat, CompressionMode.Decompress)) zs.ReadExactly(raw);
        var cur = new byte[stride];
        var prev = new byte[stride];
        var img = new Rgba(w, h);
        for (int y = 0; y < h; y++)
        {
            int filter = raw[y * (stride + 1)];
            for (int i = 0; i < stride; i++)
            {
                int x = raw[y * (stride + 1) + 1 + i];
                int a = i >= bpp ? cur[i - bpp] : 0, b = prev[i], c = i >= bpp ? prev[i - bpp] : 0;
                int p = filter switch { 0 => 0, 1 => a, 2 => b, 3 => (a + b) >> 1, 4 => Paeth(a, b, c), _ => throw new InvalidDataException("bad PNG filter") };
                cur[i] = (byte)(x + p);
            }
            for (int xx = 0; xx < w; xx++)
                img.Set(xx, y, cur[xx * bpp], cur[xx * bpp + 1], cur[xx * bpp + 2], bpp == 4 ? cur[xx * bpp + 3] : (byte)255);
            (prev, cur) = (cur, prev);
        }
        return img;
    }
}
