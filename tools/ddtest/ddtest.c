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
 *
 * "ddtest calls [count]" times small calls to see where a GDI call's time
 * goes: an escape the display driver answers, one that reaches the miniport,
 * a 1x1 PatBlt into memory and one on the screen, at the default clock tick
 * and at 1 ms.
 *
 * "ddtest ioctl [count]" splits an escape that reaches the miniport into
 * stages by the time stamp counter (user mode, display driver, videoprt,
 * HwStartIO and back), then times single operations inside HwStartIO: an
 * IRQL change, an interrupt sync, the performance counter, an MMIO read and
 * a port read, each of which may exit to the hypervisor or to QEMU.
 *
 * "ddtest pointer [count]" times SetCursorPos and SetCursor, which reach the
 * driver's DrvMovePointer and DrvSetPointerShape, with the pointer shown and
 * hidden and moves sent through the shared gate or the IOCTL, next to an
 * escape that reaches the miniport. Then it moves the pointer while the host
 * is busy with full-screen updates; QEMU's cursor trace must still end each
 * burst at the position reported.
 *
 * "ddtest stress [rounds]" tries to strand a rectangle in the shared flush
 * slots: random drawing, slots toggled, mode sets and clock changes, each
 * round ending in a grid that scripts\stress.ps1 checks in QEMU's screenshot.
 *
 * "ddtest frames" measures DirectDraw frame rates (DESIGN.md 12.9 step 1):
 * blits to the primary (copy, stretch, source colour key, colour fill) and
 * video playback from YUY2 frames. It reports where DirectDraw put each
 * surface and which path the video took, so runs before and after a driver
 * change can be compared. "ddtest frames app" converts the video in the
 * application even when the driver offers YUY2 surfaces.
 *
 * "ddtest yuv" checks the driver's YUY2, UYVY and YV12 surfaces pixel by
 * pixel: 1:1, shrunk and stretched blits to the primary, a partial lock and
 * a YUV to YUV copy. It then times whole-frame conversions.
 *
 * "ddtest simd [repeat]" checks the driver's SSE2 routines (DESIGN.md 12.12)
 * with them forced on for every size, keyed blits and YUV conversions at odd
 * positions and widths, then times each against the scalar routine in the
 * same boot, switching between them with an escape. repeat multiplies the
 * timed frame counts, which are sized for TCG.
 *
 * "ddtest overlay" shows YUY2, UYVY and YV12 overlays with a destination
 * colour key and checks, pixel by pixel, the composite region the host reads
 * while one is shown (DESIGN.md 12.6), then times frames through an overlay.
 *
 * "ddtest flip" takes the screen in exclusive mode and flips a primary
 * chain, checking that the host reads the front buffer after each flip,
 * that vertical-sync flips are paced by the faked blank, and the timing
 * calls; then it flips YUY2, UYVY and YV12 overlay chains and checks the
 * composite region after each flip (DESIGN.md 12.7).
 *
 * "ddtest source" shows a screen-sized video-memory surface by moving the
 * miniport's transfer source to it, then moves it back (DESIGN.md 12.4).
 */

#define INITGUID
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    control.BurstMaxMs = VIOGPU_HOLDOFF_KEEP;
    control.Shared = VIOGPU_HOLDOFF_KEEP;
    control.SharedCursor = VIOGPU_HOLDOFF_KEEP;
    result = ExtEscape(dc, VIOGPU_ESCAPE_FLUSH_CONTROL, sizeof(control), (LPCSTR)&control,
                       sizeof(*stats), (LPSTR)stats);
    ReleaseDC(NULL, dc);
    return result > 0;
}

/*
 * For the modes that change the driver's settings or run its probe: TRUE,
 * with a note on how to allow it, if this build refuses them (viogpu_ioctl.h,
 * VIOGPU_TUNING_VALUE). A driver without the escape is left to the mode.
 */
static BOOL
TuningRefused(
    void
    )
{
    VIOGPU_FLUSH_STATS stats;

    if (!FlushControl(VIOGPU_HOLDOFF_KEEP, 0, &stats) || stats.Tuning) {
        return FALSE;
    }
    Report("This mode changes the driver's settings. A free build allows that only with\n"
           "  reg add HKLM\\SYSTEM\\CurrentControlSet\\Services\\viogpu\\Parameters "
           "/v AllowTuning /t REG_DWORD /d 1 /f\n"
           "and a reboot (DESIGN.md section 6.3).\n");
    return TRUE;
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

/* ---- "ddtest calls": where a small GDI call's time goes ------------------ */

/* As FlushControl, also setting the burst cap and the shared slots unless they are KEEP. */
static BOOL
FlushControlBurst(
    ULONG holdOffMs,
    ULONG burstMaxMs,
    ULONG shared,
    VIOGPU_FLUSH_STATS *stats
    )
{
    VIOGPU_FLUSH_CONTROL control;
    HDC dc = GetDC(NULL);
    int result;

    control.HoldOffMs = holdOffMs;
    control.Note = 0;
    control.BurstMaxMs = burstMaxMs;
    control.Shared = shared;
    control.SharedCursor = VIOGPU_HOLDOFF_KEEP;
    result = ExtEscape(dc, VIOGPU_ESCAPE_FLUSH_CONTROL, sizeof(control), (LPCSTR)&control,
                       sizeof(*stats), (LPSTR)stats);
    ReleaseDC(NULL, dc);
    return result > 0;
}

enum { CALLS_QUERY, CALLS_IOCTL, CALLS_MEM, CALLS_SCREEN, CALLS_KINDS };

/* Make count calls of one kind and return the microseconds per call. */
static double
TimeCalls(
    int kind,
    HDC screen,
    HDC mem,
    DWORD count
    )
{
    LARGE_INTEGER frequency;
    LARGE_INTEGER t0;
    LARGE_INTEGER t1;
    ULONG escape = VIOGPU_ESCAPE_FLUSH_CONTROL;
    VIOGPU_FLUSH_CONTROL control;
    VIOGPU_FLUSH_STATS stats;
    DWORD i;

    control.HoldOffMs = VIOGPU_HOLDOFF_KEEP;
    control.Note = 0;
    control.BurstMaxMs = VIOGPU_HOLDOFF_KEEP;
    control.Shared = VIOGPU_HOLDOFF_KEEP;
    control.SharedCursor = VIOGPU_HOLDOFF_KEEP;

    GdiFlush();
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&t0);
    for (i = 0; i < count; i++) {
        switch (kind) {
        case CALLS_QUERY:
            ExtEscape(screen, QUERYESCSUPPORT, sizeof(escape), (LPCSTR)&escape, 0, NULL);
            break;
        case CALLS_IOCTL:
            ExtEscape(screen, VIOGPU_ESCAPE_FLUSH_CONTROL, sizeof(control), (LPCSTR)&control,
                      sizeof(stats), (LPSTR)&stats);
            break;
        case CALLS_MEM:
            PatBlt(mem, (int)(i % 64), 0, 1, 1, (i & 1) ? WHITENESS : BLACKNESS);
            break;
        default:
            PatBlt(screen, 40 + (int)(i % 64), 60, 1, 1, (i & 1) ? WHITENESS : BLACKNESS);
            break;
        }
    }
    GdiFlush();
    QueryPerformanceCounter(&t1);
    return (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)frequency.QuadPart / (double)count;
}

/*
 * Time four kinds of call, each count times: an escape the display driver
 * answers itself (QUERYESCSUPPORT), an escape that goes on to the miniport
 * through EngDeviceIoControl (flush control, read only), a 1x1 PatBlt into a
 * memory bitmap (GDI alone), and a 1x1 PatBlt on the screen (GDI, the hook
 * and a flush, through a shared slot or an IOCTL). The screen PatBlt runs at
 * the driver's settings, at a 100 ms hold-off, which leaves almost no
 * batches (the difference is the round trips' share), and with the shared
 * slots off, so that every flush is an IOCTL. All at the default clock tick
 * and again at 1 ms.
 */
static int
Calls(
    DWORD count
    )
{
    static const char *const names[CALLS_KINDS] = { "escape-query", "escape-ioctl", "patblt-mem", "patblt-screen" };
    HDC screen = GetDC(NULL);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateCompatibleBitmap(screen, 64, 64);
    HGDIOBJ old = SelectObject(mem, bitmap);
    VIOGPU_FLUSH_STATS original;
    VIOGPU_FLUSH_STATS before;
    VIOGPU_FLUSH_STATS after;
    int tick;
    int kind;
    int variant;

    if (!FlushControlBurst(VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, &original)) {
        Report("calls: the driver does not support the flush control escape\n");
        return 1;
    }
    Report("calls: %lu calls each, hold-off %lu ms, burst cap %lu ms, shared slots %s\n", count,
           original.HoldOffMs, original.BurstMaxMs, original.Shared ? "on" : "off");
    Report("tick kind           hold-off shared  us/call requests   shared  submits\n");

    for (tick = 0; tick < 2; tick++) {
        if (tick) {
            timeBeginPeriod(1);
        }
        Sleep(500);
        for (kind = 0; kind < CALLS_KINDS; kind++) {
            for (variant = 0; variant < (kind == CALLS_SCREEN ? 3 : 1); variant++) {
                ULONG holdOff = variant == 1 ? 100 : original.HoldOffMs;
                ULONG burst = variant == 1 ? 100 : original.BurstMaxMs;
                ULONG shared = variant == 2 ? 0 : original.Shared;
                double us;

                FlushControlBurst(holdOff, burst, shared, &before);
                us = TimeCalls(kind, screen, mem, count);
                FlushControlBurst(original.HoldOffMs, original.BurstMaxMs, original.Shared, &after);
                Report("%-4s %-14s %8lu %6s %8.1f %8lu %8lu %8lu\n", tick ? "1ms" : "def", names[kind],
                       holdOff, shared ? "on" : "off", us, after.Requests - before.Requests,
                       after.SharedRequests - before.SharedRequests, after.Submits - before.Submits);
                Sleep(300);
            }
        }
        if (tick) {
            timeEndPeriod(1);
        }
    }

    SelectObject(mem, old);
    DeleteObject(bitmap);
    DeleteDC(mem);
    ReleaseDC(NULL, screen);
    Report("calls: done\n");
    return 0;
}

/* ---- "ddtest ioctl": where an escape that reaches the miniport spends its time ---- */

static int __cdecl
CompareDouble(
    const void *a,
    const void *b
    )
{
    double x = *(const double *)a;
    double y = *(const double *)b;

    return x < y ? -1 : x > y ? 1 : 0;
}

/* Sort the values and report the minimum, median, 90th percentile and mean. */
static void
ReportSpread(
    const char *name,
    double *values,
    DWORD count
    )
{
    double sum = 0;
    DWORD i;

    for (i = 0; i < count; i++) {
        sum += values[i];
    }
    qsort(values, count, sizeof(*values), CompareDouble);
    Report("%-38s %9.2f %9.2f %9.2f %9.2f\n", name, values[0], values[count / 2],
           values[count * 9 / 10], sum / (double)count);
}

static BOOL
ProbeCall(
    HDC dc,
    ULONG test,
    ULONG count,
    VIOGPU_PROBE *probe,
    ULONGLONG *before,
    ULONGLONG *after
    )
{
    int result;

    ZeroMemory(probe, sizeof(*probe));
    probe->Test = test;
    probe->Count = count;
    *before = __rdtsc();
    result = ExtEscape(dc, VIOGPU_ESCAPE_PROBE, sizeof(*probe), (LPCSTR)probe, sizeof(*probe), (LPSTR)probe);
    *after = __rdtsc();
    return result > 0;
}

#define IOCTL_STAGES 7

/*
 * Time count escapes that reach the miniport and split each one into
 * stages by the time stamp counter readings along the way, at the default
 * clock tick and at 1 ms. Then time single operations inside HwStartIO,
 * each repeated in a loop: what an IRQL change, an interrupt sync, the
 * performance counter and an exit to QEMU cost in this VM.
 */
static int
IoctlTiming(
    DWORD count
    )
{
    static const char *const stages[IOCTL_STAGES] = {
        "user mode to DrvEscape",
        "DrvEscape to EngDeviceIoControl",
        "EngDeviceIoControl to HwStartIO",
        "in HwStartIO",
        "HwStartIO back to the display driver",
        "display driver back to user mode",
        "whole call",
    };
    static const struct {
        ULONG Test;
        ULONG Count;
        const char *Name;
    } ops[] = {
        { VIOGPU_PROBE_NONE, 1, "nothing (one loop pass)" },
        { VIOGPU_PROBE_TSC, 10000, "rdtsc" },
        { VIOGPU_PROBE_IRQL, 10000, "VideoPortGetCurrentIrql" },
        { VIOGPU_PROBE_SPINLOCK, 2000, "spin lock take and drop" },
        { VIOGPU_PROBE_SYNC, 1000, "VideoPortSynchronizeExecution" },
        { VIOGPU_PROBE_QPC, 1000, "VideoPortQueryPerformanceCounter" },
        { VIOGPU_PROBE_MMIO, 1000, "MMIO read (virtio status)" },
        { VIOGPU_PROBE_PORT, 1000, "port read (VGA 0x3CC)" },
    };
    const DWORD opCalls = 20;
    HDC dc = GetDC(NULL);
    ULONG escape = VIOGPU_ESCAPE_PROBE;
    VIOGPU_PROBE probe;
    LARGE_INTEGER frequency;
    LARGE_INTEGER q0;
    LARGE_INTEGER q1;
    ULONGLONG t0;
    ULONGLONG t1;
    double perUs;
    double *values[IOCTL_STAGES];
    double *opValues;
    int tick;
    int stage;
    int op;
    DWORD i;

    if (ExtEscape(dc, QUERYESCSUPPORT, sizeof(escape), (LPCSTR)&escape, 0, NULL) <= 0) {
        Report("ioctl: the driver does not support the probe escape\n");
        ReleaseDC(NULL, dc);
        return 1;
    }
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&q0);
    t0 = __rdtsc();
    Sleep(1000);
    QueryPerformanceCounter(&q1);
    t1 = __rdtsc();
    perUs = (double)(t1 - t0) / ((double)(q1.QuadPart - q0.QuadPart) * 1e6 / (double)frequency.QuadPart);

    for (stage = 0; stage < IOCTL_STAGES; stage++) {
        values[stage] = malloc(count * sizeof(double));
    }
    opValues = malloc(opCalls * sizeof(double));
    if (opValues == NULL || values[IOCTL_STAGES - 1] == NULL) {
        Report("ioctl: out of memory\n");
        return 1;
    }

    ProbeCall(dc, VIOGPU_PROBE_NONE, 0, &probe, &t0, &t1);
    Report("ioctl: %lu calls, TSC %.1f ticks a microsecond, HwStartIO at IRQL %lu\n",
           count, perUs, probe.Irql);

    for (tick = 0; tick < 2; tick++) {
        if (tick) {
            timeBeginPeriod(1);
        }
        Sleep(300);
        Report("%s tick, microseconds       %9s %9s %9s %9s\n", tick ? "1 ms   " : "default",
               "min", "median", "p90", "mean");
        for (i = 0; i < count; i++) {
            if (!ProbeCall(dc, VIOGPU_PROBE_NONE, 0, &probe, &t0, &t1)) {
                Report("ioctl: the probe escape failed\n");
                return 1;
            }
            values[0][i] = (double)(LONGLONG)(probe.Escape - t0) / perUs;
            values[1][i] = (double)(LONGLONG)(probe.Call - probe.Escape) / perUs;
            values[2][i] = (double)(LONGLONG)(probe.Enter - probe.Call) / perUs;
            values[3][i] = (double)(LONGLONG)(probe.Leave - probe.Enter) / perUs;
            values[4][i] = (double)(LONGLONG)(probe.Return - probe.Leave) / perUs;
            values[5][i] = (double)(LONGLONG)(t1 - probe.Return) / perUs;
            values[6][i] = (double)(LONGLONG)(t1 - t0) / perUs;
        }
        for (stage = 0; stage < IOCTL_STAGES; stage++) {
            ReportSpread(stages[stage], values[stage], count);
        }
        if (tick) {
            timeEndPeriod(1);
        }
    }

    Report("in HwStartIO, microseconds each       %9s %9s %9s %9s\n", "min", "median", "p90", "mean");
    for (op = 0; op < sizeof(ops) / sizeof(ops[0]); op++) {
        char name[64];

        for (i = 0; i < opCalls; i++) {
            ProbeCall(dc, ops[op].Test, ops[op].Count, &probe, &t0, &t1);
            opValues[i] = (double)(LONGLONG)(probe.Leave - probe.Enter) / perUs / (double)ops[op].Count;
        }
        _snprintf(name, sizeof(name) - 1, "%s x%lu", ops[op].Name, ops[op].Count);
        name[sizeof(name) - 1] = '\0';
        ReportSpread(name, opValues, opCalls);
    }

    for (stage = 0; stage < IOCTL_STAGES; stage++) {
        free(values[stage]);
    }
    free(opValues);
    ReleaseDC(NULL, dc);
    Report("ioctl: done\n");
    return 0;
}

/* ---- "ddtest pointer": what a pointer move and a shape change cost -------- */

static LRESULT CALLBACK
PointerWindowProc(
    HWND window,
    UINT message,
    WPARAM wParam,
    LPARAM lParam
    )
{
    /* The test sets the shape itself; DefWindowProc would put the arrow back. */
    if (message == WM_SETCURSOR) {
        return TRUE;
    }
    return DefWindowProcA(window, message, wParam, lParam);
}

static void
PointerPump(
    void
    )
{
    MSG msg;

    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        DispatchMessageA(&msg);
    }
}

/* Read the counters; set whether the display driver sends moves itself unless KEEP. */
static BOOL
CursorControl(
    ULONG sharedCursor,
    VIOGPU_FLUSH_STATS *stats
    )
{
    VIOGPU_FLUSH_CONTROL control;
    HDC dc = GetDC(NULL);
    int result;

    control.HoldOffMs = VIOGPU_HOLDOFF_KEEP;
    control.Note = 0;
    control.BurstMaxMs = VIOGPU_HOLDOFF_KEEP;
    control.Shared = VIOGPU_HOLDOFF_KEEP;
    control.SharedCursor = sharedCursor;
    result = ExtEscape(dc, VIOGPU_ESCAPE_FLUSH_CONTROL, sizeof(control), (LPCSTR)&control,
                       sizeof(*stats), (LPSTR)stats);
    ReleaseDC(NULL, dc);
    return result > 0;
}

/* Microseconds per call of SetCursorPos (kind 0) or SetCursor (kind 1). */
static double
TimePointer(
    int kind,
    HCURSOR first,
    HCURSOR second,
    DWORD count
    )
{
    LARGE_INTEGER frequency;
    LARGE_INTEGER t0;
    LARGE_INTEGER t1;
    DWORD i;

    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&t0);
    for (i = 0; i < count; i++) {
        if (kind == 0) {
            SetCursorPos(300 + (int)(i % 64), 300 + (int)(i & 1));
        } else {
            SetCursor((i & 1) ? second : first);
        }
    }
    QueryPerformanceCounter(&t1);
    return (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)frequency.QuadPart / (double)count;
}

/*
 * Time the two pointer calls GDI passes to the display driver: SetCursorPos,
 * which reaches DrvMovePointer, and SetCursor between two shapes, which
 * reaches DrvSetPointerShape. Each is also timed with the pointer hidden, when
 * GDI leaves the driver out, and an escape that reaches the miniport is timed
 * for comparison. A topmost window under the pointer keeps the shape ours.
 */
static int
Pointer(
    DWORD count
    )
{
    static const char *const names[2] = { "SetCursorPos", "SetCursor" };
    HDC screen = GetDC(NULL);
    WNDCLASSA windowClass;
    HWND window;
    HCURSOR shapes[3][2];
    static const char *const shapeNames[3] = { "arrow/ibeam", "arrow/cross", "ibeam/cross" };
    VIOGPU_FLUSH_STATS original;
    VIOGPU_FLUSH_STATS before;
    VIOGPU_FLUSH_STATS after;
    int s;
    int tick;

    ZeroMemory(&windowClass, sizeof(windowClass));
    windowClass.lpfnWndProc = PointerWindowProc;
    windowClass.hInstance = GetModuleHandleA(NULL);
    windowClass.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    windowClass.lpszClassName = "ddtest-pointer";
    RegisterClassA(&windowClass);
    window = CreateWindowExA(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, "ddtest-pointer", "", WS_POPUP | WS_VISIBLE,
                             0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
                             NULL, NULL, windowClass.hInstance, NULL);
    if (window == NULL) {
        Report("pointer: CreateWindowEx failed: %lu\n", GetLastError());
        return 1;
    }
    SetForegroundWindow(window);
    SetCursorPos(300, 300);
    Sleep(200);
    PointerPump();

    shapes[0][0] = LoadCursor(NULL, IDC_ARROW);
    shapes[0][1] = LoadCursor(NULL, IDC_IBEAM);
    shapes[1][0] = LoadCursor(NULL, IDC_ARROW);
    shapes[1][1] = LoadCursor(NULL, IDC_CROSS);
    shapes[2][0] = LoadCursor(NULL, IDC_IBEAM);
    shapes[2][1] = LoadCursor(NULL, IDC_CROSS);

    if (!CursorControl(VIOGPU_HOLDOFF_KEEP, &original)) {
        Report("pointer: the driver does not support the flush control escape\n");
        return 1;
    }
    Report("pointer: %lu calls each, moves without the IOCTL %s\n", count, original.SharedCursor ? "on" : "off");
    Report("tick call         shapes       pointer  path      us/call  driver  left  miniport\n");
    for (tick = 0; tick < 2; tick++) {
        if (tick) {
            timeBeginPeriod(1);
        }
        Sleep(300);
        Report("%-4s %-12s %-12s %-8s %-6s %10.1f\n", tick ? "1ms" : "def", "escape-ioctl", "-", "-", "-",
               TimeCalls(CALLS_IOCTL, screen, NULL, count));
        for (s = 0; s < 2; s++) {
            /* SetCursorPos: gate, IOCTL, hidden. SetCursor: three pairs, shown and hidden. */
            int variants = s == 0 ? 3 : 6;
            int v;

            for (v = 0; v < variants; v++) {
                int pair = s == 0 ? 0 : v % 3;
                BOOL hidden = s == 0 ? v == 2 : v >= 3;
                ULONG gate = s == 0 && v == 1 ? 0 : original.SharedCursor;
                double us;

                CursorControl(gate, &before);
                SetCursor(shapes[pair][0]);
                if (hidden) {
                    ShowCursor(FALSE);
                }
                PointerPump();
                Sleep(100);
                CursorControl(VIOGPU_HOLDOFF_KEEP, &before);
                us = TimePointer(s, shapes[pair][0], shapes[pair][1], s == 0 ? count : count / 4);
                Sleep(100);
                CursorControl(original.SharedCursor, &after);
                if (hidden) {
                    ShowCursor(TRUE);
                }
                PointerPump();
                Report("%-4s %-12s %-12s %-8s %-6s %10.1f %7lu %5lu %9lu\n", tick ? "1ms" : "def", names[s],
                       s == 0 ? "-" : shapeNames[pair], hidden ? "hidden" : "shown", gate ? "gate" : "ioctl", us,
                       after.CursorMoves - before.CursorMoves, after.CursorLeft - before.CursorLeft,
                       after.CursorSends - before.CursorSends);
                Sleep(100);
            }
        }
        if (tick) {
            timeEndPeriod(1);
        }
    }

    /*
     * Moves while the host is busy with full-screen updates, so that a move
     * can find the one before still on the cursor queue. The last move must
     * reach the host all the same: QEMU's cursor trace should end at the
     * position reported here, less the hot spot.
     */
    {
        HDC dc = GetDC(window);
        int width = GetSystemMetrics(SM_CXSCREEN);
        int height = GetSystemMetrics(SM_CYSCREEN);
        LARGE_INTEGER frequency;
        LARGE_INTEGER t0;
        LARGE_INTEGER t1;
        DWORD i;
        int round;

        SetCursor(shapes[0][0]);
        QueryPerformanceFrequency(&frequency);
        for (round = 0; round < 4; round++) {
            int x = 0;
            int y = 0;

            CursorControl(VIOGPU_HOLDOFF_KEEP, &before);
            QueryPerformanceCounter(&t0);
            for (i = 0; i < count / 4; i++) {
                if (i % 4 == 0) {
                    PatBlt(dc, 0, 0, width, height, (i & 4) ? WHITENESS : BLACKNESS);
                    GdiFlush();
                }
                x = 200 + (int)((i * 37 + (DWORD)round * 101) % 400);
                y = 200 + (int)((i * 53) % 300);
                SetCursorPos(x, y);
            }
            QueryPerformanceCounter(&t1);
            Sleep(1000);
            CursorControl(VIOGPU_HOLDOFF_KEEP, &after);
            Report("busy round %d: %lu moves, %.1f us each with a fill every 4, last at %d,%d; "
                   "driver %lu, left %lu, miniport %lu\n", round,
                   count / 4, (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)frequency.QuadPart /
                   (double)(count / 4), x, y, after.CursorMoves - before.CursorMoves,
                   after.CursorLeft - before.CursorLeft, after.CursorSends - before.CursorSends);
        }
        /*
         * Moves and shape changes in turn, so that the miniport's
         * UPDATE_CURSOR can find a move of the display driver's still on the
         * queue and the other way round. The trace must end at the last
         * position, as an update with the last shape's hot spot.
         */
        {
            DWORD mixed = count / 2;
            int x = 0;
            int y = 0;

            CursorControl(VIOGPU_HOLDOFF_KEEP, &before);
            QueryPerformanceCounter(&t0);
            for (i = 0; i < mixed; i++) {
                if (i % 8 == 0) {
                    PatBlt(dc, 0, 0, width, height, (i & 8) ? WHITENESS : BLACKNESS);
                    GdiFlush();
                }
                x = 250 + (int)(i % 300);
                y = 250 + (int)((i * 7) % 200);
                SetCursorPos(x, y);
                SetCursor((i & 1) ? shapes[0][1] : shapes[0][0]);
            }
            QueryPerformanceCounter(&t1);
            Sleep(1000);
            CursorControl(VIOGPU_HOLDOFF_KEEP, &after);
            Report("mixed: %lu moves and shape changes, %.1f us a pair, last at %d,%d with the %s; "
                   "driver %lu, left %lu, miniport %lu\n", mixed,
                   (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)frequency.QuadPart / (double)mixed,
                   x, y, ((mixed - 1) & 1) ? "ibeam" : "arrow", after.CursorMoves - before.CursorMoves,
                   after.CursorLeft - before.CursorLeft, after.CursorSends - before.CursorSends);
        }
        ReleaseDC(window, dc);
    }

    SetCursor(LoadCursor(NULL, IDC_ARROW));
    DestroyWindow(window);
    ReleaseDC(NULL, screen);
    Report("pointer: done\n");
    return 0;
}

/* ---- "ddtest stress": the shared flush slots ----------------------------- */

#define STRESS_ROUNDS       24
#define STRESS_CELL         16      /* grid cell, pixels */
#define STRESS_CHAOS_MS     2000
#define STRESS_HOLD_MS      6000    /* the host takes its screenshot meanwhile */
#define STRESS_ORDER_STEP   7919    /* prime: cells are drawn in the order i * step mod count */

static HANDLE g_serial = INVALID_HANDLE_VALUE;
static ULONG g_stressRandom = 0x12345678;
static LARGE_INTEGER g_stressFrequency;

/* Report, and send the same line to COM1 for the host. */
static void
Announce(
    const char *format,
    ...
    )
{
    char line[512];
    va_list args;
    DWORD written;

    va_start(args, format);
    _vsnprintf(line, sizeof(line) - 1, format, args);
    va_end(args);
    line[sizeof(line) - 1] = '\0';
    Report("%s", line);
    if (g_serial != INVALID_HANDLE_VALUE) {
        WriteFile(g_serial, line, (DWORD)strlen(line), &written, NULL);
    }
}

/* xorshift32, so that a run can be repeated. */
static ULONG
StressRandom(
    void
    )
{
    g_stressRandom ^= g_stressRandom << 13;
    g_stressRandom ^= g_stressRandom >> 17;
    g_stressRandom ^= g_stressRandom << 5;
    return g_stressRandom;
}

/* A grid cell's colour; scripts\stress.ps1 computes the same. */
static COLORREF
StressCellColor(
    int round,
    int column,
    int row
    )
{
    ULONG h = (ULONG)(round + 1) * 0x9E3779B1UL ^ (ULONG)column * 0x85EBCA77UL ^ (ULONG)row * 0xC2B2AE3DUL;

    h ^= h >> 15;
    h *= 0x2C1B3C6DUL;
    h ^= h >> 12;
    return (COLORREF)(h & 0xFFFFFF);
}

/*
 * Between calls, mostly nothing; sometimes a spin of up to 2 ms, about the
 * time a batch is in flight or a hold-off runs, so that the next call lands
 * on every side of the miniport arming and disarming the slots; now and then
 * a sleep, which lets it go idle.
 */
static void
StressPause(
    void
    )
{
    ULONG r = StressRandom() % 64;

    if (r < 56) {
        return;
    }
    if (r < 62) {
        LARGE_INTEGER now;
        LARGE_INTEGER end;

        QueryPerformanceCounter(&end);
        end.QuadPart += g_stressFrequency.QuadPart * (LONGLONG)(StressRandom() % 2000) / 1000000;
        do {
            QueryPerformanceCounter(&now);
        } while (now.QuadPart < end.QuadPart);
    } else {
        Sleep(r == 62 ? 1 : StressRandom() % 20);
    }
}

static void
StressPump(
    void
    )
{
    MSG msg;

    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

/* The window never paints itself, so nothing but this test draws in it. */
static LRESULT CALLBACK
StressWindowProc(
    HWND window,
    UINT message,
    WPARAM wParam,
    LPARAM lParam
    )
{
    PAINTSTRUCT paint;

    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        BeginPaint(window, &paint);
        EndPaint(window, &paint);
        return 0;
    }
    return DefWindowProcA(window, message, wParam, lParam);
}

static void
StressFill(
    HDC dc,
    int x,
    int y,
    int width,
    int height,
    COLORREF color
    )
{
    HBRUSH brush = CreateSolidBrush(color);
    HGDIOBJ old = SelectObject(dc, brush);

    PatBlt(dc, x, y, width, height, PATCOPY);
    SelectObject(dc, old);
    DeleteObject(brush);
}

/*
 * Try to strand a rectangle in the shared flush slots (DESIGN.md section 8).
 * A topmost window covering the screen gets, each round: 2 s of random fills
 * and screen-to-screen copies with random pauses; in some rounds the slots
 * turned off and on again halfway, and in some a mode set straight after
 * (1024x768 and 800x600 in turn), while batches are still pending; then a
 * grid of 16x16 cells, each its own PatBlt with a colour that depends on the
 * round, drawn in a scattered order with the same pauses. Odd rounds run with
 * the clock at 1 ms. After the grid it writes "GRID round=..." to COM1 and
 * waits 6 s; scripts\stress.ps1 takes QEMU's screenshot meanwhile and checks
 * every cell. A cell that is wrong there was never sent to the host.
 */
static int
Stress(
    int rounds
    )
{
    static const int widths[2] = { 1024, 800 };
    static const int heights[2] = { 768, 600 };
    VIOGPU_FLUSH_STATS original;
    VIOGPU_FLUSH_STATS before;
    VIOGPU_FLUSH_STATS after;
    VIOGPU_FLUSH_STATS ignored;
    WNDCLASSA windowClass;
    HWND window;
    int sizeIndex = 0;
    int round;

    if (!FlushControlBurst(VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, &original)) {
        Report("stress: the driver does not support the flush control escape\n");
        return 1;
    }
    g_serial = CreateFileA("COM1", GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    QueryPerformanceFrequency(&g_stressFrequency);

    ZeroMemory(&windowClass, sizeof(windowClass));
    windowClass.lpfnWndProc = StressWindowProc;
    windowClass.hInstance = GetModuleHandleA(NULL);
    windowClass.lpszClassName = "ddtest-stress";
    RegisterClassA(&windowClass);
    window = CreateWindowExA(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, "ddtest-stress", "", WS_POPUP | WS_VISIBLE,
                             0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
                             NULL, NULL, windowClass.hInstance, NULL);
    if (window == NULL) {
        Report("stress: CreateWindowEx failed: %lu\n", GetLastError());
        return 1;
    }
    SetForegroundWindow(window);
    StressPump();

    Announce("STRESS rounds=%d cell=%d step=%d hold-off=%lu burst=%lu shared=%lu\n", rounds, STRESS_CELL,
             STRESS_ORDER_STEP, original.HoldOffMs, original.BurstMaxMs, original.Shared);

    for (round = 0; round < rounds; round++) {
        BOOL fastTick = (round & 1) != 0;
        BOOL toggle = (round % 4) == 3;
        BOOL modeSet = (round % 3) == 2;
        BOOL slotsOff = FALSE;
        int width = GetSystemMetrics(SM_CXSCREEN);
        int height = GetSystemMetrics(SM_CYSCREEN);
        int columns;
        int rows;
        int count;
        int i;
        ULONG operations = 0;
        DWORD start;
        HDC dc;

        if (fastTick) {
            timeBeginPeriod(1);
        }
        FlushControlBurst(VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, &before);
        dc = GetDC(window);

        if (toggle) {
            FlushControlBurst(VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, 0, &ignored);
            slotsOff = TRUE;
        }
        start = GetTickCount();
        while (GetTickCount() - start < STRESS_CHAOS_MS) {
            ULONG kind = StressRandom() % 32;
            int x = (int)(StressRandom() % (ULONG)width);
            int y = (int)(StressRandom() % (ULONG)height);
            int w = 1 + (int)(StressRandom() % 300);
            int h = 1 + (int)(StressRandom() % 300);

            if (slotsOff && GetTickCount() - start >= STRESS_CHAOS_MS / 2) {
                FlushControlBurst(VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, original.Shared, &ignored);
                slotsOff = FALSE;
            }
            if (kind < 3) {
                BitBlt(dc, x, y, w, h, dc, (int)(StressRandom() % (ULONG)width),
                       (int)(StressRandom() % (ULONG)height), SRCCOPY);
            } else if (kind == 3) {
                StressFill(dc, 0, 0, width, height, StressRandom() & 0xFFFFFF);
            } else {
                StressFill(dc, x, y, w, h, StressRandom() & 0xFFFFFF);
            }
            operations++;
            StressPause();
            if ((operations & 63) == 0) {
                StressPump();
            }
        }
        if (slotsOff) {
            FlushControlBurst(VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, original.Shared, &ignored);
        }

        /* A mode set straight after the drawing, with batches still pending. */
        if (modeSet) {
            DEVMODEA mode;
            LONG result;

            ReleaseDC(window, dc);
            sizeIndex ^= 1;
            ZeroMemory(&mode, sizeof(mode));
            mode.dmSize = sizeof(mode);
            mode.dmPelsWidth = (DWORD)widths[sizeIndex];
            mode.dmPelsHeight = (DWORD)heights[sizeIndex];
            mode.dmBitsPerPel = 32;
            mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
            result = ChangeDisplaySettingsA(&mode, 0);
            if (result != DISP_CHANGE_SUCCESSFUL) {
                Announce("ERROR mode %dx%d refused: %ld\n", widths[sizeIndex], heights[sizeIndex], result);
                sizeIndex ^= 1;
            }
            width = GetSystemMetrics(SM_CXSCREEN);
            height = GetSystemMetrics(SM_CYSCREEN);
            SetWindowPos(window, HWND_TOPMOST, 0, 0, width, height, SWP_SHOWWINDOW);
            for (i = 0; i < 20; i++) {
                StressPump();
                Sleep(50);
            }
            dc = GetDC(window);
        }

        /* The grid the host checks. */
        columns = width / STRESS_CELL;
        rows = height / STRESS_CELL;
        count = columns * rows;
        for (i = 0; i < count; i++) {
            int cell = (int)(((ULONGLONG)i * STRESS_ORDER_STEP) % (ULONGLONG)count);
            int column = cell % columns;
            int row = cell / columns;

            StressFill(dc, column * STRESS_CELL, row * STRESS_CELL, STRESS_CELL, STRESS_CELL,
                       StressCellColor(round, column, row));
            StressPause();
            if ((i & 63) == 0) {
                StressPump();
            }
        }
        GdiFlush();
        ReleaseDC(window, dc);
        FlushControlBurst(VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, &after);
        Announce("GRID round=%d width=%d height=%d tick=%s toggle=%d modeset=%d chaos=%lu requests=%lu "
                 "shared=%lu submits=%lu\n", round, width, height, fastTick ? "1ms" : "default", toggle,
                 modeSet, operations, after.Requests - before.Requests,
                 after.SharedRequests - before.SharedRequests, after.Submits - before.Submits);
        if (fastTick) {
            timeEndPeriod(1);
        }

        start = GetTickCount();
        while (GetTickCount() - start < STRESS_HOLD_MS) {
            StressPump();
            Sleep(50);
        }
    }

    if (sizeIndex != 0) {
        ChangeDisplaySettingsA(NULL, 0);
    }
    DestroyWindow(window);
    Announce("STRESS done\n");
    if (g_serial != INVALID_HANDLE_VALUE) {
        CloseHandle(g_serial);
    }
    return 0;
}

/* ---- "ddtest frames": DirectDraw frame rates ----------------------------- */

#define FRAMES_BLIT         600
#define FRAMES_VIDEO        200
#define BLIT_WIDTH          320
#define BLIT_HEIGHT         240
#define VIDEO_WIDTH         720     /* a DVD frame */
#define VIDEO_HEIGHT        480
#define VIDEO_SOURCE_FRAMES 8       /* decoded frames cycled through */
#define COLOR_KEY           0x00FF00FF

#ifndef MAKEFOURCC
#define MAKEFOURCC(a, b, c, d) \
    ((DWORD)(BYTE)(a) | ((DWORD)(BYTE)(b) << 8) | ((DWORD)(BYTE)(c) << 16) | ((DWORD)(BYTE)(d) << 24))
#endif
#define FOURCC_YUY2 MAKEFOURCC('Y', 'U', 'Y', '2')
#define FOURCC_UYVY MAKEFOURCC('U', 'Y', 'V', 'Y')
#define FOURCC_YV12 MAKEFOURCC('Y', 'V', '1', '2')

static BYTE g_clamp[1024];          /* g_clamp[384 + v] is v clamped to 0..255 */

static void
InitClamp(
    void
    )
{
    int i;

    for (i = 0; i < 1024; i++) {
        g_clamp[i] = (BYTE)(i < 384 ? 0 : (i > 384 + 255 ? 255 : i - 384));
    }
}

static LPDIRECTDRAWSURFACE7
CreateOffscreen(
    LPDIRECTDRAW7 dd,
    DWORD width,
    DWORD height,
    DWORD fourCC,
    DWORD memoryCaps
    )
{
    LPDIRECTDRAWSURFACE7 surface = NULL;
    DDSURFACEDESC2 desc;

    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT;
    desc.dwWidth = width;
    desc.dwHeight = height;
    desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | memoryCaps;
    if (fourCC != 0) {
        desc.dwFlags |= DDSD_PIXELFORMAT;
        desc.ddpfPixelFormat.dwSize = sizeof(DDPIXELFORMAT);
        desc.ddpfPixelFormat.dwFlags = DDPF_FOURCC;
        desc.ddpfPixelFormat.dwFourCC = fourCC;
    }
    if (FAILED(IDirectDraw7_CreateSurface(dd, &desc, &surface, NULL))) {
        return NULL;
    }
    return surface;
}

/* "video" or "system", from where DirectDraw actually put the surface, and its pitch. */
static const char *
SurfacePlace(
    LPDIRECTDRAWSURFACE7 surface
    )
{
    static char text[2][40];
    static int next;
    char *place = text[next++ & 1];
    DDSURFACEDESC2 desc;

    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    if (FAILED(IDirectDrawSurface7_GetSurfaceDesc(surface, &desc))) {
        return "?";
    }
    wsprintfA(place, "%s memory, pitch %ld",
              (desc.ddsCaps.dwCaps & DDSCAPS_VIDEOMEMORY) ? "video" : "system", desc.lPitch);
    return place;
}

/* Lock a whole surface for writing; NULL on failure. */
static BYTE *
LockAll(
    LPDIRECTDRAWSURFACE7 surface,
    LONG *pitch
    )
{
    DDSURFACEDESC2 desc;

    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    if (FAILED(IDirectDrawSurface7_Lock(surface, NULL, &desc,
                                        DDLOCK_WAIT | DDLOCK_WRITEONLY | DDLOCK_SURFACEMEMORYPTR,
                                        NULL))) {
        return NULL;
    }
    *pitch = desc.lPitch;
    return (BYTE *)desc.lpSurface;
}

/* One frame of the blit animation: a flat background and a moving bar. */
static BOOL
DrawBlitFrame(
    LPDIRECTDRAWSURFACE7 surface,
    int frame
    )
{
    DWORD background = (frame & 1) ? 0x00FFFFFF : 0x00000000;
    int barLeft = frame % (BLIT_WIDTH - 20);
    LONG pitch;
    BYTE *bits = LockAll(surface, &pitch);
    int x;
    int y;

    if (bits == NULL) {
        return FALSE;
    }
    for (y = 0; y < BLIT_HEIGHT; y++) {
        DWORD *row = (DWORD *)(bits + y * pitch);

        for (x = 0; x < BLIT_WIDTH; x++) {
            row[x] = (x >= barLeft && x < barLeft + 20) ? 0x00808080 : background;
        }
    }
    IDirectDrawSurface7_Unlock(surface, NULL);
    return TRUE;
}

/* A sprite sheet: 16-pixel columns alternately opaque colour and the key. */
static BOOL
DrawKeyedSource(
    LPDIRECTDRAWSURFACE7 surface
    )
{
    LONG pitch;
    BYTE *bits = LockAll(surface, &pitch);
    int x;
    int y;

    if (bits == NULL) {
        return FALSE;
    }
    for (y = 0; y < BLIT_HEIGHT; y++) {
        DWORD *row = (DWORD *)(bits + y * pitch);

        for (x = 0; x < BLIT_WIDTH; x++) {
            row[x] = ((x / 16) & 1) ? COLOR_KEY : (DWORD)(0x00002000 * (y & 7) + x);
        }
    }
    IDirectDrawSurface7_Unlock(surface, NULL);
    return TRUE;
}

/* Synthetic decoder output: moving diagonal luma bands over a chroma ramp. */
static BYTE *
MakeVideoFrames(
    void
    )
{
    const int frameBytes = VIDEO_WIDTH * VIDEO_HEIGHT * 2;
    BYTE *frames = (BYTE *)malloc(frameBytes * VIDEO_SOURCE_FRAMES);
    int f;
    int x;
    int y;

    if (frames == NULL) {
        return NULL;
    }
    for (f = 0; f < VIDEO_SOURCE_FRAMES; f++) {
        for (y = 0; y < VIDEO_HEIGHT; y++) {
            BYTE *row = frames + f * frameBytes + y * VIDEO_WIDTH * 2;

            for (x = 0; x < VIDEO_WIDTH; x += 2) {
                row[x * 2 + 0] = (BYTE)(16 + ((x + y + f * 24) & 0xFF) * 219 / 255);
                row[x * 2 + 1] = (BYTE)(16 + (x * 224 / VIDEO_WIDTH));          /* U */
                row[x * 2 + 2] = (BYTE)(16 + ((x + 1 + y + f * 24) & 0xFF) * 219 / 255);
                row[x * 2 + 3] = (BYTE)(16 + (y * 224 / VIDEO_HEIGHT));         /* V */
            }
        }
    }
    return frames;
}

/* What an application does without FourCC surfaces: YUY2 to 32bpp RGB, BT.601. */
static void
ConvertYuy2(
    const BYTE *source,
    BYTE *dest,
    LONG destPitch
    )
{
    int x;
    int y;

    for (y = 0; y < VIDEO_HEIGHT; y++) {
        const BYTE *in = source + y * VIDEO_WIDTH * 2;
        DWORD *out = (DWORD *)(dest + y * destPitch);

        for (x = 0; x < VIDEO_WIDTH; x += 2, in += 4) {
            int d = in[1] - 128;
            int e = in[3] - 128;
            int rv = 409 * e + 128;
            int gv = -100 * d - 208 * e + 128;
            int bv = 516 * d + 128;
            int c0 = 298 * (in[0] - 16);
            int c1 = 298 * (in[2] - 16);

            out[x] = ((DWORD)g_clamp[384 + ((c0 + rv) >> 8)] << 16) |
                     ((DWORD)g_clamp[384 + ((c0 + gv) >> 8)] << 8) |
                     g_clamp[384 + ((c0 + bv) >> 8)];
            out[x + 1] = ((DWORD)g_clamp[384 + ((c1 + rv) >> 8)] << 16) |
                         ((DWORD)g_clamp[384 + ((c1 + gv) >> 8)] << 8) |
                         g_clamp[384 + ((c1 + bv) >> 8)];
        }
    }
}

/* Copy a YUY2 frame into a YUY2 surface, as a renderer with FourCC surfaces does. */
static void
CopyYuy2(
    const BYTE *source,
    BYTE *dest,
    LONG destPitch
    )
{
    int y;

    for (y = 0; y < VIDEO_HEIGHT; y++) {
        CopyMemory(dest + y * destPitch, source + y * VIDEO_WIDTH * 2, VIDEO_WIDTH * 2);
    }
}

/* A copy of a BLIT_WIDTH x BLIT_HEIGHT area of a surface, or NULL. */
static DWORD *
ReadBlitArea(
    LPDIRECTDRAWSURFACE7 surface,
    const RECT *area
    )
{
    DWORD *copy = (DWORD *)malloc(BLIT_WIDTH * BLIT_HEIGHT * 4);
    DDSURFACEDESC2 desc;
    int y;

    if (copy == NULL) {
        return NULL;
    }
    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    if (FAILED(IDirectDrawSurface7_Lock(surface, (RECT *)area, &desc,
                                        DDLOCK_WAIT | DDLOCK_READONLY | DDLOCK_SURFACEMEMORYPTR,
                                        NULL))) {
        free(copy);
        return NULL;
    }
    for (y = 0; y < BLIT_HEIGHT; y++) {
        CopyMemory(copy + y * BLIT_WIDTH, (BYTE *)desc.lpSurface + y * desc.lPitch, BLIT_WIDTH * 4);
    }
    IDirectDrawSurface7_Unlock(surface, (RECT *)area);
    return copy;
}

/*
 * Check what the last copy or keyed blit left on the screen: every pixel is
 * the source's, except that with a key the key-coloured ones keep what was
 * there before. Reports the number of wrong pixels.
 */
static void
CheckBlit(
    const char *name,
    LPDIRECTDRAWSURFACE7 primary,
    const RECT *dest,
    LPDIRECTDRAWSURFACE7 source,
    const DWORD *before
    )
{
    RECT whole = { 0, 0, BLIT_WIDTH, BLIT_HEIGHT };
    DWORD *screen = ReadBlitArea(primary, dest);
    DWORD *src = ReadBlitArea(source, &whole);
    int wrong = 0;
    int i;

    if (screen == NULL || src == NULL) {
        Report("check %s: cannot read back\n", name);
    } else {
        for (i = 0; i < BLIT_WIDTH * BLIT_HEIGHT; i++) {
            DWORD expected = (before != NULL && (src[i] & 0x00FFFFFF) == COLOR_KEY) ? before[i] : src[i];

            if ((screen[i] & 0x00FFFFFF) != (expected & 0x00FFFFFF)) {
                wrong++;
            }
        }
        Report("check %s: %d of %d pixels wrong\n", name, wrong, BLIT_WIDTH * BLIT_HEIGHT);
    }
    free(screen);
    free(src);
}

typedef struct _FRAMES_RESULT {
    const char *name;
    const char *path;
    int frames;
    DWORD ms;
    VIOGPU_FLUSH_STATS before;
    VIOGPU_FLUSH_STATS after;
} FRAMES_RESULT;

static void
ReportFrames(
    const FRAMES_RESULT *r
    )
{
    DWORD fpsTenths = r->ms != 0 ? (DWORD)(r->frames * 10000.0 / r->ms) : 0;

    Report("%-8s %6d %7lu %5lu.%lu %8lu %8lu  %s\n", r->name, r->frames, r->ms,
           fpsTenths / 10, fpsTenths % 10,
           r->after.Requests - r->before.Requests, r->after.Submits - r->before.Submits,
           r->path);
}

/*
 * Blit and video frame rates at the current flush hold-off. Each workload
 * draws into a fixed area of the primary as fast as it can; the figures are
 * what the application achieved, not what the host showed, which the flush
 * counters bound.
 */
static int
Frames(
    LPDIRECTDRAW7 dd,
    LPDIRECTDRAWSURFACE7 primary,
    BOOL appConverts
    )
{
    LPDIRECTDRAWSURFACE7 blitSource;
    LPDIRECTDRAWSURFACE7 keySource;
    LPDIRECTDRAWSURFACE7 video;
    DDSURFACEDESC2 screen;
    DDCOLORKEY key;
    DDBLTFX fx;
    FRAMES_RESULT r;
    RECT blitRect = { 0, 0, BLIT_WIDTH, BLIT_HEIGHT };
    RECT videoRect = { 0, 0, VIDEO_WIDTH, VIDEO_HEIGHT };
    RECT dest;
    RECT videoDest;
    char path[80];
    BYTE *frames;
    BOOL fourCC;
    LONG pitch;
    BYTE *bits;
    LONG scaledWidth;
    LONG scaledHeight;
    int workload;
    int i;

    InitClamp();

    ZeroMemory(&screen, sizeof(screen));
    screen.dwSize = sizeof(screen);
    IDirectDrawSurface7_GetSurfaceDesc(primary, &screen);

    /* Blits go to the same place as "bench"'s; video fills what is left, at most 1.5x. */
    dest.left = 660;
    dest.top = 60;
    dest.right = dest.left + BLIT_WIDTH;
    dest.bottom = dest.top + BLIT_HEIGHT;
    scaledWidth = VIDEO_WIDTH * 3 / 2;
    scaledHeight = VIDEO_HEIGHT * 3 / 2;
    if (40 + scaledWidth > (LONG)screen.dwWidth || 320 + scaledHeight > (LONG)screen.dwHeight) {
        scaledWidth = VIDEO_WIDTH;
        scaledHeight = VIDEO_HEIGHT;
    }
    videoDest.left = 40;
    videoDest.top = 320;
    videoDest.right = videoDest.left + scaledWidth;
    videoDest.bottom = videoDest.top + scaledHeight;
    if (screen.dwWidth < 1300 || (LONG)screen.dwHeight < videoDest.bottom) {
        Report("frames: the screen is %lux%lu; use at least 1300x800\n", screen.dwWidth, screen.dwHeight);
        return 1;
    }

    blitSource = CreateOffscreen(dd, BLIT_WIDTH, BLIT_HEIGHT, 0, 0);
    keySource = CreateOffscreen(dd, BLIT_WIDTH, BLIT_HEIGHT, 0, 0);
    frames = MakeVideoFrames();
    if (blitSource == NULL || keySource == NULL || frames == NULL || !DrawKeyedSource(keySource)) {
        Report("frames: could not set up the source surfaces\n");
        return 1;
    }
    key.dwColorSpaceLowValue = COLOR_KEY;
    key.dwColorSpaceHighValue = COLOR_KEY;
    IDirectDrawSurface7_SetColorKey(keySource, DDCKEY_SRCBLT, &key);

    /*
     * A FourCC surface only helps if the driver converts it; that needs video
     * memory. "frames app" skips it, to time the application's own conversion.
     */
    video = appConverts ? NULL
                        : CreateOffscreen(dd, VIDEO_WIDTH, VIDEO_HEIGHT, FOURCC_YUY2, DDSCAPS_VIDEOMEMORY);
    fourCC = video != NULL;
    if (!fourCC) {
        video = CreateOffscreen(dd, VIDEO_WIDTH, VIDEO_HEIGHT, 0, 0);
        if (video == NULL) {
            Report("frames: could not create the video surface\n");
            return 1;
        }
    }

    Report("frames: screen %lux%lu, video %dx%d to %ldx%ld\n", screen.dwWidth, screen.dwHeight,
           VIDEO_WIDTH, VIDEO_HEIGHT, scaledWidth, scaledHeight);
    Report("workload frames      ms   fps requests  submits  path\n");

    for (workload = 0; workload < 5; workload++) {
        DWORD *before = NULL;

        Sleep(500);
        if (workload == 2) {
            before = ReadBlitArea(primary, &dest);
        }
        ZeroMemory(&r, sizeof(r));
        FlushControl(VIOGPU_HOLDOFF_KEEP, 1000 + workload, &r.before);
        r.frames = workload == 4 ? FRAMES_VIDEO : FRAMES_BLIT;
        r.ms = GetTickCount();

        for (i = 0; i < r.frames; i++) {
            HRESULT hr = DD_OK;

            switch (workload) {
            case 0:     /* copy */
                r.name = "copy";
                if (!DrawBlitFrame(blitSource, i)) {
                    hr = E_FAIL;
                    break;
                }
                hr = IDirectDrawSurface7_Blt(primary, &dest, blitSource, &blitRect, DDBLT_WAIT, NULL);
                break;

            case 1:     /* stretch to twice the size */
                r.name = "stretch";
                if (!DrawBlitFrame(blitSource, i)) {
                    hr = E_FAIL;
                    break;
                }
                {
                    RECT big = { dest.left, dest.top,
                                 dest.left + 2 * BLIT_WIDTH, dest.top + 2 * BLIT_HEIGHT };

                    hr = IDirectDrawSurface7_Blt(primary, &big, blitSource, &blitRect, DDBLT_WAIT, NULL);
                }
                break;

            case 2:     /* source colour key */
                r.name = "key";
                hr = IDirectDrawSurface7_Blt(primary, &dest, keySource, &blitRect,
                                             DDBLT_WAIT | DDBLT_KEYSRC, NULL);
                break;

            case 3:     /* colour fill */
                r.name = "fill";
                ZeroMemory(&fx, sizeof(fx));
                fx.dwSize = sizeof(fx);
                fx.dwFillColor = (i & 1) ? 0x00C08040 : 0x004080C0;
                hr = IDirectDrawSurface7_Blt(primary, &dest, NULL, NULL,
                                             DDBLT_WAIT | DDBLT_COLORFILL, &fx);
                break;

            default:    /* video: decoder output into the surface, then stretched to the screen */
                r.name = "video";
                bits = LockAll(video, &pitch);
                if (bits == NULL) {
                    hr = E_FAIL;
                    break;
                }
                if (fourCC) {
                    CopyYuy2(frames + (i % VIDEO_SOURCE_FRAMES) * VIDEO_WIDTH * VIDEO_HEIGHT * 2,
                             bits, pitch);
                } else {
                    ConvertYuy2(frames + (i % VIDEO_SOURCE_FRAMES) * VIDEO_WIDTH * VIDEO_HEIGHT * 2,
                                bits, pitch);
                }
                IDirectDrawSurface7_Unlock(video, NULL);
                hr = IDirectDrawSurface7_Blt(primary, &videoDest, video, &videoRect, DDBLT_WAIT, NULL);
                break;
            }

            if (FAILED(hr)) {
                Report("frames: %s frame %d failed: 0x%08lx\n", r.name, i, hr);
                r.frames = i;
                break;
            }
        }

        r.ms = GetTickCount() - r.ms;
        FlushControl(VIOGPU_HOLDOFF_KEEP, r.ms, &r.after);
        switch (workload) {
        case 2:
            wsprintfA(path, "source in %s", SurfacePlace(keySource));
            break;
        case 3:
            lstrcpyA(path, "-");
            break;
        case 4:
            wsprintfA(path, "%s, surface in %s",
                      fourCC ? "YUY2 surface" : "converted by the application", SurfacePlace(video));
            break;
        default:
            wsprintfA(path, "source in %s", SurfacePlace(blitSource));
            break;
        }
        r.path = path;

        /*
         * Wrong pixels mean the driver's blit (or the emulation) is broken.
         * Checked before reporting: the console may overlap the blit area.
         */
        if (workload == 0) {
            CheckBlit("copy", primary, &dest, blitSource, NULL);
        } else if (workload == 2 && before != NULL) {
            CheckBlit("key", primary, &dest, keySource, before);
        }
        free(before);
        ReportFrames(&r);
    }

    IDirectDrawSurface7_Release(video);
    IDirectDrawSurface7_Release(keySource);
    IDirectDrawSurface7_Release(blitSource);
    free(frames);

    /* Repaint everything, so the console's report is readable in a screenshot. */
    RedrawWindow(NULL, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    Report("frames: done, hold-off %lu ms\n", r.after.HoldOffMs);
    return 0;
}

/* ---- "ddtest yuv": FourCC surfaces and the driver's conversion (DESIGN.md 12.9 step 3) --- */

#define YUV_WIDTH   720
#define YUV_HEIGHT  480
#define YUV_TIMED   100

static char g_yuvReport[8192];

/* Collect report lines, to print once the screen checks are done. */
static void
YuvNote(
    const char *format,
    ...
    )
{
    size_t used = strlen(g_yuvReport);
    va_list args;

    va_start(args, format);
    _vsnprintf(g_yuvReport + used, sizeof(g_yuvReport) - 1 - used, format, args);
    va_end(args);
}

static int g_yuvPhase;              /* shifts the luma pattern, for a second frame */

/* A test pattern over the whole 0..255 range, so that the conversion has to clamp. */
static BYTE
YuvLuma(
    int x,
    int y
    )
{
    return (BYTE)(x * 7 + y * 3 + g_yuvPhase);
}

static BYTE
YuvU(
    int pair,
    int row
    )
{
    return (BYTE)(pair * 5 + row * 11);
}

static BYTE
YuvV(
    int pair,
    int row
    )
{
    return (BYTE)(pair * 13 + row * 3 + 77);
}

/* BT.601 in the same integers as the driver (display\ddraw.c), so pixels match exactly. */
static DWORD
YuvToRgb(
    int y,
    int u,
    int v
    )
{
    int c = 298 * (y - 16);
    int d = u - 128;
    int e = v - 128;

    return ((DWORD)g_clamp[384 + ((c + 409 * e + 128) >> 8)] << 16) |
           ((DWORD)g_clamp[384 + ((c - 100 * d - 208 * e + 128) >> 8)] << 8) |
           g_clamp[384 + ((c + 516 * d + 128) >> 8)];
}

/* What source pixel (x, y) of the pattern converts to. YV12 shares chroma between row pairs. */
static DWORD
YuvExpected(
    DWORD fourCC,
    int x,
    int y
    )
{
    int row = fourCC == FOURCC_YV12 ? y / 2 : y;

    return YuvToRgb(YuvLuma(x, y), YuvU(x / 2, row), YuvV(x / 2, row));
}

/*
 * Write the pattern into a surface the way an application would: packed
 * pairs, or for YV12 the Y plane followed by the V and U planes at half the
 * pitch. A driver that laid YV12 out differently would fail the checks.
 */
static BOOL
FillYuv(
    LPDIRECTDRAWSURFACE7 surface,
    DWORD fourCC
    )
{
    LONG pitch;
    BYTE *bits = LockAll(surface, &pitch);
    int x;
    int y;

    if (bits == NULL) {
        return FALSE;
    }
    if (fourCC == FOURCC_YV12) {
        BYTE *v = bits + pitch * YUV_HEIGHT;
        BYTE *u = v + (pitch / 2) * (YUV_HEIGHT / 2);

        for (y = 0; y < YUV_HEIGHT; y++) {
            for (x = 0; x < YUV_WIDTH; x++) {
                bits[y * pitch + x] = YuvLuma(x, y);
            }
        }
        for (y = 0; y < YUV_HEIGHT / 2; y++) {
            for (x = 0; x < YUV_WIDTH / 2; x++) {
                v[y * (pitch / 2) + x] = YuvV(x, y);
                u[y * (pitch / 2) + x] = YuvU(x, y);
            }
        }
    } else {
        int lumaAt = fourCC == FOURCC_YUY2 ? 0 : 1;
        int chromaAt = 1 - lumaAt;

        for (y = 0; y < YUV_HEIGHT; y++) {
            BYTE *row = bits + y * pitch;

            for (x = 0; x < YUV_WIDTH; x += 2) {
                row[x * 2 + lumaAt] = YuvLuma(x, y);
                row[x * 2 + lumaAt + 2] = YuvLuma(x + 1, y);
                row[x * 2 + chromaAt] = YuvU(x / 2, y);
                row[x * 2 + chromaAt + 2] = YuvV(x / 2, y);
            }
        }
    }
    IDirectDrawSurface7_Unlock(surface, NULL);
    return TRUE;
}

/*
 * Count the pixels in dest on the primary that differ from a nearest-
 * neighbour conversion of src, sampled the way the driver samples: 16.16
 * steps starting half a step in. -1 if the primary cannot be read.
 */
static int
CheckYuvBlit(
    LPDIRECTDRAWSURFACE7 primary,
    const RECT *dest,
    const RECT *src,
    DWORD fourCC
    )
{
    DWORD stepX = ((DWORD)(src->right - src->left) << 16) / (DWORD)(dest->right - dest->left);
    DWORD stepY = ((DWORD)(src->bottom - src->top) << 16) / (DWORD)(dest->bottom - dest->top);
    DWORD fy = ((DWORD)src->top << 16) + stepY / 2;
    DDSURFACEDESC2 desc;
    int wrong = 0;
    int x;
    int y;

    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    if (FAILED(IDirectDrawSurface7_Lock(primary, (RECT *)dest, &desc,
                                        DDLOCK_WAIT | DDLOCK_READONLY | DDLOCK_SURFACEMEMORYPTR,
                                        NULL))) {
        return -1;
    }
    for (y = 0; y < dest->bottom - dest->top; y++, fy += stepY) {
        const DWORD *row = (const DWORD *)((BYTE *)desc.lpSurface + y * desc.lPitch);
        DWORD fx = ((DWORD)src->left << 16) + stepX / 2;

        for (x = 0; x < dest->right - dest->left; x++, fx += stepX) {
            if ((row[x] & 0x00FFFFFF) != YuvExpected(fourCC, fx >> 16, fy >> 16)) {
                wrong++;
            }
        }
    }
    IDirectDrawSurface7_Unlock(primary, (RECT *)dest);
    return wrong;
}

/* Blit src of surface to dest on the primary and note how many pixels came out wrong. */
static void
YuvBlitAndCheck(
    LPDIRECTDRAWSURFACE7 primary,
    LPDIRECTDRAWSURFACE7 surface,
    DWORD fourCC,
    const char *name,
    const RECT *dest,
    const RECT *src
    )
{
    HRESULT hr = IDirectDrawSurface7_Blt(primary, (RECT *)dest, surface, (RECT *)src, DDBLT_WAIT, NULL);

    if (FAILED(hr)) {
        YuvNote("  %-26s Blt failed: 0x%08lx\n", name, hr);
    } else {
        YuvNote("  %-26s %d of %ld pixels wrong\n", name, CheckYuvBlit(primary, dest, src, fourCC),
                (dest->right - dest->left) * (dest->bottom - dest->top));
    }
}

/*
 * For YUY2, UYVY and YV12: create a video-memory surface, fill it with a
 * pattern, blit it to the primary 1:1 from an odd corner, shrunk and
 * stretched, and check every pixel against the same conversion done here.
 * Also checks a partial lock's pointer and a YUV to YUV copy, then times
 * conversions of whole frames. Everything is noted first and printed at the
 * end, since the console can overlap the area being checked.
 */
static int
Yuv(
    LPDIRECTDRAW7 dd,
    LPDIRECTDRAWSURFACE7 primary
    )
{
    static const DWORD formats[] = { FOURCC_YUY2, FOURCC_UYVY, FOURCC_YV12 };
    RECT whole = { 0, 0, YUV_WIDTH, YUV_HEIGHT };
    RECT oddSrc = { 1, 1, 321, 241 };
    RECT oddDest = { 40, 320, 360, 560 };
    RECT shrinkDest = { 40, 320, 540, 653 };
    RECT stretchSrc = { 100, 50, 420, 290 };
    RECT stretchDest = { 40, 320, 600, 740 };
    RECT copySrc = { 0, 0, 320, 240 };
    RECT lockRect = { 2, 1, 10, 5 };
    RECT timedDest;
    DDSURFACEDESC2 screen;
    DDSURFACEDESC2 desc;
    VIOGPU_FLUSH_STATS before;
    VIOGPU_FLUSH_STATS after;
    int f;
    int i;

    InitClamp();
    g_yuvReport[0] = '\0';

    ZeroMemory(&screen, sizeof(screen));
    screen.dwSize = sizeof(screen);
    IDirectDrawSurface7_GetSurfaceDesc(primary, &screen);
    if (screen.dwWidth < 800 || screen.dwHeight < 800) {
        Report("yuv: the screen is %lux%lu; use at least 800x800\n", screen.dwWidth, screen.dwHeight);
        return 1;
    }
    timedDest.left = 40;
    timedDest.top = 320;
    if (screen.dwWidth >= 40 + YUV_WIDTH * 3 / 2 && screen.dwHeight >= 320 + YUV_HEIGHT * 3 / 2) {
        timedDest.right = timedDest.left + YUV_WIDTH * 3 / 2;
        timedDest.bottom = timedDest.top + YUV_HEIGHT * 3 / 2;
    } else {
        timedDest.right = timedDest.left + YUV_WIDTH;
        timedDest.bottom = timedDest.top + YUV_HEIGHT;
    }

    for (f = 0; f < 3; f++) {
        DWORD fourCC = formats[f];
        LPDIRECTDRAWSURFACE7 surface = CreateOffscreen(dd, YUV_WIDTH, YUV_HEIGHT, fourCC,
                                                       DDSCAPS_VIDEOMEMORY);
        LPDIRECTDRAWSURFACE7 copy;
        DWORD ms;
        HRESULT hr;

        if (surface == NULL) {
            YuvNote("%.4s: no video-memory surface\n", (const char *)&fourCC);
            continue;
        }
        YuvNote("%.4s: %dx%d surface in %s\n", (const char *)&fourCC, YUV_WIDTH, YUV_HEIGHT,
                SurfacePlace(surface));
        if (!FillYuv(surface, fourCC)) {
            YuvNote("  cannot lock the surface\n");
            IDirectDrawSurface7_Release(surface);
            continue;
        }

        /* A partial lock starts lockRect's corner in: 2 bytes a pixel packed, 1 into YV12's Y plane. */
        ZeroMemory(&desc, sizeof(desc));
        desc.dwSize = sizeof(desc);
        if (SUCCEEDED(IDirectDrawSurface7_Lock(surface, NULL, &desc,
                                               DDLOCK_WAIT | DDLOCK_READONLY | DDLOCK_SURFACEMEMORYPTR,
                                               NULL))) {
            BYTE *base = (BYTE *)desc.lpSurface;
            LONG expected = lockRect.top * desc.lPitch +
                            lockRect.left * (fourCC == FOURCC_YV12 ? 1 : 2);

            IDirectDrawSurface7_Unlock(surface, NULL);
            ZeroMemory(&desc, sizeof(desc));
            desc.dwSize = sizeof(desc);
            hr = IDirectDrawSurface7_Lock(surface, &lockRect, &desc,
                                          DDLOCK_WAIT | DDLOCK_READONLY | DDLOCK_SURFACEMEMORYPTR, NULL);
            if (FAILED(hr)) {
                YuvNote("  partial lock failed: 0x%08lx\n", hr);
            } else {
                LONG got = (LONG)((BYTE *)desc.lpSurface - base);

                IDirectDrawSurface7_Unlock(surface, &lockRect);
                YuvNote("  partial lock at offset %ld, expected %ld: %s\n", got, expected,
                        got == expected ? "ok" : "WRONG");
            }
        }

        YuvBlitAndCheck(primary, surface, fourCC, "1:1 from (1,1)", &oddDest, &oddSrc);
        YuvBlitAndCheck(primary, surface, fourCC, "shrunk to 500x333", &shrinkDest, &whole);
        YuvBlitAndCheck(primary, surface, fourCC, "320x240 stretched to 560x420", &stretchDest,
                        &stretchSrc);

        /* Copy to a second surface of the same format, then show that one. */
        copy = CreateOffscreen(dd, YUV_WIDTH, YUV_HEIGHT, fourCC, DDSCAPS_VIDEOMEMORY);
        if (copy == NULL) {
            YuvNote("  copy: no second surface\n");
        } else {
            hr = IDirectDrawSurface7_Blt(copy, &whole, surface, &whole, DDBLT_WAIT, NULL);
            if (FAILED(hr)) {
                YuvNote("  copy to a %.4s surface failed: 0x%08lx\n", (const char *)&fourCC, hr);
            } else {
                YuvBlitAndCheck(primary, copy, fourCC, "copied, then 1:1", &oddDest, &copySrc);
            }
            IDirectDrawSurface7_Release(copy);
        }

        /* Conversion speed: whole frames, nothing uploaded in between. */
        Sleep(200);
        FlushControl(VIOGPU_HOLDOFF_KEEP, 2000 + f, &before);
        ms = GetTickCount();
        for (i = 0; i < YUV_TIMED; i++) {
            hr = IDirectDrawSurface7_Blt(primary, &timedDest, surface, &whole, DDBLT_WAIT, NULL);
            if (FAILED(hr)) {
                break;
            }
        }
        ms = GetTickCount() - ms;
        FlushControl(VIOGPU_HOLDOFF_KEEP, ms, &after);
        YuvNote("  %d frames to %ldx%ld in %lu ms (%lu.%lu fps), %lu submits\n", i,
                timedDest.right - timedDest.left, timedDest.bottom - timedDest.top, ms,
                ms ? i * 1000 / ms : 0, ms ? (i * 10000 / ms) % 10 : 0,
                after.Submits - before.Submits);

        IDirectDrawSurface7_Release(surface);
    }

    RedrawWindow(NULL, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    Report("%s", g_yuvReport);
    Report("yuv: done\n");
    return 0;
}

/* ---- "ddtest simd": the SSE2 blit routines (DESIGN.md 12.12) ------------- */

#define SIMD_KEY_FRAMES     600
#define SIMD_SMALL_FRAMES   6000    /* small keyed blits, to see what the FPU save costs */
#define SIMD_YUV_FRAMES     100

/* Read the driver's SIMD state, setting what is not VIOGPU_SIMD_KEEP. */
static BOOL
SimdControl(
    ULONG enable,
    ULONG minPixels,
    VIOGPU_SIMD_STATE *state
    )
{
    VIOGPU_SIMD_CONTROL control;
    HDC dc = GetDC(NULL);
    int result;

    control.Enable = enable;
    control.MinPixels = minPixels;
    result = ExtEscape(dc, VIOGPU_ESCAPE_SIMD_CONTROL, sizeof(control), (LPCSTR)&control,
                       sizeof(*state), (LPSTR)state);
    ReleaseDC(NULL, dc);
    return result > 0;
}

/* Is pixel (x, y) of the mixed sprite the key? Irregular, so 4-pixel groups are mixed. */
static BOOL
MixedIsKey(
    int x,
    int y
    )
{
    return ((x * 7 + y * 3) % 5) < 2;
}

static BOOL
DrawMixedKeySource(
    LPDIRECTDRAWSURFACE7 surface
    )
{
    LONG pitch;
    BYTE *bits = LockAll(surface, &pitch);
    int x;
    int y;

    if (bits == NULL) {
        return FALSE;
    }
    for (y = 0; y < BLIT_HEIGHT; y++) {
        DWORD *row = (DWORD *)(bits + y * pitch);

        for (x = 0; x < BLIT_WIDTH; x++) {
            /* The X byte differs from the key's: only R, G and B are compared. */
            row[x] = MixedIsKey(x, y) ? (COLOR_KEY | 0x5A000000) : (DWORD)(0x00010203 * (x + y));
        }
    }
    IDirectDrawSurface7_Unlock(surface, NULL);
    return TRUE;
}

/*
 * A keyed blit of src from source to dest on the primary, checked pixel by
 * pixel against what was there before. Returns the number of wrong pixels,
 * or -1 if something could not be read or the blit failed.
 */
static int
KeyBlitAndCheck(
    LPDIRECTDRAWSURFACE7 primary,
    LPDIRECTDRAWSURFACE7 source,
    const RECT *dest,
    const RECT *src
    )
{
    int width = dest->right - dest->left;
    int height = dest->bottom - dest->top;
    DWORD *before = (DWORD *)malloc(width * height * 4);
    DDSURFACEDESC2 desc;
    int wrong = -1;
    int x;
    int y;

    if (before == NULL) {
        return -1;
    }
    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    if (SUCCEEDED(IDirectDrawSurface7_Lock(primary, (RECT *)dest, &desc,
                                           DDLOCK_WAIT | DDLOCK_READONLY | DDLOCK_SURFACEMEMORYPTR, NULL))) {
        for (y = 0; y < height; y++) {
            CopyMemory(before + y * width, (BYTE *)desc.lpSurface + y * desc.lPitch, width * 4);
        }
        IDirectDrawSurface7_Unlock(primary, (RECT *)dest);

        if (SUCCEEDED(IDirectDrawSurface7_Blt(primary, (RECT *)dest, source, (RECT *)src,
                                              DDBLT_WAIT | DDBLT_KEYSRC, NULL))) {
            DDSURFACEDESC2 srcDesc;

            ZeroMemory(&desc, sizeof(desc));
            desc.dwSize = sizeof(desc);
            ZeroMemory(&srcDesc, sizeof(srcDesc));
            srcDesc.dwSize = sizeof(srcDesc);
            if (SUCCEEDED(IDirectDrawSurface7_Lock(primary, (RECT *)dest, &desc,
                                                   DDLOCK_WAIT | DDLOCK_READONLY | DDLOCK_SURFACEMEMORYPTR,
                                                   NULL))) {
                if (SUCCEEDED(IDirectDrawSurface7_Lock(source, (RECT *)src, &srcDesc,
                                                       DDLOCK_WAIT | DDLOCK_READONLY |
                                                       DDLOCK_SURFACEMEMORYPTR, NULL))) {
                    wrong = 0;
                    for (y = 0; y < height; y++) {
                        const DWORD *s = (const DWORD *)((BYTE *)srcDesc.lpSurface + y * srcDesc.lPitch);
                        const DWORD *d = (const DWORD *)((BYTE *)desc.lpSurface + y * desc.lPitch);

                        for (x = 0; x < width; x++) {
                            DWORD expected = (s[x] & 0x00FFFFFF) == COLOR_KEY ? before[y * width + x] : s[x];

                            if ((d[x] & 0x00FFFFFF) != (expected & 0x00FFFFFF)) {
                                wrong++;
                            }
                        }
                    }
                    IDirectDrawSurface7_Unlock(source, (RECT *)src);
                }
                IDirectDrawSurface7_Unlock(primary, (RECT *)dest);
            }
        }
    }
    free(before);
    return wrong;
}

typedef struct _SIMD_TIMING {
    const char *name;
    int frames;
    DWORD ms[2][2];         /* [pass][0 scalar, 1 SSE2] */
} SIMD_TIMING;

/*
 * Correctness first, with the SSE2 routines forced on for every size: keyed
 * blits at aligned and odd positions and widths, and the YUV checks of
 * "ddtest yuv" for each format (1:1 from an odd corner, shrunk, stretched).
 * Then each workload timed scalar and SSE2 alternately, twice over, in one
 * boot. Everything is noted first and printed at the end.
 *
 * repeat multiplies the frame counts. The defaults suit TCG; on a hardware-
 * virtualized guest they finish in a few GetTickCount steps (15.6 ms), so
 * pass 10 or more there.
 */
static int
Simd(
    LPDIRECTDRAW7 dd,
    LPDIRECTDRAWSURFACE7 primary,
    int repeat
    )
{
    static const DWORD formats[] = { FOURCC_YUY2, FOURCC_UYVY, FOURCC_YV12 };
    RECT keyWhole = { 0, 0, BLIT_WIDTH, BLIT_HEIGHT };
    RECT keyDest = { 660, 60, 660 + BLIT_WIDTH, 60 + BLIT_HEIGHT };
    RECT keyOddSrc = { 1, 1, 318, 240 };            /* 317 wide: head, groups and tail */
    RECT keyOddDest = { 661, 61, 978, 300 };
    RECT keyNarrowSrc = { 5, 0, 8, 10 };            /* 3 wide: scalar only */
    RECT keyNarrowDest = { 1001, 60, 1004, 70 };
    RECT yuvWhole = { 0, 0, YUV_WIDTH, YUV_HEIGHT };
    RECT yuvOddSrc = { 1, 1, 321, 241 };
    RECT yuvOddDest = { 40, 320, 360, 560 };
    RECT yuvShortSrc = { 3, 0, 14, 4 };             /* 11 wide: odd head, one step, tail */
    RECT yuvShortDest = { 400, 320, 411, 324 };
    RECT yuvShrinkDest = { 40, 320, 540, 653 };
    RECT yuvStretchSrc = { 100, 50, 420, 290 };
    RECT yuvStretchDest = { 40, 320, 600, 740 };
    RECT yuvStretchDest2 = { 40, 320, 40 + YUV_WIDTH * 3 / 2, 320 + YUV_HEIGHT * 3 / 2 };
    SIMD_TIMING timings[8];
    int numTimings = 0;
    VIOGPU_SIMD_STATE original;
    VIOGPU_SIMD_STATE state;
    LPDIRECTDRAWSURFACE7 sprite;
    LPDIRECTDRAWSURFACE7 mixed;
    LPDIRECTDRAWSURFACE7 yuv[3];
    DDCOLORKEY key;
    DDSURFACEDESC2 screen;
    int f;
    int t;
    int pass;
    int simd;
    int i;

    InitClamp();
    g_yuvReport[0] = '\0';

    if (!SimdControl(VIOGPU_SIMD_KEEP, VIOGPU_SIMD_KEEP, &original)) {
        Report("simd: the driver does not support the SIMD control escape\n");
        return 1;
    }
    YuvNote("simd: SSE2 %s, %s%s, from %lu pixels; FPU save buffer %lu bytes; %lu SSE2 blits so far\n",
            original.Available ? "available" : "not available", original.Enabled ? "on" : "off",
            original.Tcg ? " (TCG)" : "", original.MinPixels, original.SaveBytes, original.SimdBlits);
    if (!original.Available) {
        Report("%s", g_yuvReport);
        return 1;
    }

    ZeroMemory(&screen, sizeof(screen));
    screen.dwSize = sizeof(screen);
    IDirectDrawSurface7_GetSurfaceDesc(primary, &screen);
    if (screen.dwWidth < 1300 || screen.dwHeight < 800) {
        Report("simd: the screen is %lux%lu; use at least 1300x800\n", screen.dwWidth, screen.dwHeight);
        return 1;
    }

    sprite = CreateOffscreen(dd, BLIT_WIDTH, BLIT_HEIGHT, 0, DDSCAPS_VIDEOMEMORY);
    mixed = CreateOffscreen(dd, BLIT_WIDTH, BLIT_HEIGHT, 0, DDSCAPS_VIDEOMEMORY);
    if (sprite == NULL || mixed == NULL || !DrawKeyedSource(sprite) || !DrawMixedKeySource(mixed)) {
        Report("simd: could not set up the keyed sources in video memory\n");
        return 1;
    }
    key.dwColorSpaceLowValue = COLOR_KEY;
    key.dwColorSpaceHighValue = COLOR_KEY;
    IDirectDrawSurface7_SetColorKey(sprite, DDCKEY_SRCBLT, &key);
    IDirectDrawSurface7_SetColorKey(mixed, DDCKEY_SRCBLT, &key);
    for (f = 0; f < 3; f++) {
        yuv[f] = CreateOffscreen(dd, YUV_WIDTH, YUV_HEIGHT, formats[f], DDSCAPS_VIDEOMEMORY);
        if (yuv[f] == NULL || !FillYuv(yuv[f], formats[f])) {
            Report("simd: could not set up a %.4s surface\n", (const char *)&formats[f]);
            return 1;
        }
    }

    /* Correctness, SSE2 on for every size; then scalar for comparison. */
    for (simd = 1; simd >= 0; simd--) {
        SimdControl(simd, 0, &state);
        YuvNote("checks, %s:\n", simd ? "SSE2 for every size" : "scalar");
        YuvNote("  key sprite whole %d, odd %d, narrow %d; mixed whole %d, odd %d wrong\n",
                KeyBlitAndCheck(primary, sprite, &keyDest, &keyWhole),
                KeyBlitAndCheck(primary, sprite, &keyOddDest, &keyOddSrc),
                KeyBlitAndCheck(primary, sprite, &keyNarrowDest, &keyNarrowSrc),
                KeyBlitAndCheck(primary, mixed, &keyDest, &keyWhole),
                KeyBlitAndCheck(primary, mixed, &keyOddDest, &keyOddSrc));
        for (f = 0; f < 3; f++) {
            YuvNote("  %.4s:\n", (const char *)&formats[f]);
            YuvBlitAndCheck(primary, yuv[f], formats[f], "1:1 from (1,1)", &yuvOddDest, &yuvOddSrc);
            YuvBlitAndCheck(primary, yuv[f], formats[f], "1:1 11x4 from (3,0)", &yuvShortDest, &yuvShortSrc);
            YuvBlitAndCheck(primary, yuv[f], formats[f], "shrunk to 500x333", &yuvShrinkDest, &yuvWhole);
            YuvBlitAndCheck(primary, yuv[f], formats[f], "320x240 to 560x420", &yuvStretchDest,
                            &yuvStretchSrc);
        }
    }

    /* Timings: each workload scalar, then SSE2 (default threshold, or 0 for the small ones), twice. */
    ZeroMemory(timings, sizeof(timings));
    timings[0].name = "key sprite 320x240";
    timings[1].name = "key mixed 320x240";
    timings[2].name = "key 8x8, SSE2 from 0";
    timings[3].name = "key 24x24, SSE2 from 0";
    timings[4].name = "YUY2 1:1 720x480";
    timings[5].name = "YUY2 to 1080x720";
    timings[6].name = "YV12 1:1 720x480";
    timings[7].name = "YV12 to 1080x720";
    numTimings = 8;

    for (pass = 0; pass < 2; pass++) {
        for (t = 0; t < numTimings; t++) {
            for (simd = 0; simd < 2; simd++) {
                LPDIRECTDRAWSURFACE7 source = t == 1 ? mixed : t < 4 ? sprite : t < 6 ? yuv[0] : yuv[2];
                const RECT *dest = t < 4 ? &keyDest : (t & 1) ? &yuvStretchDest2 : &yuvOddDest;
                const RECT *src = t < 4 ? &keyWhole : &yuvWhole;
                RECT yuv11 = { 40, 320, 40 + YUV_WIDTH, 320 + YUV_HEIGHT };
                DWORD flags = DDBLT_WAIT | (t < 4 ? DDBLT_KEYSRC : 0);
                DWORD started;

                if (t >= 4 && !(t & 1)) {
                    dest = &yuv11;
                }
                if (t == 2 || t == 3) {
                    int size = t == 2 ? 8 : 24;
                    RECT smallSrc = { 0, 0, size, size };
                    RECT smallDest = { keyDest.left, keyDest.top, keyDest.left + size, keyDest.top + size };

                    SimdControl(simd, 0, &state);
                    timings[t].frames = SIMD_SMALL_FRAMES * repeat;
                    Sleep(200);
                    started = GetTickCount();
                    for (i = 0; i < timings[t].frames; i++) {
                        if (FAILED(IDirectDrawSurface7_Blt(primary, &smallDest, source, &smallSrc, flags,
                                                           NULL))) {
                            break;
                        }
                    }
                } else {
                    SimdControl(simd, original.MinPixels, &state);
                    timings[t].frames = (t < 4 ? SIMD_KEY_FRAMES : SIMD_YUV_FRAMES) * repeat;
                    Sleep(200);
                    started = GetTickCount();
                    for (i = 0; i < timings[t].frames; i++) {
                        if (FAILED(IDirectDrawSurface7_Blt(primary, (RECT *)dest, source, (RECT *)src, flags,
                                                           NULL))) {
                            break;
                        }
                    }
                }
                timings[t].ms[pass][simd] = GetTickCount() - started;
                if (i < timings[t].frames) {
                    YuvNote("  %s: Blt failed after %d frames\n", timings[t].name, i);
                }
            }
        }
    }

    SimdControl(original.Enabled, original.MinPixels, &state);
    YuvNote("timings, ms for the frames (scalar / SSE2, two passes), SSE2 fps and speed-up:\n");
    for (t = 0; t < numTimings; t++) {
        DWORD scalar = timings[t].ms[0][0] + timings[t].ms[1][0];
        DWORD sse2 = timings[t].ms[0][1] + timings[t].ms[1][1];

        YuvNote("  %-24s %5d  %5lu / %5lu, %5lu / %5lu  %6lu fps  %lu.%02lux\n", timings[t].name,
                timings[t].frames, timings[t].ms[0][0], timings[t].ms[0][1], timings[t].ms[1][0],
                timings[t].ms[1][1], sse2 ? timings[t].frames * 2000 / sse2 : 0,
                sse2 ? scalar / sse2 : 0, sse2 ? (scalar * 100 / sse2) % 100 : 0);
    }
    YuvNote("simd: %lu SSE2 blits in all; settings back to %s from %lu pixels\n", state.SimdBlits,
            state.Enabled ? "on" : "off", state.MinPixels);

    for (f = 0; f < 3; f++) {
        IDirectDrawSurface7_Release(yuv[f]);
    }
    IDirectDrawSurface7_Release(mixed);
    IDirectDrawSurface7_Release(sprite);

    RedrawWindow(NULL, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    Report("%s", g_yuvReport);
    Report("simd: done\n");
    return 0;
}

/* ---- "ddtest overlay": the overlay (DESIGN.md 12.6) ----------------------- */

#define OVERLAY_LEFT    800         /* to the right of the console window */
#define OVERLAY_TOP     60
#define OVERLAY_MARGIN  16          /* checked around the largest rectangle, for stray video */
#define OVERLAY_FRAMES  200

typedef struct _OVERLAY_TEST {
    LPDIRECTDRAWSURFACE7 primary;
    LPDIRECTDRAWSURFACE7 surface;
    DWORD fourCC;
    ULONG compositeOffset;
    RECT stage;                     /* the area painted and checked */
    RECT src;                       /* the overlay as last set */
    RECT dest;
    BOOL key;
} OVERLAY_TEST;

static BOOL
GetVideoMemory(
    VIOGPU_VIDEO_MEMORY *layout
    )
{
    HDC dc = GetDC(NULL);
    int result = ExtEscape(dc, VIOGPU_ESCAPE_GET_VIDEO_MEMORY, 0, NULL, sizeof(*layout), (LPSTR)layout);

    ReleaseDC(NULL, dc);
    return result > 0;
}

static LPDIRECTDRAWSURFACE7
CreateOverlay(
    LPDIRECTDRAW7 dd,
    DWORD width,
    DWORD height,
    DWORD fourCC,
    HRESULT *hr
    )
{
    LPDIRECTDRAWSURFACE7 surface = NULL;
    DDSURFACEDESC2 desc;

    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
    desc.dwWidth = width;
    desc.dwHeight = height;
    desc.ddsCaps.dwCaps = DDSCAPS_OVERLAY | DDSCAPS_VIDEOMEMORY;
    desc.ddpfPixelFormat.dwSize = sizeof(DDPIXELFORMAT);
    desc.ddpfPixelFormat.dwFlags = DDPF_FOURCC;
    desc.ddpfPixelFormat.dwFourCC = fourCC;
    *hr = IDirectDraw7_CreateSurface(dd, &desc, &surface, NULL);
    return SUCCEEDED(*hr) ? surface : NULL;
}

/*
 * Paint the stage on the primary through a lock, as a video renderer paints
 * its window: mostly the key colour, with 24-pixel blocks of other colours
 * and a one-pixel white diagonal, which the video must not cover.
 */
static BOOL
PaintStage(
    const OVERLAY_TEST *t
    )
{
    DDSURFACEDESC2 desc;
    LONG x;
    LONG y;

    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    if (FAILED(IDirectDrawSurface7_Lock(t->primary, (RECT *)&t->stage, &desc,
                                        DDLOCK_WAIT | DDLOCK_WRITEONLY | DDLOCK_SURFACEMEMORYPTR, NULL))) {
        return FALSE;
    }
    for (y = t->stage.top; y < t->stage.bottom; y++) {
        DWORD *row = (DWORD *)((BYTE *)desc.lpSurface + (y - t->stage.top) * desc.lPitch);

        for (x = t->stage.left; x < t->stage.right; x++) {
            DWORD color = COLOR_KEY;

            if ((x / 24 + y / 24) % 3 == 0) {
                color = 0x00203000 | (DWORD)((x * 5 + y * 3) & 0xFF);
            } else if ((x - y) % 97 == 0) {
                color = 0x00FFFFFF;
            }
            row[x - t->stage.left] = color;
        }
    }
    IDirectDrawSurface7_Unlock(t->primary, (RECT *)&t->stage);
    return TRUE;
}

/*
 * Compare the composite region with what it should hold over the whole
 * stage: the primary's pixel, except inside the overlay's rectangle where
 * the primary has the key (or anywhere inside it without a key), which must
 * be the video sampled the way the driver samples. The composite region is
 * reached through the application's mapping of video memory, which starts
 * at the primary. Returns the number of wrong pixels, or -1.
 */
static int
CheckOverlay(
    const OVERLAY_TEST *t
    )
{
    DWORD stepX = ((DWORD)(t->src.right - t->src.left) << 16) / (DWORD)(t->dest.right - t->dest.left);
    DWORD stepY = ((DWORD)(t->src.bottom - t->src.top) << 16) / (DWORD)(t->dest.bottom - t->dest.top);
    DDSURFACEDESC2 desc;
    const BYTE *primaryBits;
    const BYTE *compositeBits;
    int wrong = 0;
    LONG x;
    LONG y;

    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    if (FAILED(IDirectDrawSurface7_Lock(t->primary, NULL, &desc,
                                        DDLOCK_WAIT | DDLOCK_READONLY | DDLOCK_SURFACEMEMORYPTR, NULL))) {
        return -1;
    }
    primaryBits = (const BYTE *)desc.lpSurface;
    compositeBits = primaryBits + t->compositeOffset;

    for (y = t->stage.top; y < t->stage.bottom; y++) {
        const DWORD *primaryRow = (const DWORD *)(primaryBits + y * desc.lPitch);
        const DWORD *compositeRow = (const DWORD *)(compositeBits + y * desc.lPitch);

        for (x = t->stage.left; x < t->stage.right; x++) {
            DWORD expected = primaryRow[x] & 0x00FFFFFF;

            if (x >= t->dest.left && x < t->dest.right && y >= t->dest.top && y < t->dest.bottom &&
                (!t->key || expected == COLOR_KEY)) {
                DWORD fx = ((DWORD)t->src.left << 16) + stepX / 2 + (DWORD)(x - t->dest.left) * stepX;
                DWORD fy = ((DWORD)t->src.top << 16) + stepY / 2 + (DWORD)(y - t->dest.top) * stepY;

                expected = YuvExpected(t->fourCC, fx >> 16, fy >> 16);
            }
            if ((compositeRow[x] & 0x00FFFFFF) != expected) {
                wrong++;
            }
        }
    }
    IDirectDrawSurface7_Unlock(t->primary, NULL);
    return wrong;
}

static void
OverlayNoteCheck(
    const OVERLAY_TEST *t,
    const char *name
    )
{
    YuvNote("  %-30s %d of %ld pixels wrong\n", name, CheckOverlay(t),
            (t->stage.right - t->stage.left) * (t->stage.bottom - t->stage.top));
}

/* UpdateOverlay with the colour key as an override, or without a key, then check. */
static void
OverlayShow(
    OVERLAY_TEST *t,
    const char *name,
    const RECT *src,
    const RECT *dest,
    BOOL key
    )
{
    DDOVERLAYFX fx;
    HRESULT hr;

    ZeroMemory(&fx, sizeof(fx));
    fx.dwSize = sizeof(fx);
    fx.dckDestColorkey.dwColorSpaceLowValue = COLOR_KEY;
    fx.dckDestColorkey.dwColorSpaceHighValue = COLOR_KEY;
    hr = IDirectDrawSurface7_UpdateOverlay(t->surface, (RECT *)src, t->primary, (RECT *)dest,
                                           DDOVER_SHOW | (key ? DDOVER_KEYDESTOVERRIDE : 0),
                                           key ? &fx : NULL);
    if (FAILED(hr)) {
        YuvNote("  %-30s UpdateOverlay failed: 0x%08lx\n", name, hr);
        return;
    }
    t->src = *src;
    t->dest = *dest;
    t->key = key;
    OverlayNoteCheck(t, name);
}

/* GDI fills a block of the stage, as a window drawn over the video would. */
static void
OverlayGdiFill(
    const RECT *block,
    COLORREF color
    )
{
    HDC dc = GetDC(NULL);
    HBRUSH brush = CreateSolidBrush(color);

    FillRect(dc, block, brush);
    GdiFlush();
    DeleteObject(brush);
    ReleaseDC(NULL, dc);
}

/*
 * For YUY2, UYVY and YV12: show an overlay surface over a stage painted
 * mostly in the key colour, and after each change check the composite
 * region the host is reading (DESIGN.md 12.6) pixel by pixel: 1:1 from an
 * odd corner, stretched, shrunk, moved, a new frame, GDI drawing over it and
 * painting the key back, no key, and the key set on the primary. Then show a
 * YUY2 overlay stretched for a host screenshot, and time frames through it
 * against frames blitted from an off-screen surface to the same rectangle.
 */
static int
Overlay(
    LPDIRECTDRAW7 dd,
    LPDIRECTDRAWSURFACE7 primary
    )
{
    static const DWORD formats[] = { FOURCC_YUY2, FOURCC_UYVY, FOURCC_YV12 };
    VIOGPU_VIDEO_MEMORY layout;
    VIOGPU_FLUSH_STATS before;
    VIOGPU_FLUSH_STATS after;
    DDSURFACEDESC2 screen;
    OVERLAY_TEST t;
    RECT whole = { 0, 0, YUV_WIDTH, YUV_HEIGHT };
    RECT oddSrc = { 1, 1, 321, 241 };
    RECT one;
    RECT stretch;
    RECT shrink;
    RECT moved;
    RECT block;
    LPDIRECTDRAWSURFACE7 offscreen;
    DDCOLORKEY key;
    BYTE *frames;
    BYTE *bits;
    LONG pitch;
    DWORD ms;
    HRESULT hr;
    int f;
    int i;

    InitClamp();
    g_yuvReport[0] = '\0';
    ZeroMemory(&t, sizeof(t));
    t.primary = primary;

    ZeroMemory(&screen, sizeof(screen));
    screen.dwSize = sizeof(screen);
    IDirectDrawSurface7_GetSurfaceDesc(primary, &screen);
    if (screen.dwWidth < OVERLAY_LEFT + 1080 + OVERLAY_MARGIN ||
        screen.dwHeight < OVERLAY_TOP + 720 + OVERLAY_MARGIN + 40) {
        Report("overlay: the screen is %lux%lu; use 1920x1080\n", screen.dwWidth, screen.dwHeight);
        return 1;
    }
    if (!GetVideoMemory(&layout) || layout.CompositeBytes == 0) {
        Report("overlay: the driver reports no composite region\n");
        return 1;
    }
    t.compositeOffset = layout.CompositeOffset;

    SetRect(&one, OVERLAY_LEFT, OVERLAY_TOP, OVERLAY_LEFT + 320, OVERLAY_TOP + 240);
    SetRect(&stretch, OVERLAY_LEFT, OVERLAY_TOP, OVERLAY_LEFT + 1080, OVERLAY_TOP + 720);
    SetRect(&shrink, OVERLAY_LEFT, OVERLAY_TOP, OVERLAY_LEFT + 500, OVERLAY_TOP + 333);
    moved = shrink;
    OffsetRect(&moved, 150, 100);
    SetRect(&block, moved.left + 50, moved.top + 50, moved.left + 150, moved.top + 130);
    SetRect(&t.stage, OVERLAY_LEFT - OVERLAY_MARGIN, OVERLAY_TOP - OVERLAY_MARGIN,
            stretch.right + OVERLAY_MARGIN, stretch.bottom + OVERLAY_MARGIN);
    YuvNote("overlay: composite region at 0x%lx, %lu bytes\n", layout.CompositeOffset,
            layout.CompositeBytes);

    for (f = 0; f < 3; f++) {
        t.fourCC = formats[f];
        t.surface = CreateOverlay(dd, YUV_WIDTH, YUV_HEIGHT, t.fourCC, &hr);
        if (t.surface == NULL) {
            YuvNote("%.4s: no overlay surface: 0x%08lx\n", (const char *)&t.fourCC, hr);
            continue;
        }
        YuvNote("%.4s: %dx%d overlay surface in %s\n", (const char *)&t.fourCC, YUV_WIDTH, YUV_HEIGHT,
                SurfacePlace(t.surface));
        g_yuvPhase = 0;
        if (!FillYuv(t.surface, t.fourCC) || !PaintStage(&t)) {
            YuvNote("  cannot lock the surface or the primary\n");
            IDirectDrawSurface7_Release(t.surface);
            continue;
        }

        OverlayShow(&t, "1:1 from (1,1), keyed", &oddSrc, &one, TRUE);
        OverlayShow(&t, "stretched to 1080x720", &whole, &stretch, TRUE);
        OverlayShow(&t, "shrunk to 500x333", &whole, &shrink, TRUE);

        hr = IDirectDrawSurface7_SetOverlayPosition(t.surface, moved.left, moved.top);
        if (FAILED(hr)) {
            YuvNote("  SetOverlayPosition failed: 0x%08lx\n", hr);
        } else {
            t.dest = moved;
            OverlayNoteCheck(&t, "moved by (150,100)");
        }

        /* A new frame arrives through a lock and unlock of the overlay surface. */
        g_yuvPhase = 40;
        FillYuv(t.surface, t.fourCC);
        OverlayNoteCheck(&t, "new frame");

        OverlayGdiFill(&block, RGB(0x40, 0x80, 0xC0));
        OverlayNoteCheck(&t, "GDI fills a block over it");
        OverlayGdiFill(&block, RGB(0xFF, 0x00, 0xFF));
        OverlayNoteCheck(&t, "GDI paints the key back");

        OverlayShow(&t, "no key", &whole, &moved, FALSE);

        /* The key as the primary's destination overlay key, not an override. */
        key.dwColorSpaceLowValue = COLOR_KEY;
        key.dwColorSpaceHighValue = COLOR_KEY;
        hr = IDirectDrawSurface7_SetColorKey(primary, DDCKEY_DESTOVERLAY, &key);
        if (SUCCEEDED(hr)) {
            hr = IDirectDrawSurface7_UpdateOverlay(t.surface, &whole, primary, &moved,
                                                   DDOVER_SHOW | DDOVER_KEYDEST, NULL);
        }
        if (FAILED(hr)) {
            YuvNote("  key on the primary: failed: 0x%08lx\n", hr);
        } else {
            t.key = TRUE;
            OverlayNoteCheck(&t, "key on the primary");
        }

        /*
         * The last one is released while shown, as a crashing player would
         * leave it; the next show only works if the driver let go of it.
         */
        if (f < 2) {
            hr = IDirectDrawSurface7_UpdateOverlay(t.surface, NULL, primary, NULL, DDOVER_HIDE, NULL);
            YuvNote("  hide: 0x%08lx\n", hr);
        } else {
            YuvNote("  released while shown\n");
        }
        IDirectDrawSurface7_Release(t.surface);
    }

    /* Show one for the host to see, then time frames through it. */
    frames = MakeVideoFrames();
    t.fourCC = FOURCC_YUY2;
    t.surface = CreateOverlay(dd, VIDEO_WIDTH, VIDEO_HEIGHT, FOURCC_YUY2, &hr);
    if (t.surface == NULL || frames == NULL || !PaintStage(&t)) {
        YuvNote("timing: cannot set up: 0x%08lx\n", hr);
    } else {
        g_yuvPhase = 0;
        FillYuv(t.surface, FOURCC_YUY2);
        OverlayShow(&t, "for the screenshot", &whole, &stretch, TRUE);
        Report("%s", g_yuvReport);
        g_yuvReport[0] = '\0';
        Report("overlay: YUY2 shown stretched to 1080x720 at (%d,%d); take a screenshot\n",
               OVERLAY_LEFT, OVERLAY_TOP);
        Sleep(PATHS_PAUSE_MS);

        Sleep(200);
        FlushControl(VIOGPU_HOLDOFF_KEEP, 3000, &before);
        ms = GetTickCount();
        for (i = 0; i < OVERLAY_FRAMES; i++) {
            bits = LockAll(t.surface, &pitch);
            if (bits == NULL) {
                break;
            }
            CopyYuy2(frames + (i % VIDEO_SOURCE_FRAMES) * VIDEO_WIDTH * VIDEO_HEIGHT * 2, bits, pitch);
            IDirectDrawSurface7_Unlock(t.surface, NULL);
        }
        ms = GetTickCount() - ms;
        FlushControl(VIOGPU_HOLDOFF_KEEP, ms, &after);
        YuvNote("timing: %d frames through the overlay to 1080x720 in %lu ms (%lu.%lu fps), "
                "%lu submits\n", i, ms, ms ? i * 1000 / ms : 0, ms ? (i * 10000 / ms) % 10 : 0,
                after.Submits - before.Submits);
        IDirectDrawSurface7_UpdateOverlay(t.surface, NULL, primary, NULL, DDOVER_HIDE, NULL);

        offscreen = CreateOffscreen(dd, VIDEO_WIDTH, VIDEO_HEIGHT, FOURCC_YUY2, DDSCAPS_VIDEOMEMORY);
        if (offscreen != NULL) {
            Sleep(200);
            FlushControl(VIOGPU_HOLDOFF_KEEP, 3001, &before);
            ms = GetTickCount();
            for (i = 0; i < OVERLAY_FRAMES; i++) {
                bits = LockAll(offscreen, &pitch);
                if (bits == NULL) {
                    break;
                }
                CopyYuy2(frames + (i % VIDEO_SOURCE_FRAMES) * VIDEO_WIDTH * VIDEO_HEIGHT * 2, bits, pitch);
                IDirectDrawSurface7_Unlock(offscreen, NULL);
                if (FAILED(IDirectDrawSurface7_Blt(primary, &stretch, offscreen, &whole, DDBLT_WAIT, NULL))) {
                    break;
                }
            }
            ms = GetTickCount() - ms;
            FlushControl(VIOGPU_HOLDOFF_KEEP, ms, &after);
            YuvNote("timing: %d frames blitted from a YUY2 surface to 1080x720 in %lu ms (%lu.%lu fps), "
                    "%lu submits\n", i, ms, ms ? i * 1000 / ms : 0, ms ? (i * 10000 / ms) % 10 : 0,
                    after.Submits - before.Submits);
            IDirectDrawSurface7_Release(offscreen);
        }
    }
    if (t.surface != NULL) {
        IDirectDrawSurface7_Release(t.surface);
    }
    free(frames);

    RedrawWindow(NULL, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    Report("%s", g_yuvReport);
    Report("overlay: done\n");
    return 0;
}

/* ---- "ddtest flip": flipping chains and the timing calls (DESIGN.md 12.7) ---- */

#define FLIP_MAX_BUFFERS    3
#define FLIP_TIMED_VSYNC    120
#define FLIP_TIMED_NOVSYNC  300
#define FLIP_TIMED_INTERVAL 60
#define FLIP_VBLANK_WAITS   60
#define FLIP_SCANLINES      2000

#ifndef DDERR_WASSTILLDRAWING
#define DDERR_WASSTILLDRAWING MAKE_DDHRESULT(540)
#endif
#ifndef DDERR_VERTICALBLANKINPROGRESS
#define DDERR_VERTICALBLANKINPROGRESS MAKE_DDHRESULT(537)
#endif

static const DWORD g_flipColors[FLIP_MAX_BUFFERS] = { 0x00C02020, 0x0020C020, 0x002020C0 };

static void
PumpMessages(
    void
    )
{
    MSG msg;

    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

/* The miniport's transfer source, or ~0 if the escape fails. */
static ULONG
HostSource(
    void
    )
{
    VIOGPU_FLUSH_STATS stats;

    return FlushControl(VIOGPU_HOLDOFF_KEEP, 0, &stats) ? stats.SourceOffset : 0xFFFFFFFF;
}

/* Where a surface's memory is, through a read-only lock; NULL if it cannot be locked. */
static BYTE *
SurfaceBits(
    LPDIRECTDRAWSURFACE7 surface
    )
{
    DDSURFACEDESC2 desc;

    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    if (FAILED(IDirectDrawSurface7_Lock(surface, NULL, &desc,
                                        DDLOCK_WAIT | DDLOCK_READONLY | DDLOCK_SURFACEMEMORYPTR, NULL))) {
        return NULL;
    }
    IDirectDrawSurface7_Unlock(surface, NULL);
    return (BYTE *)desc.lpSurface;
}

/* Fill a surface of the primary's format with one colour, or with colour bars. */
static BOOL
FillSurface(
    LPDIRECTDRAWSURFACE7 surface,
    DWORD width,
    DWORD height,
    DWORD color,
    BOOL bars
    )
{
    static const DWORD barColors[] = { 0x00FFFFFF, 0x00FFFF00, 0x0000FFFF, 0x0000FF00,
                                       0x00FF00FF, 0x00FF0000, 0x000000FF, 0x00000000 };
    LONG pitch;
    BYTE *bits = LockAll(surface, &pitch);
    DWORD x;
    DWORD y;

    if (bits == NULL) {
        return FALSE;
    }
    for (y = 0; y < height; y++) {
        DWORD *row = (DWORD *)(bits + y * pitch);

        for (x = 0; x < width; x++) {
            row[x] = bars ? barColors[x * 8 / width] ^ ((y / 64) & 1 ? 0x00404040 : 0) : color;
        }
    }
    IDirectDrawSurface7_Unlock(surface, NULL);
    return TRUE;
}

/* A flipping chain's surfaces from the front: each back buffer is attached to the one before. */
static int
GetChain(
    LPDIRECTDRAWSURFACE7 front,
    int count,
    LPDIRECTDRAWSURFACE7 *chain
    )
{
    DDSCAPS2 caps;
    int i;

    chain[0] = front;
    for (i = 1; i < count; i++) {
        ZeroMemory(&caps, sizeof(caps));
        caps.dwCaps = i == 1 ? DDSCAPS_BACKBUFFER : DDSCAPS_FLIP;
        if (FAILED(IDirectDrawSurface7_GetAttachedSurface(chain[i - 1], &caps, &chain[i]))) {
            return i;
        }
        IDirectDrawSurface7_Release(chain[i]);     /* the chain holds them; no extra references */
    }
    return count;
}

/* Time count flips with the given flags; returns the milliseconds and notes the rate. */
static void
TimeFlips(
    LPDIRECTDRAWSURFACE7 front,
    const char *name,
    int count,
    DWORD flags
    )
{
    VIOGPU_FLUSH_STATS before;
    VIOGPU_FLUSH_STATS after;
    DWORD ms;
    HRESULT hr = DD_OK;
    int i;

    FlushControl(VIOGPU_HOLDOFF_KEEP, 4000, &before);
    ms = GetTickCount();
    for (i = 0; i < count; i++) {
        hr = IDirectDrawSurface7_Flip(front, NULL, DDFLIP_WAIT | flags);
        if (FAILED(hr)) {
            break;
        }
    }
    ms = GetTickCount() - ms;
    FlushControl(VIOGPU_HOLDOFF_KEEP, ms, &after);
    YuvNote("  %-26s %d flips in %lu ms (%lu.%lu a second), %lu submits%s\n", name, i, ms,
            ms ? i * 1000 / ms : 0, ms ? (i * 10000 / ms) % 10 : 0, after.Submits - before.Submits,
            FAILED(hr) ? ", stopped by an error" : "");
}

/*
 * The primary chain in exclusive mode: after each flip the host must read
 * the front surface's memory and that memory must hold what was drawn into
 * the buffer that came to the front; a flip with vertical sync is pending
 * until the faked blank and blocks writes to the buffer it left; flip rates
 * with sync, without and every other blank; the timing calls; a host
 * screenshot of a back buffer on the screen; and GDI's buffer shown again
 * after FlipToGDISurface and after leaving exclusive mode.
 */
static void
FlipPrimary(
    LPDIRECTDRAW7 dd
    )
{
    LPDIRECTDRAWSURFACE7 front = NULL;
    LPDIRECTDRAWSURFACE7 chain[FLIP_MAX_BUFFERS];
    DDSURFACEDESC2 desc;
    HWND hwnd;
    BYTE *base;
    BYTE *bits;
    BYTE *oldFront;
    DWORD width;
    DWORD height;
    DWORD ms;
    DWORD line;
    DWORD maxLine = 0;
    BOOL inBlank;
    ULONG source = 0xFFFFFFFF;
    HRESULT hr;
    int buffers;
    int wrong = 0;
    int blank = 0;
    int i;
    int k;

    hwnd = CreateWindowExA(WS_EX_TOPMOST, "STATIC", "ddtest flip", WS_POPUP | WS_VISIBLE, 0, 0,
                           GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
                           NULL, NULL, GetModuleHandleA(NULL), NULL);
    hr = IDirectDraw7_SetCooperativeLevel(dd, hwnd, DDSCL_EXCLUSIVE | DDSCL_FULLSCREEN);
    if (FAILED(hr)) {
        YuvNote("flip: exclusive mode refused: 0x%08lx\n", hr);
        DestroyWindow(hwnd);
        return;
    }
    PumpMessages();

    /* Triple buffering if the heap holds it, else double. */
    for (buffers = FLIP_MAX_BUFFERS; buffers >= 2 && front == NULL; buffers--) {
        ZeroMemory(&desc, sizeof(desc));
        desc.dwSize = sizeof(desc);
        desc.dwFlags = DDSD_CAPS | DDSD_BACKBUFFERCOUNT;
        desc.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE | DDSCAPS_FLIP | DDSCAPS_COMPLEX | DDSCAPS_VIDEOMEMORY;
        desc.dwBackBufferCount = buffers - 1;
        hr = IDirectDraw7_CreateSurface(dd, &desc, &front, NULL);
        if (FAILED(hr)) {
            YuvNote("flip: primary chain of %d refused: 0x%08lx\n", buffers, hr);
            front = NULL;
        }
    }
    buffers++;
    if (front == NULL) {
        goto Done;
    }
    buffers = GetChain(front, buffers, chain);
    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    IDirectDrawSurface7_GetSurfaceDesc(front, &desc);
    width = desc.dwWidth;
    height = desc.dwHeight;

    /* Before any flip the front is GDI's buffer, at the start of video memory. */
    base = SurfaceBits(front);
    YuvNote("flip: primary chain of %d, %lux%lu; source before flipping 0x%lx\n", buffers, width,
            height, HostSource());
    for (i = 0; i < buffers; i++) {
        bits = SurfaceBits(chain[i]);
        YuvNote("  buffer %d: %s, offset 0x%lx\n", i, SurfacePlace(chain[i]),
                bits != NULL && base != NULL ? (ULONG)(bits - base) : 0xFFFFFFFF);
        FillSurface(chain[i], width, height, g_flipColors[i], FALSE);
    }

    /* Rotation: after k flips the front has the memory first drawn as buffer k mod n. */
    for (k = 1; k <= 2 * buffers; k++) {
        hr = IDirectDrawSurface7_Flip(front, NULL, DDFLIP_WAIT);
        bits = SurfaceBits(front);
        source = HostSource();
        if (FAILED(hr) || bits == NULL || base == NULL || source != (ULONG)(bits - base) ||
            *(DWORD *)bits != g_flipColors[k % buffers]) {
            wrong++;
            YuvNote("  flip %d: 0x%08lx, front at 0x%lx holds %06lx, host reads 0x%lx\n", k, hr,
                    bits != NULL && base != NULL ? (ULONG)(bits - base) : 0xFFFFFFFF,
                    bits != NULL ? *(DWORD *)bits & 0x00FFFFFF : 0, source);
        }
    }
    YuvNote("  %d flips: %d with the host not on the front buffer or the wrong memory there\n",
            2 * buffers, wrong);

    /* Pacing: a flip just after a blank ends is pending for most of a frame. */
    oldFront = SurfaceBits(front);
    IDirectDraw7_WaitForVerticalBlank(dd, DDWAITVB_BLOCKEND, NULL);
    hr = IDirectDrawSurface7_Flip(front, NULL, DDFLIP_WAIT);
    {
        HRESULT status = IDirectDrawSurface7_GetFlipStatus(front, DDGFS_ISFLIPDONE);
        HRESULT lock = E_FAIL;
        HRESULT fill = E_FAIL;
        HRESULT later;
        DDBLTFX fx;
        int left = -1;

        /* Which surface has the memory just left. */
        for (i = 1; i < buffers; i++) {
            if (SurfaceBits(chain[i]) == oldFront) {
                left = i;
            }
        }
        if (left > 0) {
            ZeroMemory(&desc, sizeof(desc));
            desc.dwSize = sizeof(desc);
            lock = IDirectDrawSurface7_Lock(chain[left], NULL, &desc,
                                            DDLOCK_DONOTWAIT | DDLOCK_WRITEONLY | DDLOCK_SURFACEMEMORYPTR,
                                            NULL);
            if (SUCCEEDED(lock)) {
                IDirectDrawSurface7_Unlock(chain[left], NULL);
            }
            ZeroMemory(&fx, sizeof(fx));
            fx.dwSize = sizeof(fx);
            fx.dwFillColor = g_flipColors[0];
            fill = IDirectDrawSurface7_Blt(chain[left], NULL, NULL, NULL,
                                           DDBLT_COLORFILL | DDBLT_DONOTWAIT, &fx);
        }
        Sleep(40);
        later = IDirectDrawSurface7_GetFlipStatus(front, DDGFS_ISFLIPDONE);
        YuvNote("  pacing: flip 0x%08lx; at once: flip status %s, lock of buffer %d %s, fill %s; "
                "40 ms later: flip status %s\n", hr,
                status == DDERR_WASSTILLDRAWING ? "pending" : (status == DD_OK ? "done" : "error"),
                left, lock == DDERR_WASSTILLDRAWING ? "refused" : (SUCCEEDED(lock) ? "allowed" : "error"),
                fill == DDERR_WASSTILLDRAWING ? "refused" : (SUCCEEDED(fill) ? "allowed" : "error"),
                later == DD_OK ? "done" : "pending or error");
    }

    TimeFlips(front, "vertical sync", FLIP_TIMED_VSYNC, 0);
    TimeFlips(front, "no vertical sync", FLIP_TIMED_NOVSYNC, DDFLIP_NOVSYNC);
    TimeFlips(front, "every other blank", FLIP_TIMED_INTERVAL, DDFLIP_INTERVAL2);

    /* The timing calls. */
    ms = GetTickCount();
    for (i = 0; i < FLIP_VBLANK_WAITS; i++) {
        IDirectDraw7_WaitForVerticalBlank(dd, DDWAITVB_BLOCKBEGIN, NULL);
    }
    ms = GetTickCount() - ms;
    IDirectDraw7_WaitForVerticalBlank(dd, DDWAITVB_BLOCKBEGIN, NULL);
    IDirectDraw7_GetVerticalBlankStatus(dd, &inBlank);
    for (i = 0; i < FLIP_SCANLINES; i++) {
        hr = IDirectDraw7_GetScanLine(dd, &line);
        if (hr == DDERR_VERTICALBLANKINPROGRESS) {
            blank++;
        } else if (SUCCEEDED(hr) && line > maxLine) {
            maxLine = line;
        }
    }
    YuvNote("  timing: %d waits for the blank in %lu ms; in the blank right after one: %s; "
            "%d of %d scan-line reads in the blank, highest line %lu\n", FLIP_VBLANK_WAITS, ms,
            inBlank ? "yes" : "no", blank, FLIP_SCANLINES, maxLine);

    /* Colour bars in a back buffer, flipped to the front for the host to show. */
    FillSurface(chain[1], width, height, 0, TRUE);
    IDirectDrawSurface7_Flip(front, NULL, DDFLIP_WAIT);
    bits = SurfaceBits(front);
    Report("%s", g_yuvReport);
    g_yuvReport[0] = '\0';
    Report("flip: colour bars at offset 0x%lx, host reads 0x%lx; take a screenshot\n",
           bits != NULL && base != NULL ? (ULONG)(bits - base) : 0xFFFFFFFF, HostSource());
    Sleep(PATHS_PAUSE_MS);

    hr = IDirectDraw7_FlipToGDISurface(dd);
    bits = SurfaceBits(front);
    YuvNote("  FlipToGDISurface 0x%08lx: front at 0x%lx, host reads 0x%lx\n", hr,
            bits != NULL && base != NULL ? (ULONG)(bits - base) : 0xFFFFFFFF, HostSource());

    /*
     * Flip away from GDI's buffer again, ending on a back buffer, then
     * release the chain and leave exclusive mode without flipping back.
     */
    for (k = 0; k < 3; k++) {
        hr = IDirectDrawSurface7_Flip(front, NULL, DDFLIP_WAIT);
        bits = SurfaceBits(front);
        source = HostSource();
        YuvNote("  flip after it 0x%08lx: front at 0x%lx holds %06lx, host reads 0x%lx\n", hr,
                bits != NULL && base != NULL ? (ULONG)(bits - base) : 0xFFFFFFFF,
                bits != NULL ? *(DWORD *)bits & 0x00FFFFFF : 0, source);
    }
    IDirectDrawSurface7_Release(front);

Done:
    hr = IDirectDraw7_SetCooperativeLevel(dd, NULL, DDSCL_NORMAL);
    YuvNote("  host read 0x%lx before the chain was released; after leaving exclusive mode "
            "(0x%08lx) 0x%lx\n", source, hr, HostSource());
    DestroyWindow(hwnd);
    PumpMessages();
}

/*
 * An overlay flipping chain of three for each format: every buffer holds the
 * pattern at another phase, and after each flip the composite region must
 * hold the buffer that came to the front. Then a new frame drawn into the
 * back buffer and flipped in, and the overlay flip rate.
 */
static void
FlipOverlay(
    LPDIRECTDRAW7 dd,
    LPDIRECTDRAWSURFACE7 primary
    )
{
    static const DWORD formats[] = { FOURCC_YUY2, FOURCC_UYVY, FOURCC_YV12 };
    LPDIRECTDRAWSURFACE7 chain[FLIP_MAX_BUFFERS];
    VIOGPU_VIDEO_MEMORY layout;
    DDSURFACEDESC2 screen;
    DDSURFACEDESC2 desc;
    OVERLAY_TEST t;
    RECT whole = { 0, 0, YUV_WIDTH, YUV_HEIGHT };
    RECT stretch;
    char name[40];
    HRESULT hr;
    int buffers;
    int f;
    int i;
    int k;

    ZeroMemory(&screen, sizeof(screen));
    screen.dwSize = sizeof(screen);
    IDirectDrawSurface7_GetSurfaceDesc(primary, &screen);
    if (screen.dwWidth < OVERLAY_LEFT + 1080 + OVERLAY_MARGIN ||
        screen.dwHeight < OVERLAY_TOP + 720 + OVERLAY_MARGIN ||
        !GetVideoMemory(&layout) || layout.CompositeBytes == 0) {
        YuvNote("flip: overlay chains need 1920x1080 and a composite region; skipped\n");
        return;
    }
    ZeroMemory(&t, sizeof(t));
    t.primary = primary;
    t.compositeOffset = layout.CompositeOffset;
    SetRect(&stretch, OVERLAY_LEFT, OVERLAY_TOP, OVERLAY_LEFT + 1080, OVERLAY_TOP + 720);
    SetRect(&t.stage, OVERLAY_LEFT - OVERLAY_MARGIN, OVERLAY_TOP - OVERLAY_MARGIN,
            stretch.right + OVERLAY_MARGIN, stretch.bottom + OVERLAY_MARGIN);

    for (f = 0; f < 3; f++) {
        t.fourCC = formats[f];
        ZeroMemory(&desc, sizeof(desc));
        desc.dwSize = sizeof(desc);
        desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT | DDSD_BACKBUFFERCOUNT;
        desc.dwWidth = YUV_WIDTH;
        desc.dwHeight = YUV_HEIGHT;
        desc.dwBackBufferCount = FLIP_MAX_BUFFERS - 1;
        desc.ddsCaps.dwCaps = DDSCAPS_OVERLAY | DDSCAPS_FLIP | DDSCAPS_COMPLEX | DDSCAPS_VIDEOMEMORY;
        desc.ddpfPixelFormat.dwSize = sizeof(DDPIXELFORMAT);
        desc.ddpfPixelFormat.dwFlags = DDPF_FOURCC;
        desc.ddpfPixelFormat.dwFourCC = t.fourCC;
        t.surface = NULL;
        hr = IDirectDraw7_CreateSurface(dd, &desc, &t.surface, NULL);
        if (FAILED(hr)) {
            YuvNote("%.4s: no overlay chain: 0x%08lx\n", (const char *)&t.fourCC, hr);
            continue;
        }
        buffers = GetChain(t.surface, FLIP_MAX_BUFFERS, chain);
        YuvNote("%.4s: overlay chain of %d in %s\n", (const char *)&t.fourCC, buffers,
                SurfacePlace(t.surface));
        for (i = 0; i < buffers; i++) {
            g_yuvPhase = 40 * i;
            FillYuv(chain[i], t.fourCC);
        }
        if (!PaintStage(&t)) {
            YuvNote("  cannot paint the stage\n");
            IDirectDrawSurface7_Release(t.surface);
            continue;
        }

        g_yuvPhase = 0;
        OverlayShow(&t, "shown, buffer 0", &whole, &stretch, TRUE);
        for (k = 1; k <= buffers + 1; k++) {
            hr = IDirectDrawSurface7_Flip(t.surface, NULL, DDFLIP_WAIT);
            g_yuvPhase = 40 * (k % buffers);
            wsprintfA(name, "flip %d (0x%08lx)", k, hr);
            OverlayNoteCheck(&t, name);
        }

        /* A new frame, the way a player makes one: drawn into the back buffer, then flipped in. */
        g_yuvPhase = 120;
        FillYuv(chain[1], t.fourCC);
        hr = IDirectDrawSurface7_Flip(t.surface, NULL, DDFLIP_WAIT);
        wsprintfA(name, "new frame flipped in (0x%08lx)", hr);
        OverlayNoteCheck(&t, name);

        if (f == 0) {
            TimeFlips(t.surface, "overlay, vertical sync", FLIP_TIMED_VSYNC, 0);
            TimeFlips(t.surface, "overlay, no vertical sync", FLIP_TIMED_NOVSYNC, DDFLIP_NOVSYNC);
        }
        IDirectDrawSurface7_UpdateOverlay(t.surface, NULL, primary, NULL, DDOVER_HIDE, NULL);
        IDirectDrawSurface7_Release(t.surface);
    }
}

static int
Flip(
    LPDIRECTDRAW7 dd
    )
{
    LPDIRECTDRAWSURFACE7 primary = NULL;
    DDSURFACEDESC2 desc;
    HRESULT hr;

    InitClamp();
    g_yuvReport[0] = '\0';
    FlipPrimary(dd);

    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS;
    desc.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE;
    hr = IDirectDraw7_CreateSurface(dd, &desc, &primary, NULL);
    if (FAILED(hr)) {
        YuvNote("flip: no primary for the overlay chains: 0x%08lx\n", hr);
    } else {
        FlipOverlay(dd, primary);
        IDirectDrawSurface7_Release(primary);
    }

    RedrawWindow(NULL, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    Report("%s", g_yuvReport);
    Report("flip: done\n");
    return 0;
}

/* ---- "ddtest source": the transfer-source offset (DESIGN.md 12.10 item 4) --- */

static BOOL
SetSource(
    ULONG offset
    )
{
    HDC dc = GetDC(NULL);
    int result = ExtEscape(dc, VIOGPU_ESCAPE_SET_SOURCE, sizeof(offset), (LPCSTR)&offset, 0, NULL);

    ReleaseDC(NULL, dc);
    return result > 0;
}

/*
 * Fill a screen-sized video-memory surface with colour bars, point the host
 * at it, wait, and point it back at the primary. A host screenshot taken in
 * the first wait shows the bars, one taken in the second the desktop. Needs
 * a checked display driver, which is the only one with the escape.
 */
static int
Source(
    LPDIRECTDRAW7 dd,
    LPDIRECTDRAWSURFACE7 primary
    )
{
    static const DWORD bars[] = { 0x00FFFFFF, 0x00FFFF00, 0x0000FFFF, 0x0000FF00,
                                  0x00FF00FF, 0x00FF0000, 0x000000FF, 0x00000000 };
    LPDIRECTDRAWSURFACE7 back;
    DDSURFACEDESC2 screen;
    DDSURFACEDESC2 desc;
    BYTE *primaryBits;
    BYTE *backBits;
    ULONG offset;
    DWORD x;
    DWORD y;

    ZeroMemory(&screen, sizeof(screen));
    screen.dwSize = sizeof(screen);
    IDirectDrawSurface7_GetSurfaceDesc(primary, &screen);

    back = CreateOffscreen(dd, screen.dwWidth, screen.dwHeight, 0, DDSCAPS_VIDEOMEMORY);
    if (back == NULL) {
        Report("source: no screen-sized surface in video memory\n");
        return 1;
    }

    /* Both are in the one mapping of video memory, so the difference is the offset. */
    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    if (FAILED(IDirectDrawSurface7_Lock(primary, NULL, &desc,
                                        DDLOCK_WAIT | DDLOCK_READONLY | DDLOCK_SURFACEMEMORYPTR,
                                        NULL))) {
        Report("source: cannot lock the primary\n");
        return 1;
    }
    primaryBits = (BYTE *)desc.lpSurface;
    IDirectDrawSurface7_Unlock(primary, NULL);

    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    if (FAILED(IDirectDrawSurface7_Lock(back, NULL, &desc,
                                        DDLOCK_WAIT | DDLOCK_WRITEONLY | DDLOCK_SURFACEMEMORYPTR,
                                        NULL))) {
        Report("source: cannot lock the surface\n");
        return 1;
    }
    backBits = (BYTE *)desc.lpSurface;
    offset = (ULONG)(backBits - primaryBits);
    Report("source: surface %lux%lu, pitch %ld (screen pitch %ld), offset 0x%lx\n",
           desc.dwWidth, desc.dwHeight, desc.lPitch, screen.lPitch, offset);
    for (y = 0; y < desc.dwHeight; y++) {
        DWORD *row = (DWORD *)(backBits + y * desc.lPitch);

        for (x = 0; x < desc.dwWidth; x++) {
            row[x] = bars[x * 8 / desc.dwWidth] ^ ((y / 64) & 1 ? 0x00404040 : 0);
        }
    }
    IDirectDrawSurface7_Unlock(back, NULL);

    if (desc.lPitch != screen.lPitch) {
        Report("source: the pitches differ, so the host would show it skewed; not trying\n");
        IDirectDrawSurface7_Release(back);
        return 1;
    }

    Report("source: set to 0x%lx: %s; take the first screenshot\n", offset,
           SetSource(offset) ? "accepted" : "refused");
    Sleep(PATHS_PAUSE_MS);
    Report("source: set to 0: %s; take the second screenshot\n", SetSource(0) ? "accepted" : "refused");
    Sleep(PATHS_PAUSE_MS);

    IDirectDrawSurface7_Release(back);
    return 0;
}

/* The driver's DirectDraw capabilities, as an application sees them. */
static void
ReportCaps(
    LPDIRECTDRAW7 dd
    )
{
    DDCAPS halCaps;
    DDCAPS helCaps;
    DWORD codes[16];
    DWORD numCodes = 16;
    DWORD i;
    HRESULT hr;

    ZeroMemory(&halCaps, sizeof(halCaps));
    halCaps.dwSize = sizeof(halCaps);
    ZeroMemory(&helCaps, sizeof(helCaps));
    helCaps.dwSize = sizeof(helCaps);
    hr = IDirectDraw7_GetCaps(dd, &halCaps, &helCaps);
    Report("GetCaps: 0x%08lx, driver caps 0x%08lx%s, caps2 0x%08lx, colour key 0x%08lx, "
           "FX 0x%08lx\n", hr, halCaps.dwCaps,
           (halCaps.dwCaps & DDCAPS_NOHARDWARE) ? " (NOHARDWARE)" : "", halCaps.dwCaps2,
           halCaps.dwCKeyCaps, halCaps.dwFXCaps);
    Report("GetCaps: video memory %lu total, %lu free; surface caps 0x%08lx; overlays %lu\n",
           halCaps.dwVidMemTotal, halCaps.dwVidMemFree, halCaps.ddsCaps.dwCaps,
           halCaps.dwMaxVisibleOverlays);

    if (SUCCEEDED(IDirectDraw7_GetFourCCCodes(dd, &numCodes, codes))) {
        Report("FourCC codes: %lu", numCodes);
        for (i = 0; i < numCodes && i < 16; i++) {
            Report(" %.4s", (const char *)&codes[i]);
        }
        Report("\n");
    }
}

int __cdecl
main(
    int argc,
    char **argv
    )
{
    BOOL bench = argc > 1 && lstrcmpiA(argv[1], "bench") == 0;
    BOOL framesMode = argc > 1 && lstrcmpiA(argv[1], "frames") == 0;
    BOOL sourceMode = argc > 1 && lstrcmpiA(argv[1], "source") == 0;
    BOOL yuvMode = argc > 1 && lstrcmpiA(argv[1], "yuv") == 0;
    BOOL simdMode = argc > 1 && lstrcmpiA(argv[1], "simd") == 0;
    BOOL overlayMode = argc > 1 && lstrcmpiA(argv[1], "overlay") == 0;
    BOOL flipMode = argc > 1 && lstrcmpiA(argv[1], "flip") == 0;
    BOOL burst = argc > 1 && lstrcmpiA(argv[1], "burst") == 0;
    BOOL paths = argc > 1 && lstrcmpiA(argv[1], "paths") == 0;
    BOOL callsMode = argc > 1 && lstrcmpiA(argv[1], "calls") == 0;
    BOOL stressMode = argc > 1 && lstrcmpiA(argv[1], "stress") == 0;
    BOOL pointerMode = argc > 1 && lstrcmpiA(argv[1], "pointer") == 0;
    BOOL ioctlMode = argc > 1 && lstrcmpiA(argv[1], "ioctl") == 0;
    DWORD started;
    int cycle;
    LPDIRECTDRAW7 dd = NULL;
    LPDIRECTDRAWSURFACE7 primary = NULL;
    DDSURFACEDESC2 desc;
    RECT block = { 100, 100, 420, 300 };
    HRESULT hr;
    int x;
    int y;

    g_log = fopen("C:\\ddtest.log", "w");

    if ((bench || simdMode || callsMode || stressMode || pointerMode || ioctlMode) && TuningRefused()) {
        if (g_log != NULL) {
            fclose(g_log);
        }
        return 1;
    }

    if (callsMode) {
        int result = Calls(argc > 2 && atoi(argv[2]) > 0 ? (DWORD)atoi(argv[2]) : 20000);

        Sleep(60000);
        if (g_log != NULL) {
            fclose(g_log);
        }
        return result;
    }

    if (ioctlMode) {
        int result = IoctlTiming(argc > 2 && atoi(argv[2]) > 0 ? (DWORD)atoi(argv[2]) : 2000);

        if (g_log != NULL) {
            fclose(g_log);
        }
        return result;
    }

    if (pointerMode) {
        int result = Pointer(argc > 2 && atoi(argv[2]) > 0 ? (DWORD)atoi(argv[2]) : 4000);

        if (g_log != NULL) {
            fclose(g_log);
        }
        return result;
    }

    if (stressMode) {
        int result = Stress(argc > 2 && atoi(argv[2]) > 0 ? atoi(argv[2]) : STRESS_ROUNDS);

        if (g_log != NULL) {
            fclose(g_log);
        }
        return result;
    }

    hr = DirectDrawCreateEx(NULL, (void **)&dd, &IID_IDirectDraw7, NULL);
    if (FAILED(hr)) {
        Report("DirectDrawCreateEx failed: 0x%08lx\n", hr);
        return 1;
    }

    ReportCaps(dd);

    /* Flip sets its own cooperative levels and creates its own primaries. */
    if (flipMode) {
        int result = Flip(dd);

        Sleep(60000);
        IDirectDraw7_Release(dd);
        if (g_log != NULL) {
            fclose(g_log);
        }
        return result;
    }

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

    if (bench || framesMode || sourceMode || yuvMode || simdMode || overlayMode) {
        int result = bench ? Bench(primary, argc > 2 ? (ULONG)atoi(argv[2]) : 1)
                   : framesMode ? Frames(dd, primary, argc > 2 && lstrcmpiA(argv[2], "app") == 0)
                   : yuvMode ? Yuv(dd, primary)
                   : simdMode ? Simd(dd, primary, argc > 2 && atoi(argv[2]) > 1 ? atoi(argv[2]) : 1)
                   : overlayMode ? Overlay(dd, primary)
                   : Source(dd, primary);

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
