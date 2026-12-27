// make-screens.exe <kenney_input-prompts folder> <lettering.png> <logo.png> <screens.bin> <preview.png>
// The pictures on the screen the game is not shown on (gx2_presentation.cpp): 1280x720, one for the GamePad, one for the
// TV. The lettering is a 1280x720 screenshot of the player's own game with lettering_shot.flag
// (notice_wiiu.cpp); the logo is a picture of it on white. The result has the game's lettering and logo in it: keep it beside the game, never publish it.
// GamePad and hand: Kenney's Input Prompts (CC0, www.kenney.nl).
using System; using System.Collections.Generic; using System.Drawing; using System.Drawing.Drawing2D; using System.Drawing.Imaging; using System.IO;
static class P {
  const int W = 1280, H = 720;
  static double[,] Alpha(string file, Rectangle to) {  // the picture's alpha, drawn into the rectangle
    var o = new double[W, H];
    using (var b = new Bitmap(file)) using (var s = new Bitmap(W, H, PixelFormat.Format32bppArgb)) {
      using (var g = Graphics.FromImage(s)) { g.InterpolationMode = InterpolationMode.HighQualityBicubic; g.PixelOffsetMode = PixelOffsetMode.HighQuality; g.DrawImage(b, to, 0, 0, b.Width, b.Height, GraphicsUnit.Pixel); }
      for (int y = to.Top; y < to.Bottom; y++) for (int x = to.Left; x < to.Right; x++) o[x, y] = s.GetPixel(x, y).A / 255.0;
    }
    return o;
  }
  static void Main(string[] v) {
    var pad = Alpha(Path.Combine(v[0], @"Nintendo WiiU\Double\wiiu_controller.png"), new Rectangle(560, 226, 160, 160));
    var hand = Alpha(Path.Combine(v[0], @"Touch\Double\touch_tap.png"), new Rectangle(596, 286, 104, 104));
    var logo = new double[W, H];
    using (var t = new Bitmap(v[2])) using (var cut = new Bitmap(t.Width, t.Height, PixelFormat.Format32bppArgb)) using (var s = new Bitmap(W, H, PixelFormat.Format32bppArgb)) {
      // On white or on nothing: white is empty, and the edges in between fade out.
      for (int y = 0; y < t.Height; y++) for (int x = 0; x < t.Width; x++) {
        var c = t.GetPixel(x, y); double k = c.A / 255.0 * Math.Min(1, (255 - Math.Min(c.R, Math.Min(c.G, c.B))) / 90.0);
        int l = (int)(k * Math.Min(255, 30 + c.R * .45 + c.G * .7 + c.B * .2)); cut.SetPixel(x, y, Color.FromArgb(255, l, l, l));
      }
      using (var g = Graphics.FromImage(s)) { g.Clear(Color.Black); g.InterpolationMode = InterpolationMode.HighQualityBicubic; g.PixelOffsetMode = PixelOffsetMode.HighQuality; g.DrawImage(cut, new Rectangle(1000, 562, 236, 236 * t.Height / t.Width)); }
      for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) logo[x, y] = s.GetPixel(x, y).R / 255.0 * .5;
    }
    var data = new List<byte>[2];
    using (var letters = new Bitmap(v[1])) using (var prev = new Bitmap(W, H * 2)) {
      for (int n = 0; n < 2; n++) {
        var a = new double[W, H]; int from = n == 0 ? 170 : 440;
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
          double near = 0; for (int j = -5; j <= 5; j++) for (int i = -5; i <= 5; i++) if (i * i + j * j <= 26 && x + i >= 0 && y + j >= 0 && x + i < W && y + j < H) near = Math.Max(near, hand[x + i, y + j]);
          a[x, y] = Math.Max(Math.Max(pad[x, y] * (1 - near), hand[x, y]), logo[x, y]);
          if (y >= 412 && y < 472) a[x, y] = Math.Max(a[x, y], letters.GetPixel(x, from + y - 412).R / 255.0);
        }
        var d = data[n] = new List<byte>(); int run = 0, last = -1;
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
          int c = (int)(Math.Min(1, a[x, y]) * 255 + .5); if (c < 6) c = 0; prev.SetPixel(x, y + n * H, Color.FromArgb(c * 226 / 255, c * 222 / 255, c * 202 / 255));
          if (c == last && run < 256) { run++; continue; }
          if (run > 0) { d.Add((byte)(run - 1)); d.Add((byte)last); } last = c; run = 1;
        }
        d.Add((byte)(run - 1)); d.Add((byte)last);
      }
      prev.Save(v[4]);
    }
    using (var f = File.Create(v[3])) {
      Action<int> word = x => { f.WriteByte((byte)(x >> 24)); f.WriteByte((byte)(x >> 16)); f.WriteByte((byte)(x >> 8)); f.WriteByte((byte)x); };
      foreach (char c in "SCR1") f.WriteByte((byte)c); word(W); word(H);
      for (int c = 0; c < 256; c++) { f.WriteByte((byte)(c * 226 / 255)); f.WriteByte((byte)(c * 222 / 255)); f.WriteByte((byte)(c * 202 / 255)); }
      word(data[0].Count); word(data[1].Count); foreach (var d in data) f.Write(d.ToArray(), 0, d.Count);
      Console.WriteLine(f.Length + " bytes");
    }
  }
}
