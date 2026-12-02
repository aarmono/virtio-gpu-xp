/*
 * ddtest.exe - exercise the DirectDraw path of the virtio-gpu XP driver.
 *
 * Locks the primary surface and writes a striped block straight into it, the
 * way a DirectDraw application would, then reports what happened. If the
 * block shows on the host, the framebuffer mapping and the lock/unlock flush
 * both work. Run inside the guest; results also go to C:\ddtest.log.
 *
 * "ddtest burst" instead locks and unlocks the whole primary a few thousand
 * times as fast as it can. Each unlock asks for a full-screen flush, which is
 * the quickest way to make requests arrive while one is still in flight; the
 * miniport's flush counters in the debug log then show requests above submits.
 *
 * "ddtest paths" draws GDI lines, curves and shapes on the screen, waits, then
 * makes the driver send the whole screen and waits again. A host screenshot
 * taken in each wait should be the same; a difference means the driver sent
 * too small a rectangle for one of the shapes.
 *
 * "ddtest bench [ms]" times three workloads (small text calls, an animation
 * blitted from memory, full-screen locks) with the miniport's flush hold-off
 * off and at ms (default 1), and reports how many flushes each one sent.
 */

#define INITGUID
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <ddraw.h>
#include <winioctl.h>
#include "viogpu_ioctl.h"

static FILE *g_log;

static void
Report(
    const char *format,
    ...
    )
{
    va_list args;

    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    if (g_log != NULL) {
        va_start(args, format);
        vfprintf(g_log, format, args);
        va_end(args);
        fflush(g_log);
    }
}

#define BURST_CYCLES 3000
#define PATHS_PAUSE_MS 12000

/*
 * Draw lines, curves and filled shapes on the screen with plain GDI: thin and
 * wide pens, dashes, sharp mitred corners. These reach the display driver as
 * path calls, whose dirty rectangles it has to work out for itself.
 */
static void
DrawPaths(
    void
    )
{
    static const POINT zigzag[] = { {440, 420}, {520, 330}, {540, 420}, {620, 330}, {640, 420} };
    static const POINT spike[] = { {700, 520}, {860, 400}, {705, 500} };
    static const POINT curve[] = { {440, 540}, {500, 440}, {580, 640}, {660, 540} };
    static const POINT star[] = { {780, 70}, {810, 200}, {700, 120}, {860, 120}, {750, 200} };
    HDC dc = GetDC(NULL);
    LOGBRUSH brush;
    HPEN pen;
    HGDIOBJ oldPen;
    HGDIOBJ oldBrush;

    brush.lbStyle = BS_SOLID;
    brush.lbHatch = 0;

    /* Thin outline, nothing inside. */
    pen = CreatePen(PS_SOLID, 0, RGB(255, 0, 0));
    oldPen = SelectObject(dc, pen);
    oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Ellipse(dc, 430, 70, 630, 220);
    MoveToEx(dc, 430, 230, NULL);
    LineTo(dc, 630, 300);
    PolyBezier(dc, curve, 4);
    SelectObject(dc, oldPen);
    DeleteObject(pen);

    /* Dotted thin pen. */
    pen = CreatePen(PS_DOT, 0, RGB(255, 255, 0));
    SelectObject(dc, pen);
    Polyline(dc, zigzag, 5);
    SelectObject(dc, oldPen);
    DeleteObject(pen);

    /* Fill only. */
    SelectObject(dc, GetStockObject(NULL_PEN));
    SelectObject(dc, GetStockObject(WHITE_BRUSH));
    SetPolyFillMode(dc, WINDING);
    Polygon(dc, star, 5);

    /* Wide pen and fill together. */
    pen = CreatePen(PS_SOLID, 9, RGB(0, 255, 0));
    SelectObject(dc, pen);
    SelectObject(dc, GetStockObject(GRAY_BRUSH));
    Ellipse(dc, 660, 230, 860, 360);
    RoundRect(dc, 890, 70, 990, 220, 40, 40);
    SelectObject(dc, oldPen);
    DeleteObject(pen);

    /* Wide pen with a mitred spike that reaches far past its end point. */
    brush.lbColor = RGB(0, 255, 255);
    pen = ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_JOIN_MITER | PS_ENDCAP_SQUARE, 15, &brush, 0, NULL);
    SetMiterLimit(dc, 20.0f, NULL);
    SelectObject(dc, pen);
    SelectObject(dc, GetStockObject(NULL_BRUSH));
    Polyline(dc, spike, 3);
    SelectObject(dc, oldPen);
    DeleteObject(pen);

    SelectObject(dc, oldBrush);
    ReleaseDC(NULL, dc);
}

/* ---- "ddtest bench": flush hold-off measurements ------------------------- */

#define BENCH_TEXT_CALLS    20000
#define BENCH_BLIT_FRAMES   600
#define BENCH_LOCK_CYCLES   600

/* Read the miniport's flush counters, setting the hold-off unless it is KEEP. */
static BOOL
FlushControl(
    ULONG holdOffMs,
    ULONG note,
    VIOGPU_FLUSH_STATS *stats
    )
{
    VIOGPU_FLUSH_CONTROL control;
    HDC dc = GetDC(NULL);
    int result;

    control.HoldOffMs = holdOffMs;
    control.Note = note;
    result = ExtEscape(dc, VIOGPU_ESCAPE_FLUSH_CONTROL, sizeof(control), (LPCSTR)&control,
                       sizeof(*stats), (LPSTR)stats);
    ReleaseDC(NULL, dc);
    return result > 0;
}

/* Many small GDI calls, as a console or a document being typed and scrolled makes. */
static void
BenchText(
    void
    )
{
    HDC dc = GetDC(NULL);
    char text[32];
    int i;

    SetBkMode(dc, OPAQUE);
    for (i = 0; i < BENCH_TEXT_CALLS; i++) {
        int row = i % 30;
        int column = (i / 30) % 4;

        SetTextColor(dc, RGB(i & 255, (i >> 3) & 255, 255 - (i & 255)));
        wsprintfA(text, "line %06d", i);
        TextOutA(dc, 40 + column * 150, 60 + row * 16, text, lstrlenA(text));
    }
    GdiFlush();
    ReleaseDC(NULL, dc);
}

/* An animation: 320x240 frames blitted from memory as fast as they will go. */
static void
BenchBlit(
    void
    )
{
    HDC dc = GetDC(NULL);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bitmap = CreateCompatibleBitmap(dc, 320, 240);
    HGDIOBJ old = SelectObject(mem, bitmap);
    RECT bar;
    int i;

    for (i = 0; i < BENCH_BLIT_FRAMES; i++) {
        PatBlt(mem, 0, 0, 320, 240, (i & 1) ? WHITENESS : BLACKNESS);
        bar.left = i % 300;
        bar.top = 0;
        bar.right = bar.left + 20;
        bar.bottom = 240;
        FillRect(mem, &bar, (HBRUSH)GetStockObject(GRAY_BRUSH));
        BitBlt(dc, 660, 60, 320, 240, mem, 0, 0, SRCCOPY);
    }
    GdiFlush();
    SelectObject(mem, old);
    DeleteObject(bitmap);
    DeleteDC(mem);
    ReleaseDC(NULL, dc);
}

/* Full-screen DirectDraw lock and unlock cycles: the largest flushes there are. */
static void
BenchLock(
    LPDIRECTDRAWSURFACE7 primary
    )
{
    DDSURFACEDESC2 desc;
    int i;

    for (i = 0; i < BENCH_LOCK_CYCLES; i++) {
        ZeroMemory(&desc, sizeof(desc));
        desc.dwSize = sizeof(desc);
        if (FAILED(IDirectDrawSurface7_Lock(primary, NULL, &desc,
                                            DDLOCK_WAIT | DDLOCK_SURFACEMEMORYPTR, NULL))) {
            return;
        }
        IDirectDrawSurface7_Unlock(primary, NULL);
    }
}

/*
 * Run each workload with the hold-off off and on, twice over, and report the
 * time and what the miniport sent. The same figures go to the driver's debug
 * log, whose note is 100 x workload + hold-off before a run and the elapsed
 * milliseconds after it.
 */
static int
Bench(
    LPDIRECTDRAWSURFACE7 primary,
    ULONG holdOffOn
    )
{
    static const char *const names[] = { "text", "blit", "lock" };
    VIOGPU_FLUSH_STATS original;
    VIOGPU_FLUSH_STATS before;
    VIOGPU_FLUSH_STATS after;
    DWORD started;
    DWORD elapsed;
    int pass;
    int workload;
    int setting;

    if (!FlushControl(VIOGPU_HOLDOFF_KEEP, 0, &original)) {
        Report("bench: the driver does not support the flush control escape\n");
        return 1;
    }
    Report("bench: hold-off was %lu ms; comparing 0 with %lu\n", original.HoldOffMs, holdOffOn);
    Report("workload hold-off     ms requests  submits    rects   timer\n");

    for (pass = 0; pass < 2; pass++) {
        for (workload = 0; workload < 3; workload++) {
            for (setting = 0; setting < 2; setting++) {
                ULONG holdOff = setting ? holdOffOn : 0;

                Sleep(500);
                FlushControl(holdOff, 100 * (workload + 1) + holdOff, &before);
                started = GetTickCount();
                switch (workload) {
                case 0:  BenchText(); break;
                case 1:  BenchBlit(); break;
                default: BenchLock(primary); break;
                }
                elapsed = GetTickCount() - started;
                FlushControl(VIOGPU_HOLDOFF_KEEP, elapsed, &after);
                Report("%-8s %8lu %6lu %8lu %8lu %8lu %7lu\n", names[workload], holdOff, elapsed,
                       after.Requests - before.Requests, after.Submits - before.Submits,
                       after.Rects - before.Rects, after.TimerFires - before.TimerFires);
            }
        }
    }

    FlushControl(original.HoldOffMs, 0, &after);
    Report("bench: done, hold-off back to %lu ms\n", after.HoldOffMs);
    return 0;
}

int __cdecl
main(
    int argc,
    char **argv
    )
{
    BOOL bench = argc > 1 && lstrcmpiA(argv[1], "bench") == 0;
    BOOL burst = argc > 1 && lstrcmpiA(argv[1], "burst") == 0;
    BOOL paths = argc > 1 && lstrcmpiA(argv[1], "paths") == 0;
    DWORD started;
    int cycle;
    LPDIRECTDRAW7 dd = NULL;
    LPDIRECTDRAWSURFACE7 primary = NULL;
    DDSURFACEDESC2 desc;
    DDCAPS halCaps;
    DDCAPS helCaps;
    RECT block = { 100, 100, 420, 300 };
    HRESULT hr;
    int x;
    int y;

    g_log = fopen("C:\\ddtest.log", "w");

    hr = DirectDrawCreateEx(NULL, (void **)&dd, &IID_IDirectDraw7, NULL);
    if (FAILED(hr)) {
        Report("DirectDrawCreateEx failed: 0x%08lx\n", hr);
        return 1;
    }

    ZeroMemory(&halCaps, sizeof(halCaps));
    halCaps.dwSize = sizeof(halCaps);
    ZeroMemory(&helCaps, sizeof(helCaps));
    helCaps.dwSize = sizeof(helCaps);
    hr = IDirectDraw7_GetCaps(dd, &halCaps, &helCaps);
    Report("GetCaps: 0x%08lx, driver caps 0x%08lx%s, video memory %lu\n", hr, halCaps.dwCaps,
           (halCaps.dwCaps & DDCAPS_NOHARDWARE) ? " (NOHARDWARE)" : "", halCaps.dwVidMemTotal);

    hr = IDirectDraw7_SetCooperativeLevel(dd, NULL, DDSCL_NORMAL);
    if (FAILED(hr)) {
        Report("SetCooperativeLevel failed: 0x%08lx\n", hr);
        return 1;
    }

    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS;
    desc.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE;
    hr = IDirectDraw7_CreateSurface(dd, &desc, &primary, NULL);
    if (FAILED(hr)) {
        Report("CreateSurface(primary) failed: 0x%08lx\n", hr);
        return 1;
    }

    if (bench) {
        int result = Bench(primary, argc > 2 ? (ULONG)atoi(argv[2]) : 1);

        Sleep(60000);       /* keep the console up for a screenshot */
        IDirectDrawSurface7_Release(primary);
        IDirectDraw7_Release(dd);
        if (g_log != NULL) {
            fclose(g_log);
        }
        return result;
    }

    if (paths) {
        DrawPaths();
        Report("paths: drawn; take the first screenshot\n");
        Sleep(PATHS_PAUSE_MS);

        /* A full-screen lock and unlock makes the driver send everything. */
        ZeroMemory(&desc, sizeof(desc));
        desc.dwSize = sizeof(desc);
        hr = IDirectDrawSurface7_Lock(primary, NULL, &desc, DDLOCK_WAIT | DDLOCK_SURFACEMEMORYPTR, NULL);
        if (FAILED(hr)) {
            Report("paths: Lock failed: 0x%08lx\n", hr);
            return 1;
        }
        IDirectDrawSurface7_Unlock(primary, NULL);
        Report("paths: whole screen sent; take the second screenshot\n");
        Sleep(PATHS_PAUSE_MS);

        IDirectDrawSurface7_Release(primary);
        IDirectDraw7_Release(dd);
        if (g_log != NULL) {
            fclose(g_log);
        }
        return 0;
    }

    if (burst) {
        started = GetTickCount();
        for (cycle = 0; cycle < BURST_CYCLES; cycle++) {
            ZeroMemory(&desc, sizeof(desc));
            desc.dwSize = sizeof(desc);
            hr = IDirectDrawSurface7_Lock(primary, NULL, &desc, DDLOCK_WAIT | DDLOCK_SURFACEMEMORYPTR, NULL);
            if (FAILED(hr)) {
                Report("burst: Lock %d failed: 0x%08lx\n", cycle, hr);
                return 1;
            }
            IDirectDrawSurface7_Unlock(primary, NULL);
        }
        Report("burst: %d full-screen lock/unlock cycles in %lu ms\n",
               BURST_CYCLES, GetTickCount() - started);
        IDirectDrawSurface7_Release(primary);
        IDirectDraw7_Release(dd);
        if (g_log != NULL) {
            fclose(g_log);
        }
        return 0;
    }

    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    hr = IDirectDrawSurface7_Lock(primary, &block, &desc, DDLOCK_WAIT | DDLOCK_SURFACEMEMORYPTR, NULL);
    if (FAILED(hr)) {
        Report("Lock failed: 0x%08lx\n", hr);
        return 1;
    }
    Report("Lock: surface %lux%lu, %lu bpp, pitch %ld, pointer %p, caps 0x%08lx\n",
           desc.dwWidth, desc.dwHeight, desc.ddpfPixelFormat.dwRGBBitCount, desc.lPitch,
           desc.lpSurface, desc.ddsCaps.dwCaps);

    if (desc.ddpfPixelFormat.dwRGBBitCount == 32) {
        /* Red, green and blue stripes 20 pixels wide. */
        for (y = 0; y < block.bottom - block.top; y++) {
            DWORD *row = (DWORD *)((BYTE *)desc.lpSurface + y * desc.lPitch);

            for (x = 0; x < block.right - block.left; x++) {
                switch ((x / 20) % 3) {
                case 0:  row[x] = 0x00FF0000; break;
                case 1:  row[x] = 0x0000FF00; break;
                default: row[x] = 0x000000FF; break;
                }
            }
        }
    }

    hr = IDirectDrawSurface7_Unlock(primary, &block);
    Report("Unlock: 0x%08lx\n", hr);

    Report("done; the striped block stays until something repaints it\n");
    Sleep(4000);

    IDirectDrawSurface7_Release(primary);
    IDirectDraw7_Release(dd);
    if (g_log != NULL) {
        fclose(g_log);
    }
    return 0;
}
