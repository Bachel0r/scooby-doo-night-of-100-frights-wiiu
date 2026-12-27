// The player's own discs, read straight from the image: GameCube (.iso/.gcm/.ciso, also .nkit.iso) and Xbox (.iso).
using System; using System.Collections.Generic; using System.IO; using System.Security.Cryptography; using System.Text;

abstract class Source {   // one file of the title
    public string Path; public long Size;
    public abstract void Read(long offset, byte[] to, int at, int count);
    public byte[] All() { var b = new byte[Size]; Read(0, b, 0, b.Length); return b; }
}
sealed class Bytes : Source {
    readonly byte[] data;
    public Bytes(string path, byte[] b) { Path = path; data = b; Size = b.Length; }
    public override void Read(long offset, byte[] to, int at, int count) { Buffer.BlockCopy(data, (int)offset, to, at, count); }
}
sealed class InImage : Source {
    readonly Image image; readonly long start;
    public InImage(string path, Image i, long offset, long size) { Path = path; image = i; start = offset; Size = size; }
    public override void Read(long offset, byte[] to, int at, int count) { image.Read(start + offset, to, at, count); }
}

class Image : IDisposable {
    readonly FileStream f; readonly long block; readonly int[] stored;   // CISO only: block -> place in the file, or -1
    public readonly string File; public readonly long Length;
    public Image(string path) {
        File = path; f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, 1 << 16); Length = f.Length;
        var h = new byte[0x8000]; int n = Fill(h, 0, h.Length);
        if (n == h.Length && Encoding.ASCII.GetString(h, 0, 4) == "CISO") {
            block = BitConverter.ToUInt32(h, 4); if (block < 0x8000 || block % 0x8000 != 0) throw new InvalidDataException("CISO");
            stored = new int[0x8000 - 8]; Length = 0;
            for (int i = 0, k = 0; i < stored.Length; i++) { stored[i] = h[8 + i] == 1 ? k++ : -1; if (stored[i] >= 0) Length = (i + 1) * block; }
        }
    }
    int Fill(byte[] b, int at, int n) { int got = 0; while (got < n) { int k = f.Read(b, at + got, n - got); if (k <= 0) break; got += k; } return got; }
    public void Read(long off, byte[] to, int at, int count) {
        lock (f) while (count > 0) {
            int n = count; long pos = off;
            if (stored != null) {
                long i = off / block, o = off % block; n = (int)Math.Min(count, block - o); int k = i < stored.Length ? stored[i] : -1;
                if (k < 0) { Array.Clear(to, at, n); off += n; at += n; count -= n; continue; }   // a CISO leaves out blocks of zeros
                pos = 0x8000 + k * block + o;
            }
            if (f.Position != pos) f.Position = pos;
            if (Fill(to, at, n) != n) throw new EndOfStreamException(T._("cut", System.IO.Path.GetFileName(File)));
            off += n; at += n; count -= n;
        }
    }
    public byte[] Read(long off, int count) { var b = new byte[count]; Read(off, b, 0, count); return b; }
    public void Dispose() { f.Dispose(); }
}

static class BE {
    public static uint U(byte[] b, int o) { return (uint)(b[o] << 24 | b[o + 1] << 16 | b[o + 2] << 8 | b[o + 3]); }
    public static int S(byte[] b, int o) { return b[o] << 8 | b[o + 1]; }
    public static void Put(byte[] b, int o, ulong v, int n) { for (int k = 0; k < n; k++) b[o + k] = (byte)(v >> 8 * (n - 1 - k)); }
}

sealed class GameCube {
    public const string Id = "GIHE78";
    public static bool Is(Image i) { return i.Length > 0x2440 && BE.U(i.Read(0x1C, 4), 0) == 0xC2339F3D; }
    // Empty when it is the right disc, else what is wrong.
    public static string Problem(Image i, string file) {
        var h = i.Read(0, 0x60); string id = Encoding.ASCII.GetString(h, 0, 6), title = Encoding.ASCII.GetString(h, 0x20, 0x40).TrimEnd('\0', ' ');
        if (id != Id) return T._("wrongregion", title, id, file);
        if (h[7] != 1) return T._("wrongversion", h[7], file);
        return "";
    }
    // All files as the game finds them: sys/ and files/ below prefix.
    public static List<Source> Files(Image d, string prefix) {
        var L = new List<Source>(); var h = d.Read(0, 0x440); uint dol = BE.U(h, 0x420), fo = BE.U(h, 0x424), fs = BE.U(h, 0x428);
        if (fs < 12 || fs > 1 << 24) throw new InvalidDataException("FST");
        Action<string, long, long> add = (p, o, s) => L.Add(new InImage(prefix + p, d, o, s));
        add("sys/boot.bin", 0, 0x440); add("sys/bi2.bin", 0x440, 0x2000);
        var a = d.Read(0x2440, 0x20); add("sys/apploader.img", 0x2440, 0x20 + (long)BE.U(a, 0x14) + BE.U(a, 0x18));
        var dh = d.Read(dol, 0x100); long end = 0; for (int i = 0; i < 18; i++) end = Math.Max(end, (long)BE.U(dh, i * 4) + BE.U(dh, 0x90 + i * 4));
        add("sys/main.dol", dol, end); add("sys/fst.bin", fo, fs);
        var f = d.Read(fo, (int)fs); int n = (int)BE.U(f, 8), names = n * 12; var stack = new Stack<KeyValuePair<int, string>>(); stack.Push(new KeyValuePair<int, string>(n, "files/"));
        for (int i = 1; i < n; i++) {
            while (i >= stack.Peek().Key) stack.Pop();
            int s = names + (int)(BE.U(f, i * 12) & 0xFFFFFF), e = s; while (f[e] != 0) e++;
            string name = Encoding.GetEncoding(28591).GetString(f, s, e - s); if (name.IndexOfAny(new[] { '/', '\\' }) >= 0 || name == "..") throw new InvalidDataException("FST");
            string p = stack.Peek().Value + name;
            if (f[i * 12] != 0) stack.Push(new KeyValuePair<int, string>((int)BE.U(f, i * 12 + 8), p + "/")); else add(p, BE.U(f, i * 12 + 4), BE.U(f, i * 12 + 8));
        }
        return L;
    }
}

sealed class Xbox {
    static long Base(Image i) {
        foreach (long b in new long[] { 0, 0xFD90000, 0x18300000, 0x2080000 })
            if (b + 0x10800 < i.Length && Encoding.ASCII.GetString(i.Read(b + 0x10000, 20)) == "MICROSOFT*XBOX*MEDIA") return b;
        return -1;
    }
    public static bool Is(Image i) { return Base(i) >= 0; }
    // The story scenes the game knows: PS2 and Xbox play them live where the GameCube plays a movie.
    static readonly HashSet<uint> Known = new HashSet<uint> { 0x0d550de4, 0x3f53b58d, 0x5c1353cd, 0xa1f375f2, 0xa1f375f3, 0xa1f375f4, 0xa1f375f5, 0xa1f375f6, 0xa1f375f7, 0xa1f375f8, 0xa1f375f9, 0xa1f375fa, 0xdf955b06, 0xdf955b07 };
    public static int Wanted { get { return Known.Count; } }
    public static List<Source> Scenes(Image d, string prefix) {
        long b = Base(d); var files = new SortedDictionary<string, long[]>(StringComparer.Ordinal); var h = d.Read(b + 0x10014, 8);
        Folder(d, b, BitConverter.ToUInt32(h, 0), BitConverter.ToUInt32(h, 4), "", files, 0);
        var found = new SortedDictionary<uint, Source>();
        foreach (var f in files) if (f.Key.EndsWith(".HIP", StringComparison.OrdinalIgnoreCase))
            Hip.Walk((o, n) => d.Read(f.Value[0] + o, n), f.Value[1], (id, type, name, o, s) => {
                if (type != "CSN " || !Known.Contains(id) || found.ContainsKey(id) || s < 0x50) return;
                var c = d.Read(f.Value[0] + o, 8); if (Encoding.ASCII.GetString(c, 0, 4) != "CTSN" || BitConverter.ToUInt32(c, 4) != id) return;
                found[id] = new InImage(prefix + id.ToString("x8") + ".csn", d, f.Value[0] + o, s);
            });
        return new List<Source>(found.Values);
    }
    static void Folder(Image d, long b, uint sector, uint size, string pre, IDictionary<string, long[]> to, int deep) {
        if (size == 0 || size > 1 << 24 || deep > 16) return;
        var t = d.Read(b + sector * 2048L, (int)size); var st = new Stack<int>(); var seen = new HashSet<int>(); st.Push(0);
        while (st.Count > 0) {
            int o = st.Pop(); if (o + 14 > t.Length || !seen.Add(o)) continue;
            int l = BitConverter.ToUInt16(t, o), r = BitConverter.ToUInt16(t, o + 2), n = t[o + 13]; if (l == 0xFFFF || o + 14 + n > t.Length) continue;
            uint at = BitConverter.ToUInt32(t, o + 4), len = BitConverter.ToUInt32(t, o + 8); string name = pre + Encoding.GetEncoding(28591).GetString(t, o + 14, n);
            if ((t[o + 12] & 16) != 0) Folder(d, b, at, len, name + "/", to, deep + 1); else to[name] = new long[] { b + at * 2048L, len };
            if (l != 0) st.Push(l * 4); if (r != 0) st.Push(r * 4);
        }
    }
}

static class Hip {   // the game's asset packs
    public delegate void Found(uint id, string type, string name, uint offset, uint size);
    public static void Walk(Func<long, int, byte[]> read, long size, Found found) {
        long at = 0; byte[] w = new byte[0];   // a small window, the tables lie together
        Func<long, int, int> need = (o, n) => { if (o < at || o + n > at + w.Length) { at = o; w = read(o, (int)Math.Min(size - o, 1 << 16)); } return (int)(o - at); };
        Action<long, long> go = null;
        go = (o, e) => {
            while (o + 8 <= e) {
                int i = need(o, 8); string t = Encoding.ASCII.GetString(w, i, 4); uint n = BE.U(w, i + 4);
                if (t == "PACK" || t == "DICT" || t == "ATOC" || t == "LTOC" || t == "STRM") go(o + 8, Math.Min(e, o + 8 + n));
                else if (t == "AHDR" && n >= 24 && n < 4096 && o + 8 + n <= size) {
                    i = need(o, (int)(8 + n)); string name = "";
                    for (int k = i + 44; k < i + 8 + n && w[k] != 0; k++) name += (char)w[k];
                    found(BE.U(w, i + 8), Encoding.ASCII.GetString(w, i + 12, 4), name, BE.U(w, i + 16), BE.U(w, i + 20));
                }
                o += 8 + (long)n;
            }
        };
        go(0, size);
    }
    public sealed class Asset { public uint Id; public string Type, Name; public byte[] Data; }
    public static List<Asset> Assets(Source f, Func<string, string, bool> wanted) {
        var L = new List<Asset>(); Func<long, int, byte[]> read = (o, n) => { var b = new byte[n]; f.Read(o, b, 0, n); return b; };
        Walk(read, f.Size, (id, type, name, o, s) => { if (wanted(type, name) && (long)o + s <= f.Size) L.Add(new Asset { Id = id, Type = type, Name = name, Data = read(o, (int)s) }); });
        return L;
    }
}
