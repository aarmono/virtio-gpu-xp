// A minimal VNC client that watches the marker tools\gfxbench draws and logs
// each new frame number the host's display receives. scripts\bench.ps1 starts
// it alongside QEMU's VNC server.
//
// Output: one CSV line per new marker, "ms,id,counter", where ms counts from
// the connection. Lines starting with '#' are notes. The client exits when
// QEMU closes the connection.
//
// It asks for raw 32bpp pixels only, keeps just the marker's 128x8 pixels,
// and decodes them after each complete update. A strip that is not all clean
// black and white, or fails the check byte, is a torn read and is dropped.
// Written for the C# 5 compiler that Windows PowerShell 5.1's Add-Type uses.

using System;
using System.Diagnostics;
using System.IO;
using System.Net.Sockets;
using System.Text;
using System.Threading;

public static class VncMarker
{
    const int MarkerX = 16, MarkerY = 12, Cells = 32, CellW = 4;
    const int MarkerW = Cells * CellW, MarkerH = 8;

    static void ReadExact(Stream s, byte[] buf, int count)
    {
        int done = 0;
        while (done < count) {
            int n = s.Read(buf, done, count - done);
            if (n <= 0) throw new EndOfStreamException();
            done += n;
        }
    }

    static byte[] Read(Stream s, int count)
    {
        byte[] buf = new byte[count];
        ReadExact(s, buf, count);
        return buf;
    }

    static int U16(byte[] b, int o) { return (b[o] << 8) | b[o + 1]; }
    static int S32(byte[] b, int o) { return (b[o] << 24) | (b[o + 1] << 16) | (b[o + 2] << 8) | b[o + 3]; }

    static void Put16(byte[] b, int o, int v) { b[o] = (byte)(v >> 8); b[o + 1] = (byte)v; }
    static void Put32(byte[] b, int o, int v) { b[o] = (byte)(v >> 24); b[o + 1] = (byte)(v >> 16); b[o + 2] = (byte)(v >> 8); b[o + 3] = (byte)v; }

    static void RequestUpdate(Stream s, bool incremental, int w, int h)
    {
        byte[] m = new byte[10];
        m[0] = 3;
        m[1] = (byte)(incremental ? 1 : 0);
        Put16(m, 6, w);
        Put16(m, 8, h);
        s.Write(m, 0, m.Length);
        s.Flush();
    }

    // Returns -1 for a pixel that is neither clearly black nor clearly white.
    static int Bit(uint pixel)
    {
        int r = (int)((pixel >> 16) & 255), g = (int)((pixel >> 8) & 255), b = (int)(pixel & 255);
        if (r > 192 && g > 192 && b > 192) return 1;
        if (r < 64 && g < 64 && b < 64) return 0;
        return -1;
    }

    // The marker's 32 bits, or -1 if it does not decode.
    static long Decode(uint[] marker)
    {
        uint bits = 0;
        for (int cell = 0; cell < Cells; cell++) {
            int x = cell * CellW + CellW / 2;
            int top = Bit(marker[1 * MarkerW + x]);
            int bottom = Bit(marker[6 * MarkerW + x]);
            if (top < 0 || top != bottom) return -1;
            bits = (bits << 1) | (uint)top;
        }
        if ((bits >> 28) != 0xB) return -1;
        uint id = (bits >> 24) & 15, counter = (bits >> 8) & 0xFFFF, check = bits & 0xFF;
        if ((((counter & 0xFF) ^ (counter >> 8) ^ (id * 17) ^ 0xA5) & 0xFF) != check) return -1;
        return bits;
    }

    static Stream Connect(string host, int port, int timeoutMs)
    {
        Stopwatch waited = Stopwatch.StartNew();
        while (true) {
            try {
                TcpClient client = new TcpClient();
                client.NoDelay = true;
                client.ReceiveBufferSize = 4 << 20;
                client.Connect(host, port);
                return new BufferedStream(client.GetStream(), 1 << 20);
            } catch (SocketException) {
                if (waited.ElapsedMilliseconds > timeoutMs) throw;
                Thread.Sleep(500);
            }
        }
    }

    public static void Run(string host, int port, string outPath)
    {
        using (StreamWriter log = new StreamWriter(outPath, false, Encoding.ASCII)) {
            try {
                Watch(host, port, log);
            } catch (EndOfStreamException) {
                log.WriteLine("# connection closed");
            } catch (IOException e) {
                log.WriteLine("# connection ended: " + e.Message);
            }
        }
    }

    static void Watch(string host, int port, StreamWriter log)
    {
        Stream s = Connect(host, port, 60000);
        Stopwatch clock = Stopwatch.StartNew();

        // Handshake: RFB 3.8, no authentication, shared session.
        string version = Encoding.ASCII.GetString(Read(s, 12));
        if (!version.StartsWith("RFB ")) throw new IOException("not a VNC server: " + version);
        byte[] reply = Encoding.ASCII.GetBytes("RFB 003.008\n");
        s.Write(reply, 0, reply.Length);
        s.Flush();
        int types = Read(s, 1)[0];
        if (types == 0) throw new IOException("server refused the connection");
        byte[] offered = Read(s, types);
        if (Array.IndexOf(offered, (byte)1) < 0) throw new IOException("server needs authentication");
        s.WriteByte(1);
        s.Flush();
        if (S32(Read(s, 4), 0) != 0) throw new IOException("security handshake failed");
        s.WriteByte(1);
        s.Flush();

        byte[] init = Read(s, 24);
        int width = U16(init, 0), height = U16(init, 2);
        Read(s, S32(init, 20));

        // 32bpp little-endian xRGB, then raw pixels plus desktop-size changes.
        byte[] format = new byte[20];
        format[0] = 0;
        format[4] = 32; format[5] = 24; format[6] = 0; format[7] = 1;
        Put16(format, 8, 255); Put16(format, 10, 255); Put16(format, 12, 255);
        format[14] = 16; format[15] = 8; format[16] = 0;
        s.Write(format, 0, format.Length);
        byte[] encodings = new byte[12];
        encodings[0] = 2;
        Put16(encodings, 2, 2);
        Put32(encodings, 4, 0);
        Put32(encodings, 8, -223);
        s.Write(encodings, 0, encodings.Length);
        RequestUpdate(s, false, width, height);

        log.WriteLine("# connected {0}x{1}", width, height);
        log.Flush();

        uint[] marker = new uint[MarkerW * MarkerH];
        byte[] row = new byte[0];
        long last = -1;
        long updates = 0;

        while (true) {
            int type = s.ReadByte();
            if (type < 0) throw new EndOfStreamException();
            if (type == 0) {
                byte[] head = Read(s, 3);
                int rects = U16(head, 1);
                for (int r = 0; r < rects; r++) {
                    byte[] rect = Read(s, 12);
                    int x = U16(rect, 0), y = U16(rect, 2), w = U16(rect, 4), h = U16(rect, 6);
                    int encoding = S32(rect, 8);
                    if (encoding == -223) {
                        width = w;
                        height = h;
                        log.WriteLine("# {0},resize,{1}x{2}", clock.ElapsedMilliseconds, w, h);
                        continue;
                    }
                    if (encoding != 0) throw new IOException("unexpected encoding " + encoding);
                    if (row.Length < w * 4) row = new byte[w * 4];
                    for (int line = 0; line < h; line++) {
                        ReadExact(s, row, w * 4);
                        int my = y + line - MarkerY;
                        if (my < 0 || my >= MarkerH) continue;
                        int from = Math.Max(x, MarkerX), to = Math.Min(x + w, MarkerX + MarkerW);
                        for (int px = from; px < to; px++) {
                            marker[my * MarkerW + px - MarkerX] = BitConverter.ToUInt32(row, (px - x) * 4);
                        }
                    }
                }
                updates++;
                long bits = Decode(marker);
                if (bits >= 0 && bits != last) {
                    last = bits;
                    log.WriteLine("{0},{1},{2}", clock.ElapsedMilliseconds, (bits >> 24) & 15, (bits >> 8) & 0xFFFF);
                }
                RequestUpdate(s, true, width, height);
            } else if (type == 1) {
                byte[] head = Read(s, 5);
                Read(s, U16(head, 3) * 6);
            } else if (type == 2) {
                // bell
            } else if (type == 3) {
                byte[] head = Read(s, 7);
                Read(s, S32(head, 3));
            } else {
                throw new IOException("unexpected server message " + type);
            }
            if ((updates & 63) == 0) log.Flush();
        }
    }
}
