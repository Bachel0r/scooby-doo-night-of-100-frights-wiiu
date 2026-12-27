// Made from the player's own disc: the sharp menu pictures (sharp.bin) and the start sound (bootSound.btsnd).
// The same method as wiiu/tools/make-sharp-pack.py, which follows FrightWorks' sharp_font.cpp (GPL-3.0).
using System; using System.Collections.Generic; using System.IO; using System.Linq; using System.Text;

static class BootSound {
    static double[] Get(Source hip, string name) {
        var A = Hip.Assets(hip, (t, n) => n == name && (t == "SND " || t == "SNDS") || t == "SNDI"); var s = A.First(x => x.Type != "SNDI"); var d = s.Data;
        foreach (var i in A.Where(x => x.Type == "SNDI")) for (int o = 0; o + 0x64 <= i.Data.Length; o += 4) {
            if (BE.U(i.Data, o + 0x60) != s.Id) continue; long n = BE.U(i.Data, o), nib = BE.U(i.Data, o + 4), rate = BE.U(i.Data, o + 8);
            if (rate < 8000 || rate > 48000 || n == 0 || Math.Abs(nib - n * 16 / 14.0) >= 40) continue;
            var c = new int[16]; for (int k = 0; k < 16; k++) c[k] = (short)BE.S(i.Data, o + 0x1C + 2 * k);
            var x = new double[n]; int at = 0, h1 = 0, h2 = 0;   // DSP ADPCM
            for (int f = 0; f + 1 < d.Length && at < n; f += 8) {
                int sc = 1 << (d[f] & 15), q = d[f] >> 4 & 7;
                for (int k = 2; k < 16 && f + k / 2 < d.Length; k++) { int v = k % 2 == 0 ? d[f + k / 2] >> 4 : d[f + k / 2] & 15; if (v > 7) v -= 16;
                    int y = Math.Max(-32768, Math.Min(32767, (v * sc * 2048 + c[2 * q] * h1 + c[2 * q + 1] * h2 + 1024) >> 11)); h2 = h1; h1 = y; if (at < n) x[at++] = y / 32768.0; }
            }
            var r = new double[(int)(n * 48000L / rate)];
            for (int k = 0; k < r.Length; k++) { double p = k * (double)rate / 48000; int a = (int)p; r[k] = a >= n - 1 ? x[n - 1] : x[a] + (x[a + 1] - x[a]) * (p - a); }
            return r;
        }
        throw new InvalidDataException(name);
    }
    // Thunder, then the wolf, then Scooby.
    public static byte[] Make(Func<string, Source> file) {
        int frames = 249600, fade = 16800, quiet = 33600; var b = new double[2 * frames];
        Action<string, string, double, double, double> add = (f, n, t, peak, pan) => {
            var x = Get(file(f), n); double m = x.Max(v => Math.Abs(v)); int a = (int)(t * 48000);
            for (int i = 0; i < x.Length && a + i < frames; i++) { double v = x[i] / m * peak; b[2 * (a + i)] += v * Math.Min(1, 1 - pan); b[2 * (a + i) + 1] += v * Math.Min(1, 1 + pan); }
        };
        add("O0/o005.HIP", "thunder3", 0, .75, -.15); add("H0/h001.HIP", "wolf_howl2", .9, .6, .35); add("boot.HIP", "Scooby_Oh_No", 3.75, .95, 0);
        for (int i = 0; i < fade; i++) { double g = Math.Pow(1 - i / (double)(fade - 1), 1.5); b[2 * (frames - fade + i)] *= g; b[2 * (frames - fade + i) + 1] *= g; }
        double top = b.Max(v => Math.Abs(v)); var o = new byte[8 + 4 * (frames + quiet)]; BE.Put(o, 0, 2, 4); BE.Put(o, 4, (ulong)frames, 4);
        for (int i = 0; i < b.Length; i++) BE.Put(o, 8 + 2 * i, (ulong)(ushort)(short)(b[i] * (.8 / top) * 32767), 2);
        return o;
    }
}

static class Sharp {
    sealed class Item { public ulong Key; public int W, H, S; public bool Colour; public byte[] Data; }
    static readonly Dictionary<string, int> Icons = new Dictionary<string, int> { { "arrow_6", 3 }, { "token_icon", 3 }, { "paws_map", 3 }, { "paws_corner", 3 }, { "SD_tag_map", 3 }, { "mnu4_skull_key_off", 3 }, { "SD_tag_2", 4 }, { "warp_icon", 3 }, { "scooby_head_BG", 3 } };

    static ulong Fnv(byte[] d) { ulong h = 0xCBF29CE484222325; foreach (var c in d) h = (h ^ c) * 0x100000001B3; return h; }
    static byte[] Decode(byte[] b, out int w, out int h) {   // RenderWare GameCube texture, RGBA8 or RGB5A3, one level
        w = BE.S(b, 144); h = BE.S(b, 146); int fmt = b[150]; long size = BE.U(b, 156); var o = new byte[w * h * 4]; int p = 160;
        if (b[149] != 1 || !(fmt == 6 && size == w * h * 4 || fmt == 5 && size == w * h * 2)) throw new InvalidDataException("texture");
        for (int by = 0; by < h; by += 4) for (int bx = 0; bx < w; bx += 4) {
            for (int i = 0; i < 16; i++) {
                int q = ((by + i / 4) * w + bx + i % 4) * 4;
                if (fmt == 6) { o[q] = b[p + 2 * i + 1]; o[q + 1] = b[p + 32 + 2 * i]; o[q + 2] = b[p + 33 + 2 * i]; o[q + 3] = b[p + 2 * i]; }
                else { int v = BE.S(b, p + 2 * i); bool s = (v & 0x8000) != 0;
                    o[q] = (byte)(s ? (v >> 10 & 31) * 255 / 31 : (v >> 8 & 15) * 17); o[q + 1] = (byte)(s ? (v >> 5 & 31) * 255 / 31 : (v >> 4 & 15) * 17);
                    o[q + 2] = (byte)(s ? (v & 31) * 255 / 31 : (v & 15) * 17); o[q + 3] = (byte)(s ? 255 : (v >> 12 & 7) * 255 / 7); }
            }
            p += fmt == 6 ? 64 : 32;
        }
        return o;
    }
    static byte[] Font(byte[] dol, int at) {   // 256x256, 16 shades, white; its palette lies 36 bytes before
        var o = new byte[65536 * 4]; int p = 0;
        for (int by = 0; by < 256; by += 8) for (int bx = 0; bx < 256; bx += 8) for (int i = 0; i < 64; i++, p++) {
            int n = p % 2 == 0 ? dol[at + p / 2] >> 4 : dol[at + p / 2] & 15, c = BE.S(dol, at - 36 + 2 * n), q = ((by + i / 8) * 256 + bx + i % 8) * 4;
            if ((c & 0xFFF) != 0xFFF) throw new InvalidDataException("font");
            o[q] = o[q + 1] = o[q + 2] = 255; o[q + 3] = (byte)((c & 0x8000) != 0 ? 255 : (c >> 12 & 7) * 255 / 7);
        }
        return o;
    }

    static double Sinc(double x) { return x == 0 ? 1 : Math.Sin(Math.PI * x) / (Math.PI * x); }
    static double[][] Taps(int n, int s, bool smooth) {   // rows: weights of the old pixels
        var m = new double[n * s][];
        for (int i = 0; i < n * s; i++) {
            m[i] = new double[n]; double u = (i + .5) / s - .5;
            if (!smooth) { u = Math.Max(0, Math.Min(n - 1, u)); int a = (int)u, b = Math.Min(a + 1, n - 1); m[i][a] += 1 - (u - a); m[i][b] += u - a; continue; }
            int f = (int)Math.Floor(u) - 2; var w = new double[6]; double t = 0;
            for (int k = 0; k < 6; k++) { double x = u - (f + k); w[k] = Math.Abs(x) < 3 ? Sinc(x) * Sinc(x / 3) : 0; t += w[k]; }
            for (int k = 0; k < 6; k++) m[i][Math.Max(0, Math.Min(n - 1, f + k))] += w[k] / t;
        }
        return m;
    }
    static double[] Scale(double[] f, int w, int h, int s, bool smooth) {
        var X = Taps(w, s, smooth); var Y = Taps(h, s, smooth); var t = new double[h * w * s]; var o = new double[h * s * w * s];
        for (int y = 0; y < h; y++) for (int x = 0; x < w * s; x++) { double v = 0; for (int k = 0; k < w; k++) if (X[x][k] != 0) v += f[y * w + k] * X[x][k]; t[y * w * s + x] = v; }
        for (int y = 0; y < h * s; y++) for (int k = 0; k < h; k++) { double q = Y[y][k]; if (q != 0) for (int x = 0; x < w * s; x++) o[y * w * s + x] += q * t[k * w * s + x]; }
        return o;
    }
    static double[] Gradient(double[] f, int w, int h) {
        var o = new double[w * h];
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            double a = .5 * (f[y * w + Math.Min(w - 1, x + 1)] - f[y * w + Math.Max(0, x - 1)]), b = .5 * (f[Math.Min(h - 1, y + 1) * w + x] - f[Math.Max(0, y - 1) * w + x]);
            o[y * w + x] = Math.Max(Math.Sqrt(a * a + b * b), 1e-4);
        }
        return o;
    }
    static double Clip(double v, double a, double b) { return v < a ? a : v > b ? b : v; }
    static byte Rint(double v) { return (byte)Math.Round(v); }

    static byte[] SharpenFont(byte[] img, int w, int h, int s) {
        var a = new double[w * h]; for (int i = 0; i < a.Length; i++) a[i] = img[4 * i + 3] / 255.0;
        var v = Scale(a, w, h, s, true); var g = Gradient(v, w * s, h * s); var o = new byte[v.Length];
        for (int i = 0; i < o.Length; i++) o[i] = Rint(Clip(.5 + (v[i] - .5) / g[i], 0, 1) * 255);
        return o;
    }
    static double D2(double[] a, double[] b) { double t = 0; for (int k = 0; k < 4; k++) t += (a[k] - b[k]) * (a[k] - b[k]); return t; }
    static double[][] KMeans(double[][] X, int K, out double rms) {
        var m = new double[4]; foreach (var x in X) for (int k = 0; k < 4; k++) m[k] += x[k] / X.Length;
        var C = new List<double[]>(); int at = 0; double best = double.MaxValue; for (int i = 0; i < X.Length; i++) { double d = D2(X[i], m); if (d < best) { best = d; at = i; } } C.Add((double[])X[at].Clone());
        var near = new double[X.Length]; for (int i = 0; i < near.Length; i++) near[i] = double.MaxValue;
        while (C.Count < K) { at = 0; best = -1; for (int i = 0; i < X.Length; i++) { near[i] = Math.Min(near[i], D2(X[i], C[C.Count - 1])); if (near[i] > best) { best = near[i]; at = i; } } C.Add((double[])X[at].Clone()); }
        Func<double[], int> nearest = x => { int b = 0; double q = double.MaxValue; for (int k = 0; k < K; k++) { double d = D2(x, C[k]); if (d < q) { q = d; b = k; } } return b; };
        for (int it = 0; it < 25; it++) {
            var sum = new double[K, 4]; var n = new int[K];
            foreach (var x in X) { int l = nearest(x); n[l]++; for (int c = 0; c < 4; c++) sum[l, c] += x[c]; }
            for (int k = 0; k < K; k++) if (n[k] > 0) for (int c = 0; c < 4; c++) C[k][c] = sum[k, c] / n[k];
        }
        double t = 0; foreach (var x in X) t += D2(x, C[nearest(x)]); rms = Math.Sqrt(t / X.Length); return C.ToArray();
    }
    static int[] Order(int K, Func<int, double> v) { return Enumerable.Range(0, K).OrderBy(v).ToArray(); }   // stable
    static byte[] SharpenFlat(byte[] img, int w, int h, int s) {
        var P = new double[w * h][]; for (int i = 0; i < P.Length; i++) { double a = img[4 * i + 3] / 255.0; P[i] = new double[] { img[4 * i] * a, img[4 * i + 1] * a, img[4 * i + 2] * a, img[4 * i + 3] }; }
        var flat = new List<double[]>();
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            var p = P[y * w + x]; double d = 0;
            foreach (int q in new[] { y * w + Math.Min(w - 1, x + 1), y * w + Math.Max(0, x - 1), Math.Min(h - 1, y + 1) * w + x, Math.Max(0, y - 1) * w + x }) for (int k = 0; k < 4; k++) d = Math.Max(d, Math.Abs(p[k] - P[q][k]));
            if (d < 20) flat.Add(p);
        }
        if (flat.Count <= 8) flat = P.ToList();
        double[][] C = null; var FX = flat.ToArray(); for (int n = 1; n <= 8; n++) { double rms; C = KMeans(FX, n, out rms); if (rms < 10) break; }
        int K = C.Length; var ok = new bool[K, K]; for (int i = 0; i < K; i++) for (int j = 0; j < K; j++) {
            ok[i, j] = true; double L = Math.Max(D2(C[i], C[j]), 1e-6);
            for (int k = 0; k < K; k++) { if (k == i || k == j) continue; double t = 0, r = 0; for (int c = 0; c < 4; c++) t += (C[k][c] - C[j][c]) * (C[i][c] - C[j][c]); t /= L;
                for (int c = 0; c < 4; c++) { double e = C[k][c] - (C[j][c] + t * (C[i][c] - C[j][c])); r += e * e; } if (.1 < t && t < .9 && r < .0625 * L) ok[i, j] = false; }
        }
        var M = new double[K][]; for (int k = 0; k < K; k++) M[k] = new double[w * h];
        for (int i = 0; i < P.Length; i++) {
            var x = P[i]; var ord = Order(K, k => D2(x, C[k])); int bi = ord[0], bj = -1; double best = D2(x, C[bi]) - 1, bt = 1;
            for (int a = 0; a < Math.Min(3, K); a++) for (int b = a + 1; b < Math.Min(3, K); b++) {
                int ki = ord[a], kj = ord[b]; double L = Math.Max(D2(C[ki], C[kj]), 1e-6), t = 0, r = 0; for (int c = 0; c < 4; c++) t += (x[c] - C[kj][c]) * (C[ki][c] - C[kj][c]); t = Clip(t / L, 0, 1);
                for (int c = 0; c < 4; c++) { double e = x[c] - (C[kj][c] + t * (C[ki][c] - C[kj][c])); r += e * e; }
                if (r < best && ok[ki, kj]) { best = r; bi = ki; bj = kj; bt = t; }
            }
            M[bi][i] = bt; if (bj >= 0) M[bj][i] = 1 - bt;
        }
        int W = w * s, H = h * s; var big = new double[K][]; var colour = new double[K][][];
        for (int k = 0; k < K; k++) {   // shading inside a region: its own nearly pure pixels, else its mean colour
            big[k] = Scale(M[k], w, h, s, true); var wk = M[k].Select(v => Clip((v - .6) / .4, 0, 1)).ToArray(); var den = Scale(wk, w, h, s, false); colour[k] = new double[4][];
            for (int c = 0; c < 4; c++) { int cc = c, kk = k; var num = Scale(wk.Select((v, i) => v * P[i][cc]).ToArray(), w, h, s, false); for (int i = 0; i < num.Length; i++) num[i] = den[i] > .05 ? num[i] / Math.Max(den[i], 1e-9) : C[kk][cc]; colour[k][c] = num; }
        }
        var first = new int[W * H]; var second = new int[W * H]; var margin = new double[W * H];
        for (int i = 0; i < W * H; i++) { int ii = i; var o = Order(K, k => -big[k][ii]); first[i] = second[i] = o[0]; if (K > 1) { second[i] = o[1]; margin[i] = big[o[0]][i] - big[o[1]][i]; } }
        var g = Gradient(margin, W, H); var res = new byte[W * H * 4];
        for (int i = 0; i < W * H; i++) {
            var c1 = colour[first[i]]; var c2 = colour[second[i]]; double t = K > 1 ? Clip(.5 + margin[i] / (2 * g[i]), .5, 1) : 1, a = Clip(c1[3][i] * t + c2[3][i] * (1 - t), 0, 255);
            Func<int, double> tint = c => a >= .5 ? c1[c][i] * t + c2[c][i] * (1 - t) : c1[3][i] >= .5 ? c1[c][i] : c2[c][i]; double ta = Math.Max(tint(3), 1e-3);
            for (int c = 0; c < 3; c++) res[4 * i + c] = Rint(Clip(tint(c) * 255 / ta, 0, 255)); res[4 * i + 3] = Rint(a);
        }
        return res;
    }
    static byte[] Halve(byte[] b, int w, int h, bool colour) {
        int n = colour ? 4 : 1; var o = new byte[w / 2 * (h / 2) * n];
        for (int y = 0; y < h / 2; y++) for (int x = 0; x < w / 2; x++) {
            int p = (2 * y * w + 2 * x) * n, r = p + w * n, q = (y * (w / 2) + x) * n; var at = new[] { p, r, p + n, r + n };
            if (!colour) { o[q] = Rint(at.Sum(k => (double)b[k]) / 4); continue; }
            double a = at.Sum(k => (double)b[k + 3]) / 4; o[q + 3] = Rint(a);
            for (int c = 0; c < 3; c++) o[q + c] = Rint(a > 0 ? at.Sum(k => (double)b[k + c] * b[k + 3]) / 4 / a : at.Sum(k => (double)b[k + c]) / 4);
        }
        return o;
    }
    static byte[] Levels(byte[] big, int w, int h, bool colour) { var a = Halve(big, w, h, colour); return big.Concat(a).Concat(Halve(a, w / 2, h / 2, colour)).ToArray(); }

    public static byte[] Make(byte[] dol, Source mnu4) {
        var work = new List<Func<Item>>(); var seen = new HashSet<ulong>();
        foreach (int at in new[] { 0x1af818, 0x1a7540 }) {   // dialogue font, menu font
            var img = Font(dol, at); ulong key = Fnv(img); work.Add(() => new Item { Key = key, W = 256, H = 256, S = 3, Data = Levels(SharpenFont(img, 256, 256, 3), 768, 768, false) });
        }
        foreach (var t in Hip.Assets(mnu4, (ty, n) => ty == "RWTX" && (Icons.ContainsKey(n) || n.StartsWith("roomD_") || n.StartsWith("roomL_")))) {
            int s = Icons.ContainsKey(t.Name) ? Icons[t.Name] : 3, w, h; var img = Decode(t.Data, out w, out h); ulong key = Fnv(img); if (!seen.Add(key)) continue;
            work.Add(() => new Item { Key = key, W = w, H = h, S = s, Colour = true, Data = Levels(SharpenFlat(img, w, h, s), w * s, h * s, true) });
        }
        var items = work.AsParallel().AsOrdered().Select(f => f()).ToList(); int pos = 8 + 32 * items.Count; var o = new byte[pos + items.Sum(i => i.Data.Length)];
        Encoding.ASCII.GetBytes("NSH1", 0, 4, o, 0); BE.Put(o, 4, (ulong)items.Count, 4); int e = 8;
        foreach (var i in items) {
            BE.Put(o, e, i.Key, 8); BE.Put(o, e + 8, (ulong)i.W, 2); BE.Put(o, e + 10, (ulong)i.H, 2); BE.Put(o, e + 12, (ulong)(i.W * i.S), 2); BE.Put(o, e + 14, (ulong)(i.H * i.S), 2);
            o[e + 16] = (byte)(i.Colour ? 1 : 0); o[e + 17] = 3; BE.Put(o, e + 20, (ulong)pos, 4); BE.Put(o, e + 24, (ulong)i.Data.Length, 4); BE.Put(o, e + 28, Crc(i.Data), 4); e += 32;
            Buffer.BlockCopy(i.Data, 0, o, pos, i.Data.Length); pos += i.Data.Length;
        }
        return o;
    }
    static uint Crc(byte[] d) { var t = new uint[256]; for (uint i = 0; i < 256; i++) { uint c = i; for (int k = 0; k < 8; k++) c = (c & 1) != 0 ? 0xEDB88320 ^ c >> 1 : c >> 1; t[i] = c; } uint r = 0xFFFFFFFF; foreach (var b in d) r = t[(r ^ b) & 255] ^ r >> 8; return ~r; }
}
