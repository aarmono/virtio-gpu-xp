// Measures what a person at a local QEMU window (SDL or GTK) sees of
// "gfxbench latency": how long after the guest starts drawing a change it
// appears in the window. scripts\latency.ps1 runs it next to QEMU.
//
// Two threads share one clock:
//   - the serial thread reads the guest's COM1 over a TCP chardev and logs
//     each line as it arrives ("L,ms,line"). gfxbench writes "S id n" just
//     before it starts trial n, so its arrival is the start time.
//   - the capture thread copies the marker's 128x8 pixels out of the screen
//     (what the desktop compositor shows) as fast as it can and logs each new
//     marker it decodes ("V,ms,id,n").
// The latency of trial n is V - S. Screen capture runs at a few hundred
// samples a second at least; its rate is logged at the end.
//
// The window is found from QEMU's process id, made topmost so nothing covers
// it, and searched for the marker's sync pattern once gfxbench has drawn its
// first marker. Written for the C# 5 compiler of Windows PowerShell 5.1.

using System;
using System.Diagnostics;
using System.IO;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

public static class LatencyProbe
{
    const int Cells = 32, CellW = 4, MarkerW = Cells * CellW, MarkerH = 8;

    [StructLayout(LayoutKind.Sequential)]
    struct RECT { public int Left, Top, Right, Bottom; }

    [StructLayout(LayoutKind.Sequential)]
    struct BITMAPINFOHEADER {
        public int biSize, biWidth, biHeight;
        public short biPlanes, biBitCount;
        public int biCompression, biSizeImage, biXPelsPerMeter, biYPelsPerMeter, biClrUsed, biClrImportant;
    }

    [DllImport("user32.dll")] static extern IntPtr GetDC(IntPtr hwnd);
    [DllImport("user32.dll")] static extern int ReleaseDC(IntPtr hwnd, IntPtr dc);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr hwnd, out RECT rect);
    [DllImport("user32.dll")] static extern int GetSystemMetrics(int index);
    [DllImport("user32.dll")] static extern bool SetWindowPos(IntPtr hwnd, IntPtr after, int x, int y, int cx, int cy, uint flags);
    [DllImport("gdi32.dll")] static extern IntPtr CreateCompatibleDC(IntPtr dc);
    [DllImport("gdi32.dll")] static extern bool DeleteDC(IntPtr dc);
    [DllImport("gdi32.dll")] static extern IntPtr SelectObject(IntPtr dc, IntPtr obj);
    [DllImport("gdi32.dll")] static extern bool DeleteObject(IntPtr obj);
    [DllImport("gdi32.dll")] static extern bool BitBlt(IntPtr dst, int x, int y, int w, int h, IntPtr src, int sx, int sy, int rop);
    [DllImport("gdi32.dll")] static extern bool GdiFlush();
    [DllImport("gdi32.dll")] static extern IntPtr CreateDIBSection(IntPtr dc, ref BITMAPINFOHEADER bmi, uint usage, out IntPtr bits, IntPtr section, uint offset);

    const int SRCCOPY = 0x00CC0020;

    // A top-down 32bpp DIB section selected into a memory DC.
    class Grab : IDisposable
    {
        public IntPtr Dc, Bitmap, Old, Bits;
        public int Width, Height;
        public Grab(int w, int h)
        {
            Width = w; Height = h;
            BITMAPINFOHEADER bmi = new BITMAPINFOHEADER();
            bmi.biSize = Marshal.SizeOf(typeof(BITMAPINFOHEADER));
            bmi.biWidth = w; bmi.biHeight = -h; bmi.biPlanes = 1; bmi.biBitCount = 32;
            IntPtr screen = GetDC(IntPtr.Zero);
            Dc = CreateCompatibleDC(screen);
            Bitmap = CreateDIBSection(screen, ref bmi, 0, out Bits, IntPtr.Zero, 0);
            ReleaseDC(IntPtr.Zero, screen);
            Old = SelectObject(Dc, Bitmap);
        }
        public void From(IntPtr screen, int x, int y)
        {
            BitBlt(Dc, 0, 0, Width, Height, screen, x, y, SRCCOPY);
            GdiFlush();
        }
        public uint Pixel(int x, int y) { return (uint)Marshal.ReadInt32(Bits, (y * Width + x) * 4); }
        public void Dispose() { SelectObject(Dc, Old); DeleteObject(Bitmap); DeleteDC(Dc); }
    }

    static int Bit(uint pixel)
    {
        int r = (int)((pixel >> 16) & 255), g = (int)((pixel >> 8) & 255), b = (int)(pixel & 255);
        if (r > 192 && g > 192 && b > 192) return 1;
        if (r < 64 && g < 64 && b < 64) return 0;
        return -1;
    }

    // The marker whose top-left is (x, y) in the grab, or -1.
    static long Decode(Grab g, int x, int y)
    {
        uint bits = 0;
        for (int cell = 0; cell < Cells; cell++) {
            int px = x + cell * CellW + CellW / 2;
            int top = Bit(g.Pixel(px, y + 1));
            if (top < 0 || top != Bit(g.Pixel(px, y + 6))) return -1;
            bits = (bits << 1) | (uint)top;
        }
        if ((bits >> 28) != 0xB) return -1;
        uint id = (bits >> 24) & 15, counter = (bits >> 8) & 0xFFFF, check = bits & 0xFF;
        if ((((counter & 0xFF) ^ (counter >> 8) ^ (id * 17) ^ 0xA5) & 0xFF) != check) return -1;
        return bits;
    }

    // Search a window for a marker; returns its screen position.
    static bool Find(IntPtr hwnd, out int sx, out int sy)
    {
        sx = sy = 0;
        RECT r;
        if (!GetWindowRect(hwnd, out r)) return false;
        return FindIn(r, out sx, out sy);
    }

    // Search a screen rectangle (clipped to the primary screen) for a marker.
    static bool FindIn(RECT r, out int sx, out int sy)
    {
        sx = sy = 0;
        r.Left = Math.Max(r.Left, 0);
        r.Top = Math.Max(r.Top, 0);
        r.Right = Math.Min(r.Right, GetSystemMetrics(0));
        r.Bottom = Math.Min(r.Bottom, GetSystemMetrics(1));
        int w = r.Right - r.Left, h = r.Bottom - r.Top;
        if (w < MarkerW + 8 || h < MarkerH + 8) return false;
        IntPtr screen = GetDC(IntPtr.Zero);
        using (Grab g = new Grab(w, h)) {
            g.From(screen, r.Left, r.Top);
            ReleaseDC(IntPtr.Zero, screen);
            for (int y = 0; y + MarkerH <= h; y++) {
                for (int x = 0; x + MarkerW <= w; x++) {
                    // Sync cells 1011: cheap test before a full decode.
                    if (Bit(g.Pixel(x + 2, y + 1)) != 1 || Bit(g.Pixel(x + 6, y + 1)) != 0) continue;
                    if (Decode(g, x, y) >= 0) {
                        // Step left and up to the strip's first pixel.
                        while (x > 0 && Decode(g, x - 1, y) >= 0) x--;
                        while (y > 0 && Decode(g, x, y - 1) >= 0) y--;
                        sx = r.Left + x; sy = r.Top + y;
                        return true;
                    }
                }
            }
        }
        return false;
    }

    static StreamWriter log;
    static Stopwatch clock;
    static volatile bool done;
    static volatile bool started;
    // Where the marker is, relative to where it was found: gfxbench's "SPOT dx dy"
    // before each trial type (full and anim put theirs in the screen's corner).
    static volatile int spotX, spotY;

    static void Write(string line)
    {
        lock (log) { log.WriteLine(line); }
    }

    static void SerialThread(object state)
    {
        int port = (int)state;
        TcpClient client = null;
        Stopwatch waited = Stopwatch.StartNew();
        while (client == null) {
            try { client = new TcpClient(); client.NoDelay = true; client.Connect("127.0.0.1", port); }
            catch (SocketException) {
                client = null;
                if (waited.ElapsedMilliseconds > 60000) { Write("# serial: no connection"); done = true; return; }
                Thread.Sleep(200);
            }
        }
        Stream s = client.GetStream();
        byte[] buf = new byte[4096];
        StringBuilder line = new StringBuilder();
        try {
            while (!done) {
                int n = s.Read(buf, 0, buf.Length);
                if (n <= 0) break;
                double t = clock.ElapsedTicks * 1000.0 / Stopwatch.Frequency;
                for (int i = 0; i < n; i++) {
                    char c = (char)buf[i];
                    if (c == '\n') {
                        string text = line.ToString().TrimEnd('\r');
                        line.Length = 0;
                        Write(string.Format("L,{0:F2},{1}", t, text));
                        if (text.StartsWith("GFXBENCH")) started = true;
                        if (text.StartsWith("SPOT ")) {
                            string[] parts = text.Split(' ');
                            int dx, dy;
                            if (parts.Length >= 3 && int.TryParse(parts[1], out dx) && int.TryParse(parts[2], out dy)) {
                                spotX = dx;
                                spotY = dy;
                            }
                        }
                        if (text == "DONE") done = true;
                    } else {
                        line.Append(c);
                    }
                }
            }
        } catch (IOException) {
        }
        done = true;
    }

    public static void Run(int pid, int serialPort, string outPath, int timeoutSeconds)
    {
        using (log = new StreamWriter(outPath, false, Encoding.ASCII)) {
            clock = Stopwatch.StartNew();
            // Wall-clock time (Unix milliseconds) at 0 on this file's clock, to line
            // events up with QEMU's own trace (-msg timestamp=on).
            Write(string.Format("# clock {0:F3}", (DateTime.UtcNow - new DateTime(1970, 1, 1, 0, 0, 0, DateTimeKind.Utc)).TotalMilliseconds));
            Thread serial = new Thread(SerialThread);
            serial.IsBackground = true;
            serial.Start(serialPort);

            IntPtr hwnd = IntPtr.Zero;
            while (hwnd == IntPtr.Zero && clock.Elapsed.TotalSeconds < 60) {
                try { hwnd = Process.GetProcessById(pid).MainWindowHandle; } catch (ArgumentException) { break; }
                if (hwnd == IntPtr.Zero) Thread.Sleep(200);
            }
            if (hwnd == IntPtr.Zero) { Write("# no QEMU window"); return; }
            // Placed (HWND_TOPMOST, SWP_NOSIZE | SWP_SHOWWINDOW) once gfxbench is up.

            while (!started && !done && clock.Elapsed.TotalSeconds < timeoutSeconds) Thread.Sleep(100);
            int mx = 0, my = 0;
            bool found = false;
            Stopwatch searching = Stopwatch.StartNew();
            IntPtr placed = IntPtr.Zero;
            while (!found && !done && searching.Elapsed.TotalSeconds < 20) {
                // GTK replaces its first window, so look the handle up again each time.
                try {
                    IntPtr current = Process.GetProcessById(pid).MainWindowHandle;
                    if (current != IntPtr.Zero) hwnd = current;
                } catch (ArgumentException) {
                }
                // Place each window once and let it redraw: GTK repaints itself
                // after SetWindowPos, and a capture right after reads it blank.
                if (hwnd != placed) {
                    SetWindowPos(hwnd, new IntPtr(-1), 40, 40, 0, 0, 0x0041);
                    placed = hwnd;
                    Thread.Sleep(1000);
                }
                found = Find(hwnd, out mx, out my);
                if (!found) {
                    RECT whole;
                    whole.Left = 0; whole.Top = 0; whole.Right = GetSystemMetrics(0); whole.Bottom = GetSystemMetrics(1);
                    found = FindIn(whole, out mx, out my);
                }
                if (!found) Thread.Sleep(250);
            }
            if (!found) { Write("# marker not found in the window"); return; }
            Write(string.Format("# marker at screen {0},{1}", mx, my));

            long captures = 0;
            long last = -1;
            Stopwatch span = Stopwatch.StartNew();
            IntPtr screen = GetDC(IntPtr.Zero);
            using (Grab g = new Grab(MarkerW, MarkerH)) {
                while (!done && clock.Elapsed.TotalSeconds < timeoutSeconds) {
                    g.From(screen, mx + spotX, my + spotY);
                    double t = clock.ElapsedTicks * 1000.0 / Stopwatch.Frequency;
                    captures++;
                    long bits = Decode(g, 0, 0);
                    if (bits >= 0 && bits != last) {
                        last = bits;
                        Write(string.Format("V,{0:F2},{1},{2}", t, (bits >> 24) & 15, (bits >> 8) & 0xFFFF));
                    }
                }
            }
            ReleaseDC(IntPtr.Zero, screen);
            Write(string.Format("# captures {0} in {1} ms ({2:F2} ms each)", captures, span.ElapsedMilliseconds,
                                span.ElapsedMilliseconds / (double)Math.Max(1, captures)));
        }
    }
}
