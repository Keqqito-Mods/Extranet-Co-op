// ME3LECoop picture cache 1.1.0 (v0.18.16, WORKLIST_2026-10-25 "After the bug fixes" 2: power pictures in the squad menu).
//
// A power's picture is frame <Icon> of the Scaleform movie GUI_SF_PowerIcons.PowerIcons (SFXGame.pcc, a GFxMovieInfo):
// its root places sprite 636, whose 461 frames are labelled by power ("Warp" is frame 26, SFXPower_Warp's Icon 26). The
// icons are vector art: DefineShape 1-4 with solid and gradient fills (the 540 DefineExternalGradient tags only point the
// game's renderer at baked gradient textures, PowerIcons_G<id>). So this file reads the movie's tags, replays sprite 636's
// display list up to each labelled frame and rasterises the shapes itself: nonzero scanline fill with 4x4 supersampling,
// SWF linear/radial gradients through each fill's matrix, colour transforms, line styles as quads. No new package.
// The output keys are "GUI_SF_PowerIcons.PowerIcons#<frame>", the frame being the power's Icon (SFXPowerCustomActionBase.Icon).
using System.Text;

namespace ME3Coop.TextureCache;

internal static class PowerIcons
{
    public const string KeyPrefix = "GUI_SF_PowerIcons.PowerIcons#";

    private struct Mat
    {
        public double A, B, C, D, Tx, Ty;   // x' = A x + C y + Tx; y' = B x + D y + Ty (SWF: ScaleX, RotateSkew0, RotateSkew1, ScaleY)
        public static Mat Identity => new() { A = 1, D = 1 };
        public (double, double) Apply(double x, double y) => (A * x + C * y + Tx, B * x + D * y + Ty);
        public static Mat operator *(Mat p, Mat c) => new()   // p after c
        {
            A = p.A * c.A + p.C * c.B, B = p.B * c.A + p.D * c.B,
            C = p.A * c.C + p.C * c.D, D = p.B * c.C + p.D * c.D,
            Tx = p.A * c.Tx + p.C * c.Ty + p.Tx, Ty = p.B * c.Tx + p.D * c.Ty + p.Ty,
        };
        public Mat Inverse()
        {
            double det = A * D - B * C;
            if (Math.Abs(det) < 1e-12) det = 1e-12;
            var r = new Mat { A = D / det, B = -B / det, C = -C / det, D = A / det };
            r.Tx = -(r.A * Tx + r.C * Ty);
            r.Ty = -(r.B * Tx + r.D * Ty);
            return r;
        }
    }

    private struct CxForm
    {
        public double Mr, Mg, Mb, Ma, Ar, Ag, Ab, Aa;
        public static CxForm Identity => new() { Mr = 1, Mg = 1, Mb = 1, Ma = 1 };
        public static CxForm operator *(CxForm p, CxForm c) => new()
        {
            Mr = p.Mr * c.Mr, Mg = p.Mg * c.Mg, Mb = p.Mb * c.Mb, Ma = p.Ma * c.Ma,
            Ar = p.Mr * c.Ar + p.Ar, Ag = p.Mg * c.Ag + p.Ag, Ab = p.Mb * c.Ab + p.Ab, Aa = p.Ma * c.Aa + p.Aa,
        };
        public (double r, double g, double b, double a) Apply((double r, double g, double b, double a) c) =>
            (Math.Clamp(c.r * Mr + Ar, 0, 255), Math.Clamp(c.g * Mg + Ag, 0, 255), Math.Clamp(c.b * Mb + Ab, 0, 255), Math.Clamp(c.a * Ma + Aa, 0, 255));
    }

    private sealed class Fill
    {
        public int Type;                   // 0 solid, 0x10 linear, 0x12 radial, 0x13 focal radial, 0x40-0x43 bitmap (not drawn)
        public (double r, double g, double b, double a) Color;
        public Mat M = Mat.Identity;
        public List<(double ratio, (double r, double g, double b, double a) c)> Stops = new();
    }

    private sealed class Edge { public double X0, Y0, X1, Y1, Cx, Cy; public bool Curve; public int F0, F1, L; }

    private sealed class Shape
    {
        public List<Fill> Fills = new() { null };     // 1-based, across NewStyles
        public List<(double width, Fill fill)> Lines = new() { (0, null) };
        public List<Edge> Edges = new();
    }

    private sealed class Placement { public int Char, Depth, ClipDepth; public Mat M = Mat.Identity; public CxForm Cx = CxForm.Identity; }

    private sealed class Sprite { public int FrameCount; public List<List<(int code, int pos, int len)>> Frames = new(); public Dictionary<string, int> Labels = new(StringComparer.OrdinalIgnoreCase); }

    // ---- bit reader -------------------------------------------------------------------------------------------------
    private sealed class Bits
    {
        private readonly byte[] _b; private int _byte, _bit;
        public Bits(byte[] b, int pos) { _b = b; _byte = pos; }
        public int Pos { get { Align(); return _byte; } }
        public void Align() { if (_bit != 0) { _bit = 0; _byte++; } }
        public uint U(int n) { uint v = 0; for (int i = 0; i < n; i++) { v = (v << 1) | (uint)((_b[_byte] >> (7 - _bit)) & 1); if (++_bit == 8) { _bit = 0; _byte++; } } return v; }
        public int S(int n) { if (n == 0) return 0; uint v = U(n); if ((v & (1u << (n - 1))) != 0) v |= ~0u << n; return (int)v; }
        public byte U8() { Align(); return _b[_byte++]; }
        public ushort U16() { Align(); ushort v = (ushort)(_b[_byte] | _b[_byte + 1] << 8); _byte += 2; return v; }
        public short S16() => (short)U16();
    }

    private static Mat ReadMatrix(Bits r)
    {
        r.Align();
        var m = Mat.Identity;
        if (r.U(1) == 1) { int n = (int)r.U(5); m.A = r.S(n) / 65536.0; m.D = r.S(n) / 65536.0; }
        if (r.U(1) == 1) { int n = (int)r.U(5); m.B = r.S(n) / 65536.0; m.C = r.S(n) / 65536.0; }
        int t = (int)r.U(5); m.Tx = r.S(t); m.Ty = r.S(t);
        r.Align();
        return m;
    }

    private static CxForm ReadCxForm(Bits r, bool alpha)
    {
        r.Align();
        var c = CxForm.Identity;
        bool add = r.U(1) == 1, mul = r.U(1) == 1;
        int n = (int)r.U(4);
        if (mul) { c.Mr = r.S(n) / 256.0; c.Mg = r.S(n) / 256.0; c.Mb = r.S(n) / 256.0; if (alpha) c.Ma = r.S(n) / 256.0; }
        if (add) { c.Ar = r.S(n); c.Ag = r.S(n); c.Ab = r.S(n); if (alpha) c.Aa = r.S(n); }
        r.Align();
        return c;
    }

    private static (double, double, double, double) ReadColor(Bits r, bool alpha) =>
        (r.U8(), r.U8(), r.U8(), alpha ? r.U8() : 255);

    private static void SkipRect(Bits r) { r.Align(); int n = (int)r.U(5); r.U(n); r.U(n); r.U(n); r.U(n); r.Align(); }

    private static Fill ReadFill(Bits r, int shapeVer)
    {
        var f = new Fill { Type = r.U8() };
        bool alpha = shapeVer >= 3;
        if (f.Type == 0) f.Color = ReadColor(r, alpha);
        else if (f.Type == 0x10 || f.Type == 0x12 || f.Type == 0x13)
        {
            f.M = ReadMatrix(r);
            r.Align();
            r.U(2); r.U(2);
            int n = (int)r.U(4);
            for (int i = 0; i < n; i++) { double ratio = r.U8(); f.Stops.Add((ratio, ReadColor(r, alpha))); }
            if (f.Type == 0x13) r.S16();   // focal point (drawn as a plain radial)
        }
        else if (f.Type >= 0x40 && f.Type <= 0x43) { r.U16(); ReadMatrix(r); }
        return f;
    }

    private static void ReadStyles(Bits r, Shape s, int ver, out int fillBase, out int lineBase)
    {
        fillBase = s.Fills.Count - 1;
        lineBase = s.Lines.Count - 1;
        int nf = r.U8(); if (nf == 0xFF && ver >= 2) nf = r.U16();
        for (int i = 0; i < nf; i++) s.Fills.Add(ReadFill(r, ver));
        int nl = r.U8(); if (nl == 0xFF) nl = r.U16();
        for (int i = 0; i < nl; i++)
        {
            double w = r.U16();
            if (ver == 4)
            {
                r.Align();
                r.U(2); int join = (int)r.U(2); bool hasFill = r.U(1) == 1; r.U(1); r.U(1); r.U(1); r.U(5); r.U(1); r.U(2);
                if (join == 2) r.U16();
                Fill lf = hasFill ? ReadFill(r, ver) : new Fill { Type = 0, Color = ReadColor(r, true) };
                s.Lines.Add((w, lf));
            }
            else s.Lines.Add((w, new Fill { Type = 0, Color = ReadColor(r, ver >= 3) }));
        }
    }

    private static Shape ReadShape(byte[] b, int pos, int ver)
    {
        var r = new Bits(b, pos);
        r.U16();                       // id
        SkipRect(r);
        if (ver == 4) { SkipRect(r); r.U8(); }
        var s = new Shape();
        ReadStyles(r, s, ver, out int fb, out int lb);
        r.Align();
        int fillBits = (int)r.U(4), lineBits = (int)r.U(4);
        double x = 0, y = 0;
        int f0 = 0, f1 = 0, ln = 0;
        while (true)
        {
            if (r.U(1) == 0)
            {
                bool newStyles = r.U(1) == 1, lineS = r.U(1) == 1, fs1 = r.U(1) == 1, fs0 = r.U(1) == 1, move = r.U(1) == 1;
                if (!newStyles && !lineS && !fs1 && !fs0 && !move) break;
                if (move) { int n = (int)r.U(5); x = r.S(n); y = r.S(n); }
                if (fs0) { int v = (int)r.U(fillBits); f0 = v == 0 ? 0 : fb + v; }
                if (fs1) { int v = (int)r.U(fillBits); f1 = v == 0 ? 0 : fb + v; }
                if (lineS) { int v = (int)r.U(lineBits); ln = v == 0 ? 0 : lb + v; }
                if (newStyles)
                {
                    ReadStyles(r, s, ver, out fb, out lb);
                    r.Align();
                    fillBits = (int)r.U(4); lineBits = (int)r.U(4);
                }
            }
            else
            {
                bool straight = r.U(1) == 1;
                int n = (int)r.U(4) + 2;
                var e = new Edge { X0 = x, Y0 = y, F0 = f0, F1 = f1, L = ln };
                if (straight)
                {
                    if (r.U(1) == 1) { x += r.S(n); y += r.S(n); }
                    else if (r.U(1) == 1) y += r.S(n); else x += r.S(n);
                }
                else
                {
                    e.Curve = true;
                    e.Cx = x + r.S(n); e.Cy = y + r.S(n);
                    x = e.Cx + r.S(n); y = e.Cy + r.S(n);
                }
                e.X1 = x; e.Y1 = y;
                s.Edges.Add(e);
            }
        }
        return s;
    }

    // ---- the movie ---------------------------------------------------------------------------------------------------
    private sealed class Movie
    {
        public byte[] B;
        public Dictionary<int, Shape> Shapes = new();
        public Dictionary<int, Sprite> Sprites = new();
        public int RootChar = -1;
    }

    private static IEnumerable<(int code, int pos, int len)> Tags(byte[] b, int pos, int end)
    {
        while (pos + 2 <= end)
        {
            int cl = b[pos] | b[pos + 1] << 8; pos += 2;
            int code = cl >> 6, len = cl & 0x3f;
            if (len == 0x3f) { len = BitConverter.ToInt32(b, pos); pos += 4; }
            yield return (code, pos, len);
            pos += len;
            if (code == 0) yield break;
        }
    }

    private static Movie Parse(byte[] b)
    {
        if (b.Length < 16 || !(b[0] == 'G' && b[1] == 'F' && b[2] == 'X' || b[0] == 'F' && b[1] == 'W' && b[2] == 'S'))
            throw new InvalidDataException("not an uncompressed GFx/SWF movie");
        var m = new Movie { B = b };
        int rectBytes = (5 + 4 * (b[8] >> 3) + 7) / 8;
        int pos = 8 + rectBytes + 4;
        foreach (var t in Tags(b, pos, b.Length))
        {
            switch (t.code)
            {
                case 2: m.Shapes[b[t.pos] | b[t.pos + 1] << 8] = ReadShape(b, t.pos, 1); break;
                case 22: m.Shapes[b[t.pos] | b[t.pos + 1] << 8] = ReadShape(b, t.pos, 2); break;
                case 32: m.Shapes[b[t.pos] | b[t.pos + 1] << 8] = ReadShape(b, t.pos, 3); break;
                case 83: m.Shapes[b[t.pos] | b[t.pos + 1] << 8] = ReadShape(b, t.pos, 4); break;
                case 39:
                {
                    int id = b[t.pos] | b[t.pos + 1] << 8;
                    var sp = new Sprite { FrameCount = b[t.pos + 2] | b[t.pos + 3] << 8 };
                    var cur = new List<(int, int, int)>();
                    foreach (var it in Tags(b, t.pos + 4, t.pos + t.len))
                    {
                        if (it.code == 1) { sp.Frames.Add(cur); cur = new(); }
                        else if (it.code == 43)
                        {
                            int e = Array.IndexOf(b, (byte)0, it.pos, it.len);
                            string label = Encoding.UTF8.GetString(b, it.pos, (e < 0 ? it.pos + it.len : e) - it.pos);
                            sp.Labels.TryAdd(label, sp.Frames.Count + 1);
                        }
                        else if (it.code != 0) cur.Add(it);
                    }
                    m.Sprites[id] = sp;
                    break;
                }
                case 26: case 70:
                    if (m.RootChar < 0) { var p = ReadPlace(b, t.code, t.pos); if (p.Char > 0) m.RootChar = p.Char; }
                    break;
            }
        }
        return m;
    }

    // PlaceObject2/3: flags, depth, [class name (3)], [char], [matrix], [cxform], [ratio], [name], [clip depth]
    private static (int Char, int Depth, bool Move, bool HasMatrix, Mat M, bool HasCx, CxForm Cx, int ClipDepth) ReadPlace(byte[] b, int code, int pos)
    {
        var r = new Bits(b, pos);
        int flags = r.U8(), flags2 = code == 70 ? r.U8() : 0;
        int depth = r.U16();
        if (code == 70 && (flags2 & 0x08) != 0) { while (b[r.Pos] != 0) r.U8(); r.U8(); }
        int ch = (flags & 0x02) != 0 ? r.U16() : 0;
        Mat m = (flags & 0x04) != 0 ? ReadMatrix(r) : Mat.Identity;
        CxForm cx = (flags & 0x08) != 0 ? ReadCxForm(r, true) : CxForm.Identity;
        if ((flags & 0x10) != 0) r.U16();
        if ((flags & 0x20) != 0) { while (b[r.Pos] != 0) r.U8(); r.U8(); }
        int clip = (flags & 0x40) != 0 ? r.U16() : 0;
        return (ch, depth, (flags & 0x01) != 0, (flags & 0x04) != 0, m, (flags & 0x08) != 0, cx, clip);
    }

    // the display list of a sprite after `frame` (1-based) frames
    private static SortedDictionary<int, Placement> DisplayList(Movie mv, Sprite sp, int frame)
    {
        var list = new SortedDictionary<int, Placement>();
        for (int f = 0; f < Math.Min(frame, sp.Frames.Count); f++)
        {
            foreach (var t in sp.Frames[f])
            {
                if (t.code == 26 || t.code == 70)
                {
                    var p = ReadPlace(mv.B, t.code, t.pos);
                    if (p.Move && list.TryGetValue(p.Depth, out Placement have))
                    {
                        if (p.Char > 0) have.Char = p.Char;
                        if (p.HasMatrix) have.M = p.M;
                        if (p.HasCx) have.Cx = p.Cx;
                    }
                    else if (p.Char > 0)
                        list[p.Depth] = new Placement { Char = p.Char, Depth = p.Depth, M = p.M, Cx = p.Cx, ClipDepth = p.ClipDepth };
                }
                else if (t.code == 28) list.Remove(mv.B[t.pos] | mv.B[t.pos + 1] << 8);
                else if (t.code == 5) list.Remove(mv.B[t.pos + 2] | mv.B[t.pos + 3] << 8);
            }
        }
        return list;
    }

    // ---- rasterising ---------------------------------------------------------------------------------------------------
    private sealed record Item(Shape S, Mat M, CxForm Cx);

    private static void Collect(Movie mv, int ch, Mat m, CxForm cx, List<Item> items, int depth)
    {
        if (depth > 12) return;
        if (mv.Shapes.TryGetValue(ch, out Shape s)) { items.Add(new Item(s, m, cx)); return; }
        if (!mv.Sprites.TryGetValue(ch, out Sprite sp)) return;
        foreach (Placement p in DisplayList(mv, sp, 1).Values)
            if (p.ClipDepth == 0) Collect(mv, p.Char, m * p.M, cx * p.Cx, items, depth + 1);   // masks aren't drawn
    }

    private static List<(double x0, double y0, double x1, double y1)> Flatten(Edge e)
    {
        var o = new List<(double, double, double, double)>();
        if (!e.Curve) { o.Add((e.X0, e.Y0, e.X1, e.Y1)); return o; }
        const int n = 12;
        double px = e.X0, py = e.Y0;
        for (int i = 1; i <= n; i++)
        {
            double t = i / (double)n, u = 1 - t;
            double x = u * u * e.X0 + 2 * u * t * e.Cx + t * t * e.X1, y = u * u * e.Y0 + 2 * u * t * e.Cy + t * t * e.Y1;
            o.Add((px, py, x, y));
            px = x; py = y;
        }
        return o;
    }

    private static (double r, double g, double b, double a) Paint(Fill f, double sx, double sy)
    {
        if (f.Type == 0 || f.Stops.Count == 0) return f.Color;
        var (gx, gy) = f.M.Inverse().Apply(sx, sy);
        double t = f.Type == 0x10 ? (gx + 16384.0) / 32768.0 : Math.Sqrt(gx * gx + gy * gy) / 16384.0;
        t = Math.Clamp(t, 0, 1) * 255.0;
        var st = f.Stops;
        if (t <= st[0].ratio) return st[0].c;
        for (int i = 1; i < st.Count; i++)
        {
            if (t > st[i].ratio) continue;
            double k = (t - st[i - 1].ratio) / Math.Max(1e-6, st[i].ratio - st[i - 1].ratio);
            var a = st[i - 1].c; var c = st[i].c;
            return (a.r + (c.r - a.r) * k, a.g + (c.g - a.g) * k, a.b + (c.b - a.b) * k, a.a + (c.a - a.a) * k);
        }
        return st[^1].c;
    }

    // nonzero scanline fill of `segs` (already in buffer pixels), painted by `paint(bufferX, bufferY)`, "over" into acc (premultiplied)
    private static void FillPolys(double[] acc, int w, int h, List<(double x0, double y0, double x1, double y1)> segs,
                                  Func<double, double, (double r, double g, double b, double a)> paint)
    {
        if (segs.Count == 0) return;
        double minY = segs.Min(s => Math.Min(s.y0, s.y1)), maxY = segs.Max(s => Math.Max(s.y0, s.y1));
        int y0 = Math.Max(0, (int)Math.Floor(minY)), y1 = Math.Min(h - 1, (int)Math.Ceiling(maxY));
        var xs = new List<(double x, int dir)>();
        for (int y = y0; y <= y1; y++)
        {
            double cy = y + 0.5;
            xs.Clear();
            foreach (var s in segs)
            {
                if (s.y0 == s.y1) continue;
                bool down = s.y1 > s.y0;
                double ya = down ? s.y0 : s.y1, yb = down ? s.y1 : s.y0;
                if (cy < ya || cy >= yb) continue;
                double x = s.x0 + (cy - s.y0) * (s.x1 - s.x0) / (s.y1 - s.y0);
                xs.Add((x, down ? 1 : -1));
            }
            if (xs.Count < 2) continue;
            xs.Sort((a, b) => a.x.CompareTo(b.x));
            int wind = 0;
            for (int i = 0; i < xs.Count - 1; i++)
            {
                wind += xs[i].dir;
                if (wind == 0) continue;
                int xa = Math.Max(0, (int)Math.Ceiling(xs[i].x - 0.5)), xb = Math.Min(w - 1, (int)Math.Ceiling(xs[i + 1].x - 0.5) - 1);
                for (int x = xa; x <= xb; x++)
                {
                    var c = paint(x + 0.5, cy);
                    double a = c.a / 255.0;
                    if (a <= 0) continue;
                    int k = (y * w + x) * 4;
                    double keep = 1 - a;
                    acc[k] = c.r * a + acc[k] * keep;
                    acc[k + 1] = c.g * a + acc[k + 1] * keep;
                    acc[k + 2] = c.b * a + acc[k + 2] * keep;
                    acc[k + 3] = 255 * a + acc[k + 3] * keep;
                }
            }
        }
    }

    private static Rgba Render(Movie mv, Sprite icons, int frame, int px)
    {
        var items = new List<Item>();
        foreach (Placement p in DisplayList(mv, icons, frame).Values)
            if (p.ClipDepth == 0) Collect(mv, p.Char, p.M, p.Cx, items, 0);
        if (items.Count == 0) return null;
        // bounds of the frame's art in movie twips
        double minX = double.MaxValue, minY = double.MaxValue, maxX = double.MinValue, maxY = double.MinValue;
        foreach (Item it in items)
            foreach (Edge e in it.S.Edges)
                foreach (var (x, y) in new[] { (e.X0, e.Y0), (e.X1, e.Y1) })
                {
                    var (wx, wy) = it.M.Apply(x, y);
                    minX = Math.Min(minX, wx); maxX = Math.Max(maxX, wx); minY = Math.Min(minY, wy); maxY = Math.Max(maxY, wy);
                }
        if (maxX <= minX || maxY <= minY) return null;
        const int ss = 4;
        int size = px * ss;
        double span = Math.Max(maxX - minX, maxY - minY);
        double k = size * 0.94 / span;
        var view = new Mat { A = k, D = k, Tx = (size - (maxX - minX) * k) / 2 - minX * k, Ty = (size - (maxY - minY) * k) / 2 - minY * k };
        var acc = new double[size * size * 4];
        foreach (Item it in items)
        {
            Mat toBuf = view * it.M, toShape = toBuf.Inverse();
            for (int fi = 1; fi < it.S.Fills.Count; fi++)
            {
                Fill f = it.S.Fills[fi];
                if (f == null || f.Type >= 0x40) continue;
                var segs = new List<(double, double, double, double)>();
                foreach (Edge e in it.S.Edges)
                {
                    if (e.F1 != fi && e.F0 != fi) continue;
                    foreach (var (x0, y0, x1, y1) in Flatten(e))
                    {
                        var (a0, b0) = toBuf.Apply(x0, y0); var (a1, b1) = toBuf.Apply(x1, y1);
                        if (e.F1 == fi) segs.Add((a0, b0, a1, b1));
                        if (e.F0 == fi) segs.Add((a1, b1, a0, b0));
                    }
                }
                CxForm cx = it.Cx;
                FillPolys(acc, size, size, segs, (bx, by) => { var (sx, sy) = toShape.Apply(bx, by); return cx.Apply(Paint(f, sx, sy)); });
            }
            for (int li = 1; li < it.S.Lines.Count; li++)
            {
                var (width, lf) = it.S.Lines[li];
                if (lf == null) continue;
                double hw = Math.Max(width * Math.Sqrt(Math.Abs(toBuf.A * toBuf.D - toBuf.B * toBuf.C)), 1.0) / 2;
                var segs = new List<(double, double, double, double)>();
                foreach (Edge e in it.S.Edges)
                {
                    if (e.L != li) continue;
                    foreach (var (x0, y0, x1, y1) in Flatten(e))
                    {
                        var (a0, b0) = toBuf.Apply(x0, y0); var (a1, b1) = toBuf.Apply(x1, y1);
                        double dx = a1 - a0, dy = b1 - b0, len = Math.Sqrt(dx * dx + dy * dy);
                        if (len < 1e-6) continue;
                        double nx = -dy / len * hw, ny = dx / len * hw;
                        var q = new[] { (a0 + nx, b0 + ny), (a1 + nx, b1 + ny), (a1 - nx, b1 - ny), (a0 - nx, b0 - ny) };
                        for (int i = 0; i < 4; i++) segs.Add((q[i].Item1, q[i].Item2, q[(i + 1) % 4].Item1, q[(i + 1) % 4].Item2));
                    }
                }
                CxForm cx = it.Cx;
                FillPolys(acc, size, size, segs, (bx, by) => { var (sx, sy) = toShape.Apply(bx, by); return cx.Apply(Paint(lf, sx, sy)); });
            }
        }
        // 4x4 down to px, out of premultiplied
        var img = new Rgba(px, px);
        for (int y = 0; y < px; y++)
            for (int x = 0; x < px; x++)
            {
                double r = 0, g = 0, bl = 0, a = 0;
                for (int j = 0; j < ss; j++)
                    for (int i = 0; i < ss; i++)
                    {
                        int q = (((y * ss + j) * size) + x * ss + i) * 4;
                        r += acc[q]; g += acc[q + 1]; bl += acc[q + 2]; a += acc[q + 3];
                    }
                double n = ss * ss;
                a /= n;
                double un = a > 0 ? 255.0 / a : 0;
                img.Set(x, y, (byte)Math.Clamp(r / n * un, 0, 255), (byte)Math.Clamp(g / n * un, 0, 255), (byte)Math.Clamp(bl / n * un, 0, 255), (byte)Math.Clamp(a, 0, 255));
            }
        return img;
    }

    // Every labelled frame of the icon sprite as a px x px PNG in outDir; returns (key, file, label) per icon written.
    // 1.2.0 (ME2 Code, user decision 7 Nov: ME2's squad menu power pictures): developer view of a movie, to find which sprite
    // holds the icons (its frame count and labels), the root's char first
    public static void Describe(byte[] gfx, Action<string> say)
    {
        Movie mv = Parse(gfx);
        say($"  root char {mv.RootChar}; {mv.Sprites.Count} sprites, {mv.Shapes.Count} shapes");
        foreach (var kv in mv.Sprites.OrderByDescending(k => k.Value.Labels.Count).ThenByDescending(k => k.Value.FrameCount).Take(15))
            say($"  sprite {kv.Key}: {kv.Value.FrameCount} frames, {kv.Value.Labels.Count} labels" +
                (kv.Value.Labels.Count > 0 ? " [" + string.Join(", ", kv.Value.Labels.OrderBy(l => l.Value).Take(12).Select(l => $"{l.Value}:{l.Key}")) + "]" : ""));
        // 2.2.0 (ME1 Code, J5): icon sets without labels (frame = index) show up by frame count
        say("  by frame count: " + string.Join(", ", mv.Sprites.OrderByDescending(k => k.Value.FrameCount).Take(15).Select(k => $"{k.Key}:{k.Value.FrameCount}f/{k.Value.Labels.Count}l")));
    }

    // 1.2.0 (ME2 Code): ME3 (the defaults) renders the root sprite's labelled frames as "GUI_SF_PowerIcons.PowerIcons#<frame>";
    // ME2 (GUI_SF_RecordScreen.RecordScreen, the squad screen's movie) has no icon sprite on its root: its icons are the
    // sprite with the most labels (57: 74 frames, 36 labels, "Drone" = 42), and every frame is tried, labelled or not
    // (a power rank's Icon is a frame number; empty frames render nothing).
    public static List<(string key, string file, string label)> Export(byte[] gfx, string outDir, int px, Action<string> say,
                                                                     string keyPrefix = KeyPrefix, bool mostLabels = false, bool allFrames = false,
                                                                     int sprite = -1, string filePrefix = "PowerIcon_", int expectFrames = 0)
    {
        var done = new List<(string, string, string)>();
        Movie mv = Parse(gfx);
        // 2.2.0 (ME1 Code, J5): a named sprite (ME1's PCInventory: 88 = item categories)
        int spriteId = sprite >= 0 ? sprite : mostLabels ? mv.Sprites.OrderByDescending(k => k.Value.Labels.Count).Select(k => k.Key).DefaultIfEmpty(-1).First() : mv.RootChar;
        if (spriteId < 0 || !mv.Sprites.TryGetValue(spriteId, out Sprite icons))
        {
            say("  the power icon movie has no icon sprite on its root");
            return done;
        }
        say($"  power icon movie: sprite {spriteId}, {icons.FrameCount} frames, {icons.Labels.Count} labels, {mv.Shapes.Count} shapes");
        // 2.2.0: a named sprite must still have the frame count it was measured with (else the game files changed: no pictures)
        if (expectFrames > 0 && icons.FrameCount != expectFrames)
        {
            say($"  sprite {spriteId} has {icons.FrameCount} frames, not {expectFrames}: skipped");
            return done;
        }
        var frames = allFrames ? new SortedSet<int>(Enumerable.Range(1, icons.FrameCount)) : new SortedSet<int>(icons.Labels.Values);
        var labelOf = icons.Labels.GroupBy(kv => kv.Value).ToDictionary(g => g.Key, g => g.First().Key);
        foreach (int frame in frames)
        {
            try
            {
                Rgba img = Render(mv, icons, frame, px);
                if (img == null) continue;
                string file = $"{filePrefix}{frame}.png";
                img.SavePng(Path.Combine(outDir, file));
                done.Add((keyPrefix + frame, file, labelOf.TryGetValue(frame, out string l) ? l : ""));
            }
            catch (Exception e) { say($"  power icon frame {frame}: FAILED ({e.Message})"); }
        }
        return done;
    }
}
