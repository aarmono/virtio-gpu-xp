/*
 * gfxbench.exe - a display benchmark that any XP display driver can run, for
 * comparing this driver with QXL and a VESA driver on the same QEMU guest.
 *
 *     gfxbench [width height] [seconds] [passes]
 *
 * It uses only GDI and DirectDraw calls that every display driver serves to
 * draw. The one exception is in latency mode: if the driver answers
 * QUERYESCSUPPORT for this driver's flush-control escape, gfxbench reads the
 * flush counters around each trial and, if asked, sets the flush hold-off
 * (DESIGN.md section 8). Other drivers are not sent that escape, so they
 * draw exactly as before. With width and height it sets that mode at
 * 32bpp for the run (default: keep the current mode). Each workload runs for
 * `seconds` (default 5), and the whole set `passes` times (default 3), timed
 * with the performance counter.
 *
 * Every frame of every workload ends by drawing a marker: a 128x8 strip of
 * black and white cells near the top left of the screen that encodes the
 * workload and a frame counter. A VNC client on the host (scripts\vncmarker.cs)
 * decodes the strip from each update QEMU sends, so it can count how many of
 * the frames drawn reached the host's display. Between workloads the marker
 * keeps changing (workload 15, "idle"); that keeps QEMU's VNC refresh timer at
 * its fastest rate, which it otherwise slows down while the screen is still.
 *
 * Results go to stdout, C:\gfxbench.log and COM1, one line each, so the host
 * collects them with QEMU's "-serial file:...". The lines are:
 *
 *     GFXBENCH mode=WxHxBPP seconds=S passes=P
 *     DRIVER <the display adapter's name>
 *     DDRAW ...           what DirectDraw offers, or why it is unavailable
 *     RESULT pass=P id=N workload=NAME frames=F ops=O ms=T fps=X opsps=Y [failed]
 *     SKIP pass=P id=N workload=NAME reason=...
 *     DONE
 *
 * The marker's 32 cells, most significant first: 4 sync bits (1011), the
 * workload id (4 bits), the frame counter (16 bits, wrapping) and a check
 * byte, (counter low ^ counter high ^ id * 17 ^ 0xA5). The host drops strips
 * that fail the check, which happens when it reads one half drawn.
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

#define MARKER_X        16
#define MARKER_Y        12
#define MARKER_CELLS    32
#define MARKER_CELL_W   4
#define MARKER_W        (MARKER_CELLS * MARKER_CELL_W)
#define MARKER_H        8
#define CONTENT_TOP     32          /* workloads draw below the marker band */
#define IDLE_WORKLOAD   15

#define TEXT_OPS        40
#define FILL_OPS        20
#define LINE_OPS        50
#define BLIT_W          320
#define BLIT_H          240
#define READ_SIZE       256

static FILE *g_log;
static HANDLE g_serial = INVALID_HANDLE_VALUE;
static DWORD g_idleCounter;
static DWORD g_markerPixels[MARKER_W * MARKER_H];

static void
Report(
    const char *format,
    ...
    )
{
    char line[512];
    va_list args;
    int length;
    DWORD written;

    va_start(args, format);
    length = _vsnprintf(line, sizeof(line) - 1, format, args);
    va_end(args);
    if (length < 0) {
        length = sizeof(line) - 1;
    }
    line[length] = '\0';

    fputs(line, stdout);
    if (g_log != NULL) {
        fputs(line, g_log);
        fflush(g_log);
    }
    if (g_serial != INVALID_HANDLE_VALUE) {
        WriteFile(g_serial, line, (DWORD)length, &written, NULL);
    }
}

/* ---- The marker ------------------------------------------------------------ */

static DWORD
MarkerBits(
    int workload,
    DWORD counter
    )
{
    DWORD c = counter & 0xFFFF;
    DWORD check = ((c & 0xFF) ^ (c >> 8) ^ (DWORD)(workload * 17) ^ 0xA5) & 0xFF;

    return (0xBUL << 28) | ((DWORD)(workload & 15) << 24) | (c << 8) | check;
}

/* Write the strip into 32bpp pixels; pitch is in pixels. */
static void
FillMarker(
    DWORD *pixels,
    LONG pitch,
    DWORD bits
    )
{
    int cell;
    int x;
    int y;

    for (y = 0; y < MARKER_H; y++) {
        for (cell = 0; cell < MARKER_CELLS; cell++) {
            DWORD colour = (bits & (0x80000000UL >> cell)) ? 0x00FFFFFF : 0;

            for (x = 0; x < MARKER_CELL_W; x++) {
                pixels[y * pitch + cell * MARKER_CELL_W + x] = colour;
            }
        }
    }
}

/* ---- Shared state ------------------------------------------------------------ */

typedef struct _BENCH {
    HWND window;
    HDC dc;
    int width;
    int height;
    int bitsPerPixel;
    DWORD seed;

    /* GDI objects the workloads share. */
    HBRUSH brushes[8];
    HPEN pens[8];
    HDC mem;
    HBITMAP bitmap;
    HGDIOBJ oldBitmap;
    DWORD *bits;            /* DIB section or plain buffer, depending on the workload */
    BITMAPINFO info;
    int textRows;
    int id;                 /* the workload running, for markers drawn by the frame */
    BOOL cornerMarker;      /* FullFrame, BlitFrame: put the marker in the call, at the screen's bottom-right */

    /* DirectDraw; dd is NULL when it is not available. */
    LPDIRECTDRAW7 dd;
    LPDIRECTDRAWSURFACE7 primary;
    LPDIRECTDRAWSURFACE7 offscreen;
    char skipReason[64];
} BENCH;

static DWORD
Random(
    BENCH *b
    )
{
    b->seed = b->seed * 1103515245 + 12345;
    return (b->seed >> 16) & 0x7FFF;
}

static void
DrawMarkerOn(
    HDC dc,
    int x,
    int y,
    int workload,
    DWORD counter
    )
{
    BITMAPINFO info;

    ZeroMemory(&info, sizeof(info));
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = MARKER_W;
    info.bmiHeader.biHeight = -MARKER_H;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    FillMarker(g_markerPixels, MARKER_W, MarkerBits(workload, counter));
    SetDIBitsToDevice(dc, x, y, MARKER_W, MARKER_H, 0, 0, 0, MARKER_H,
                      g_markerPixels, &info, DIB_RGB_COLORS);
}

static void
DrawMarker(
    BENCH *b,
    int workload,
    DWORD counter
    )
{
    DrawMarkerOn(b->dc, MARKER_X, MARKER_Y, workload, counter);
}

static void
Pump(
    void
    )
{
    MSG msg;

    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

/* Keep the marker moving while nothing is measured. */
static void
Idle(
    BENCH *b,
    DWORD ms
    )
{
    DWORD started = GetTickCount();

    while (GetTickCount() - started < ms) {
        Pump();
        DrawMarker(b, IDLE_WORKLOAD, g_idleCounter++);
        GdiFlush();
        Sleep(20);
    }
}

static void
ClearContent(
    BENCH *b
    )
{
    RECT rect;

    rect.left = 0;
    rect.top = CONTENT_TOP;
    rect.right = b->width;
    rect.bottom = b->height;
    FillRect(b->dc, &rect, (HBRUSH)GetStockObject(BLACK_BRUSH));
    GdiFlush();
}

static int
Min(
    int a,
    int b
    )
{
    return a < b ? a : b;
}

/* ---- GDI workloads ------------------------------------------------------------ */

/* Many short strings, as a console or an editor being typed into draws. */
static BOOL
TextSetup(
    BENCH *b
    )
{
    SetBkMode(b->dc, OPAQUE);
    SetBkColor(b->dc, RGB(0, 0, 0));
    b->textRows = Min(40, (b->height - CONTENT_TOP - 32) / 16);
    return b->textRows > 0;
}

static BOOL
TextFrame(
    BENCH *b,
    DWORD frame
    )
{
    char text[32];
    int i;

    for (i = 0; i < TEXT_OPS; i++) {
        DWORD n = frame * TEXT_OPS + i;
        int row = (int)(n % b->textRows);
        int column = (int)((n / b->textRows) % 5);

        SetTextColor(b->dc, RGB(n & 255, (n >> 3) & 255, 255 - (n & 255)));
        wsprintfA(text, "line %06lu", n);
        TextOutA(b->dc, 40 + column * 150, CONTENT_TOP + 16 + row * 16, text, lstrlenA(text));
    }
    return TRUE;
}

/* Solid 64x64 fills, as window backgrounds and buttons. */
static BOOL
FillFrame(
    BENCH *b,
    DWORD frame
    )
{
    int i;

    for (i = 0; i < FILL_OPS; i++) {
        int x = (int)(Random(b) % (DWORD)(b->width - 64));
        int y = CONTENT_TOP + (int)(Random(b) % (DWORD)(b->height - CONTENT_TOP - 64));

        SelectObject(b->dc, b->brushes[(frame + i) & 7]);
        PatBlt(b->dc, x, y, 64, 64, PATCOPY);
    }
    return TRUE;
}

/* One-pixel lines at any angle. */
static BOOL
LineFrame(
    BENCH *b,
    DWORD frame
    )
{
    int i;

    SelectObject(b->dc, b->pens[frame & 7]);
    for (i = 0; i < LINE_OPS; i++) {
        MoveToEx(b->dc, (int)(Random(b) % (DWORD)b->width),
                 CONTENT_TOP + (int)(Random(b) % (DWORD)(b->height - CONTENT_TOP)), NULL);
        LineTo(b->dc, (int)(Random(b) % (DWORD)b->width),
               CONTENT_TOP + (int)(Random(b) % (DWORD)(b->height - CONTENT_TOP)));
    }
    SelectObject(b->dc, GetStockObject(WHITE_PEN));
    return TRUE;
}

/* Scroll an 800x600 area up one line and write a new line: a console scrolling. */
static BOOL
ScrollSetup(
    BENCH *b
    )
{
    SetBkMode(b->dc, OPAQUE);
    SetBkColor(b->dc, RGB(0, 0, 0));
    SetTextColor(b->dc, RGB(192, 192, 192));
    return b->height - CONTENT_TOP > 64;
}

static BOOL
ScrollFrame(
    BENCH *b,
    DWORD frame
    )
{
    int w = Min(b->width, 800);
    int h = Min(b->height - CONTENT_TOP, 600);
    char text[64];

    BitBlt(b->dc, 0, CONTENT_TOP, w, h - 16, b->dc, 0, CONTENT_TOP + 16, SRCCOPY);
    PatBlt(b->dc, 0, CONTENT_TOP + h - 16, w, 16, BLACKNESS);
    wsprintfA(text, "C:\\> line %06lu of a console scrolling past", frame);
    TextOutA(b->dc, 8, CONTENT_TOP + h - 16, text, lstrlenA(text));
    return TRUE;
}

/* A 320x240 animation drawn in memory and blitted to the screen. */
static BOOL
BlitSetup(
    BENCH *b
    )
{
    b->mem = CreateCompatibleDC(b->dc);
    b->bitmap = CreateCompatibleBitmap(b->dc, BLIT_W, BLIT_H);
    if (b->mem == NULL || b->bitmap == NULL) {
        return FALSE;
    }
    b->oldBitmap = SelectObject(b->mem, b->bitmap);
    return TRUE;
}

static BOOL
BlitFrame(
    BENCH *b,
    DWORD frame
    )
{
    RECT bar;

    PatBlt(b->mem, 0, 0, BLIT_W, BLIT_H, (frame & 1) ? WHITENESS : BLACKNESS);
    bar.left = (LONG)(frame % (BLIT_W - 20));
    bar.top = 0;
    bar.right = bar.left + 20;
    bar.bottom = BLIT_H;
    FillRect(b->mem, &bar, (HBRUSH)GetStockObject(GRAY_BRUSH));
    if (b->cornerMarker) {
        /* The frame's bottom-right corner is the marker, so one blit carries both. */
        DrawMarkerOn(b->mem, BLIT_W - MARKER_W, BLIT_H - MARKER_H, b->id, frame);
        return BitBlt(b->dc, b->width - BLIT_W, b->height - BLIT_H, BLIT_W, BLIT_H, b->mem, 0, 0, SRCCOPY);
    }
    return BitBlt(b->dc, 64, CONTENT_TOP + 32, BLIT_W, BLIT_H, b->mem, 0, 0, SRCCOPY);
}

static void
MemCleanup(
    BENCH *b
    )
{
    if (b->mem != NULL) {
        if (b->oldBitmap != NULL) {
            SelectObject(b->mem, b->oldBitmap);
        }
        DeleteDC(b->mem);
    }
    if (b->bitmap != NULL) {
        DeleteObject(b->bitmap);
    }
    b->mem = NULL;
    b->bitmap = NULL;
    b->oldBitmap = NULL;
    b->bits = NULL;
    b->cornerMarker = FALSE;
}

/* The whole screen from an application's buffer each frame: video or a game through GDI. */
static BOOL
FullSetup(
    BENCH *b
    )
{
    int h = b->height - CONTENT_TOP;
    int x;
    int y;

    b->bits = (DWORD *)malloc((size_t)b->width * h * 4);
    if (b->bits == NULL) {
        return FALSE;
    }
    for (y = 0; y < h; y++) {
        for (x = 0; x < b->width; x++) {
            b->bits[y * b->width + x] = RGB(x & 255, y & 255, (x ^ y) & 255);
        }
    }
    ZeroMemory(&b->info, sizeof(b->info));
    b->info.bmiHeader.biSize = sizeof(b->info.bmiHeader);
    b->info.bmiHeader.biWidth = b->width;
    b->info.bmiHeader.biHeight = -h;
    b->info.bmiHeader.biPlanes = 1;
    b->info.bmiHeader.biBitCount = 32;
    b->info.bmiHeader.biCompression = BI_RGB;
    return TRUE;
}

static BOOL
FullFrame(
    BENCH *b,
    DWORD frame
    )
{
    int h = b->height - CONTENT_TOP;
    int band = (int)((frame * 8) % (DWORD)(b->width - 32));
    DWORD colour = (frame & 1) ? 0x00FF8000 : 0x000080FF;
    int x;
    int y;

    /* Change a band so every frame differs from the last. */
    for (y = 0; y < h; y++) {
        DWORD *row = b->bits + y * b->width + band;

        for (x = 0; x < 32; x++) {
            row[x] = colour;
        }
    }
    if (b->cornerMarker) {
        /* The frame's bottom-right corner is the marker, so one call carries both. */
        FillMarker(b->bits + (h - MARKER_H) * b->width + b->width - MARKER_W, b->width,
                   MarkerBits(b->id, frame));
    }
    return SetDIBitsToDevice(b->dc, 0, CONTENT_TOP, b->width, h, 0, 0, 0, h,
                             b->bits, &b->info, DIB_RGB_COLORS) != 0;
}

static void
FullCleanup(
    BENCH *b
    )
{
    free(b->bits);
    b->bits = NULL;
    b->cornerMarker = FALSE;
}

/* Read 256x256 back from the screen: screenshots, and what GDI does under translucent windows. */
static BOOL
ReadSetup(
    BENCH *b
    )
{
    BITMAPINFO info;
    void *bits = NULL;
    int x;

    ZeroMemory(&info, sizeof(info));
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = READ_SIZE;
    info.bmiHeader.biHeight = -READ_SIZE;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    b->mem = CreateCompatibleDC(b->dc);
    b->bitmap = CreateDIBSection(b->dc, &info, DIB_RGB_COLORS, &bits, NULL, 0);
    if (b->mem == NULL || b->bitmap == NULL) {
        return FALSE;
    }
    b->oldBitmap = SelectObject(b->mem, b->bitmap);
    b->bits = (DWORD *)bits;

    /* Something to read. */
    for (x = 0; x < READ_SIZE + 64; x += 8) {
        SelectObject(b->dc, b->brushes[(x / 8) & 7]);
        PatBlt(b->dc, 64 + x, CONTENT_TOP + 32, 8, READ_SIZE, PATCOPY);
    }
    GdiFlush();
    return TRUE;
}

static BOOL
ReadFrame(
    BENCH *b,
    DWORD frame
    )
{
    BOOL ok = BitBlt(b->mem, 0, 0, READ_SIZE, READ_SIZE, b->dc, 64 + (int)(frame % 64),
                     CONTENT_TOP + 32, SRCCOPY);

    GdiFlush();
    return ok && b->bits[READ_SIZE * READ_SIZE / 2] != 0xDEADBEEF;
}

/* ---- DirectDraw workloads ------------------------------------------------------ */

static BOOL
DdNeeded(
    BENCH *b
    )
{
    if (b->dd == NULL || b->primary == NULL) {
        lstrcpyA(b->skipReason, "no-directdraw");
        return FALSE;
    }
    return TRUE;
}

static BOOL
DdOffscreenSetup(
    BENCH *b
    )
{
    DDSURFACEDESC2 desc;
    DDBLTFX fx;

    if (!DdNeeded(b)) {
        return FALSE;
    }
    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT;
    desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN;
    desc.dwWidth = BLIT_W;
    desc.dwHeight = BLIT_H;
    if (FAILED(IDirectDraw7_CreateSurface(b->dd, &desc, &b->offscreen, NULL))) {
        lstrcpyA(b->skipReason, "no-offscreen-surface");
        return FALSE;
    }
    ZeroMemory(&fx, sizeof(fx));
    fx.dwSize = sizeof(fx);
    fx.dwFillColor = 0x00808080;
    IDirectDrawSurface7_Blt(b->offscreen, NULL, NULL, NULL, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
    return TRUE;
}

static void
DdOffscreenCleanup(
    BENCH *b
    )
{
    if (b->offscreen != NULL) {
        IDirectDrawSurface7_Release(b->offscreen);
        b->offscreen = NULL;
    }
}

/* Draw a moving bar on the off-screen surface, then blit it to the primary. */
static BOOL
DdBltCommon(
    BENCH *b,
    DWORD frame,
    LONG destW,
    LONG destH
    )
{
    DDBLTFX fx;
    RECT bar;
    RECT dest;

    ZeroMemory(&fx, sizeof(fx));
    fx.dwSize = sizeof(fx);
    fx.dwFillColor = (frame & 1) ? 0x00FFFFFF : 0x00000000;
    IDirectDrawSurface7_Blt(b->offscreen, NULL, NULL, NULL, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
    bar.left = (LONG)(frame % (BLIT_W - 20));
    bar.top = 0;
    bar.right = bar.left + 20;
    bar.bottom = BLIT_H;
    fx.dwFillColor = 0x00808080;
    IDirectDrawSurface7_Blt(b->offscreen, &bar, NULL, NULL, DDBLT_COLORFILL | DDBLT_WAIT, &fx);

    dest.left = 64;
    dest.top = CONTENT_TOP + 32;
    dest.right = dest.left + destW;
    dest.bottom = dest.top + destH;
    return SUCCEEDED(IDirectDrawSurface7_Blt(b->primary, &dest, b->offscreen, NULL, DDBLT_WAIT, NULL));
}

static BOOL
DdBltFrame(
    BENCH *b,
    DWORD frame
    )
{
    return DdBltCommon(b, frame, BLIT_W, BLIT_H);
}

static BOOL
DdStretchFrame(
    BENCH *b,
    DWORD frame
    )
{
    return DdBltCommon(b, frame, Min(640, b->width - 64), Min(480, b->height - CONTENT_TOP - 32));
}

/* Lock the primary and write every pixel below the marker band, marker included. */
static BOOL
DdLockSetup(
    BENCH *b
    )
{
    DDSURFACEDESC2 desc;

    if (!DdNeeded(b)) {
        return FALSE;
    }
    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    if (FAILED(IDirectDrawSurface7_Lock(b->primary, NULL, &desc, DDLOCK_WAIT | DDLOCK_SURFACEMEMORYPTR, NULL))) {
        lstrcpyA(b->skipReason, "primary-lock-failed");
        return FALSE;
    }
    IDirectDrawSurface7_Unlock(b->primary, NULL);
    if (desc.ddpfPixelFormat.dwRGBBitCount != 32) {
        lstrcpyA(b->skipReason, "primary-not-32bpp");
        return FALSE;
    }
    return TRUE;
}

static BOOL
DdLockFrame(
    BENCH *b,
    DWORD frame
    )
{
    static const DWORD colours[4] = { 0x00203040, 0x00402030, 0x00304020, 0x00404040 };
    DDSURFACEDESC2 desc;
    DWORD colour = colours[frame & 3];
    LONG pitch;
    int x;
    int y;

    ZeroMemory(&desc, sizeof(desc));
    desc.dwSize = sizeof(desc);
    if (FAILED(IDirectDrawSurface7_Lock(b->primary, NULL, &desc, DDLOCK_WAIT | DDLOCK_SURFACEMEMORYPTR, NULL))) {
        return FALSE;
    }
    pitch = desc.lPitch / 4;
    for (y = CONTENT_TOP; y < b->height; y++) {
        DWORD *row = (DWORD *)desc.lpSurface + y * pitch;

        for (x = 0; x < b->width; x++) {
            row[x] = colour;
        }
    }
    FillMarker((DWORD *)desc.lpSurface + MARKER_Y * pitch + MARKER_X, pitch, MarkerBits(b->id, frame));
    IDirectDrawSurface7_Unlock(b->primary, NULL);
    return TRUE;
}

/* ---- The workload table ------------------------------------------------------ */

typedef struct _WORKLOAD {
    const char *name;
    int opsPerFrame;
    BOOL (*setup)(BENCH *b);
    BOOL (*frame)(BENCH *b, DWORD frame);
    void (*cleanup)(BENCH *b);
    BOOL ownMarker;             /* the frame writes its own marker */
} WORKLOAD;

static const WORKLOAD g_workloads[] = {
    { "text",      TEXT_OPS, TextSetup,        TextFrame,      NULL,               FALSE },
    { "fill",      FILL_OPS, NULL,             FillFrame,      NULL,               FALSE },
    { "lines",     LINE_OPS, NULL,             LineFrame,      NULL,               FALSE },
    { "scroll",    1,        ScrollSetup,      ScrollFrame,    NULL,               FALSE },
    { "blit",      1,        BlitSetup,        BlitFrame,      MemCleanup,         FALSE },
    { "fullscreen",1,        FullSetup,        FullFrame,      FullCleanup,        FALSE },
    { "readback",  1,        ReadSetup,        ReadFrame,      MemCleanup,         FALSE },
    { "ddblt",     1,        DdOffscreenSetup, DdBltFrame,     DdOffscreenCleanup, FALSE },
    { "ddstretch", 1,        DdOffscreenSetup, DdStretchFrame, DdOffscreenCleanup, FALSE },
    { "ddlock",    1,        DdLockSetup,      DdLockFrame,    NULL,               TRUE  },
};

#define WORKLOAD_COUNT (sizeof(g_workloads) / sizeof(g_workloads[0]))

static void
RunWorkload(
    BENCH *b,
    int pass,
    int id,
    DWORD seconds
    )
{
    const WORKLOAD *w = &g_workloads[id];
    LARGE_INTEGER frequency;
    LARGE_INTEGER started;
    LARGE_INTEGER now;
    LONGLONG deadline;
    DWORD frames = 0;
    BOOL failed = FALSE;
    double ms;

    b->seed = 12345;
    b->id = id;
    b->skipReason[0] = '\0';
    ClearContent(b);
    if (w->setup != NULL && !w->setup(b)) {
        Report("SKIP pass=%d id=%d workload=%s reason=%s\n", pass, id, w->name,
               b->skipReason[0] ? b->skipReason : "setup-failed");
        if (w->cleanup != NULL) {
            w->cleanup(b);
        }
        return;
    }
    Idle(b, 1000);

    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&started);
    deadline = started.QuadPart + frequency.QuadPart * seconds;
    for (;;) {
        if (!w->frame(b, frames)) {
            failed = TRUE;
            break;
        }
        if (!w->ownMarker) {
            DrawMarker(b, id, frames);
        }
        frames++;
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= deadline) {
            break;
        }
    }
    GdiFlush();
    QueryPerformanceCounter(&now);
    ms = (double)(now.QuadPart - started.QuadPart) * 1000.0 / (double)frequency.QuadPart;

    if (w->cleanup != NULL) {
        w->cleanup(b);
    }
    Report("RESULT pass=%d id=%d workload=%s frames=%lu ops=%lu ms=%.1f fps=%.1f opsps=%.1f%s\n",
           pass, id, w->name, frames, frames * (DWORD)w->opsPerFrame, ms,
           ms > 0 ? frames * 1000.0 / ms : 0.0,
           ms > 0 ? frames * (double)w->opsPerFrame * 1000.0 / ms : 0.0,
           failed ? " failed" : "");
}

/* ---- "gfxbench latency" ------------------------------------------------------ */

/*
 * Latency trials: each one starts from a quiet screen, writes "S id n" to
 * COM1, draws, draws marker n, flushes GDI and writes "E id n microseconds".
 * The host (scripts\latency.cs) timestamps the S line as it arrives over a
 * TCP serial port and watches the QEMU window for marker n; the difference
 * is what a person at the window would wait. The anim trial instead draws a
 * 320x240 animation paced at 60 frames a second, as a window drag or a video
 * would, to see how many frames reach the window and how evenly.
 *
 * The trials whose change is one GDI call (key, full, anim) draw the marker
 * in that same call. As a call of its own after the change, the marker went
 * to this driver's host in a later batch than the change (DESIGN.md section
 * 8 sends the first update after idle at once and holds the next until the
 * hold-off ends), so the host timed the marker rather than the change, and a
 * window that presents each batch as a frame (GTK, or SDL through Xwayland)
 * showed it a frame late. Repaint and scroll are several calls anyway; their
 * marker follows the last one, which is when the change is complete.
 *
 * Inside the call the marker must be the last pixels written: std VGA's
 * driver copies into the video memory QEMU shows, top row first, so a marker
 * at the top of a full-screen call shows long before the rest. Key draws its
 * character left of the marker, in rows that end with the marker's; full and
 * anim put the marker in the screen's bottom-right corner, the end of their
 * call. Before each trial type gfxbench writes "SPOT dx dy" to COM1: where
 * that type's marker is, relative to the usual one at (16,12).
 *
 * On this driver each trial type also ends with
 *     FLUSH id=N trial=NAME trials=T requests=R submits=S rects=X timer=F
 * the miniport's flush counters over its trials (DESIGN.md section 8): how
 * many batches, and rectangles in them, the host was sent. Trailing
 * "hold-off ms" and "burst cap ms" arguments set the hold-off and how far it
 * may grow during a burst for the run, and put them back after.
 */

typedef struct _LATENCY {
    const char *name;
    BOOL (*setup)(BENCH *b);
    BOOL (*action)(BENCH *b, DWORD n);
    void (*cleanup)(BENCH *b);
    BOOL paced;
    BOOL ownMarker;             /* the action draws marker n in its own GDI call */
    BOOL corner;                /* ...at the screen's bottom-right corner, not at (16,12) */
} LATENCY;

/*
 * The key trial's strip: the typed character, then the marker beside it,
 * drawn in memory and put on the screen with one blit. The marker keeps its
 * place and fills the strip's last rows at the right, so it is the last thing
 * the blit writes.
 */
#define KEY_GAP         4
#define KEY_X           0
#define KEY_CHAR_W      (MARKER_X - KEY_X - KEY_GAP)
#define KEY_W           (MARKER_X - KEY_X + MARKER_W)
#define KEY_H           16
#define KEY_Y           (MARKER_Y + MARKER_H - KEY_H)

static BOOL
KeySetup(
    BENCH *b
    )
{
    BITMAPINFO info;
    void *bits = NULL;

    ZeroMemory(&info, sizeof(info));
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = KEY_W;
    info.bmiHeader.biHeight = -KEY_H;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    b->mem = CreateCompatibleDC(b->dc);
    b->bitmap = CreateDIBSection(b->dc, &info, DIB_RGB_COLORS, &bits, NULL, 0);
    if (b->mem == NULL || b->bitmap == NULL) {
        return FALSE;
    }
    b->oldBitmap = SelectObject(b->mem, b->bitmap);
    b->bits = (DWORD *)bits;
    ZeroMemory(b->bits, KEY_W * KEY_H * 4);
    SetBkMode(b->mem, OPAQUE);
    SetBkColor(b->mem, RGB(0, 0, 0));
    SetTextColor(b->mem, RGB(255, 255, 255));
    return TRUE;
}

/* One character typed, with its marker in the same blit. */
static BOOL
KeyAction(
    BENCH *b,
    DWORD n
    )
{
    /* GDI has finished with the strip: the last trial ended with GdiFlush. */
    PatBlt(b->mem, 0, 0, KEY_CHAR_W, KEY_H, BLACKNESS);
    TextOutA(b->mem, 0, 0, (n & 1) ? "x" : "o", 1);
    GdiFlush();
    FillMarker(b->bits + (KEY_H - MARKER_H) * KEY_W + (MARKER_X - KEY_X), KEY_W, MarkerBits(b->id, n));
    return BitBlt(b->dc, KEY_X, KEY_Y, KEY_W, KEY_H, b->mem, 0, 0, SRCCOPY);
}

/* The animation in the screen's bottom-right corner, its marker in the frame's. */
static BOOL
AnimSetup(
    BENCH *b
    )
{
    if (b->height - BLIT_H < CONTENT_TOP || !BlitSetup(b)) {
        return FALSE;
    }
    b->cornerMarker = TRUE;
    return TRUE;
}

/* The whole screen, its marker in the bottom-right corner of the same call. */
static BOOL
FullMarkedSetup(
    BENCH *b
    )
{
    if (!FullSetup(b)) {
        return FALSE;
    }
    b->cornerMarker = TRUE;
    return TRUE;
}

/* A dialog repainting itself: 40 strings, 20 fills and 50 lines, about 110 calls. */
static BOOL
RepaintAction(
    BENCH *b,
    DWORD n
    )
{
    return TextFrame(b, n) && FillFrame(b, n) && LineFrame(b, n);
}

static const LATENCY g_latency[] = {
    { "key",     KeySetup,        KeyAction,     MemCleanup,  FALSE, TRUE,  FALSE },
    { "repaint", TextSetup,       RepaintAction, NULL,        FALSE, FALSE, FALSE },
    { "scroll",  ScrollSetup,     ScrollFrame,   NULL,        FALSE, FALSE, FALSE },
    { "full",    FullMarkedSetup, FullFrame,     FullCleanup, FALSE, TRUE,  TRUE  },
    { "anim",    AnimSetup,       BlitFrame,     MemCleanup,  TRUE,  TRUE,  TRUE  },
};

#define LATENCY_COUNT (sizeof(g_latency) / sizeof(g_latency[0]))
#define ANIM_PERIOD_US 16667

/* TRUE when the driver offers this driver's flush-control escape. */
static BOOL g_flushControl;

/* The shared flush slots setting to send with the hold-off: VIOGPU_HOLDOFF_KEEP leaves it. */
static ULONG g_shared = VIOGPU_HOLDOFF_KEEP;

/* Read the flush counters, setting the hold-off and its burst cap unless they are KEEP. */
static BOOL
FlushControl(
    BENCH *b,
    ULONG holdOffMs,
    ULONG burstMaxMs,
    VIOGPU_FLUSH_STATS *stats
    )
{
    VIOGPU_FLUSH_CONTROL control;

    if (!g_flushControl) {
        return FALSE;
    }
    control.HoldOffMs = holdOffMs;
    control.Note = 0;
    control.BurstMaxMs = burstMaxMs;
    control.Shared = g_shared;
    control.SharedCursor = VIOGPU_HOLDOFF_KEEP;
    return ExtEscape(b->dc, VIOGPU_ESCAPE_FLUSH_CONTROL, sizeof(control), (LPCSTR)&control,
                     sizeof(*stats), (LPSTR)stats) > 0;
}

static void
SerialMark(
    char kind,
    int id,
    DWORD n,
    DWORD us
    )
{
    char line[48];
    DWORD written;
    int length = wsprintfA(line, "%c %d %lu %lu\n", kind, id, n, us);

    if (g_serial != INVALID_HANDLE_VALUE) {
        WriteFile(g_serial, line, (DWORD)length, &written, NULL);
    }
}

static void
RunLatency(
    BENCH *b,
    int id,
    DWORD trials
    )
{
    const LATENCY *l = &g_latency[id];
    LARGE_INTEGER frequency;
    LARGE_INTEGER started;
    LARGE_INTEGER t0;
    LARGE_INTEGER t1;
    LONGLONG next;
    DWORD n;
    VIOGPU_FLUSH_STATS before;
    VIOGPU_FLUSH_STATS after;
    BOOL counted;

    b->seed = 12345;
    b->id = id;
    b->skipReason[0] = '\0';
    ClearContent(b);
    if (l->setup != NULL && !l->setup(b)) {
        Report("SKIP id=%d trial=%s reason=%s\n", id, l->name, b->skipReason[0] ? b->skipReason : "setup-failed");
        return;
    }
    if (l->corner) {
        Report("SPOT %d %d\n", b->width - MARKER_W - MARKER_X, b->height - MARKER_H - MARKER_Y);
    } else {
        Report("SPOT 0 0\n");
    }
    Report("BEGIN id=%d trial=%s trials=%lu\n", id, l->name, trials);
    Sleep(500);

    /* Counted outside the timed part of every trial: they cover only its drawing. */
    counted = FlushControl(b, VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, &before);
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&started);
    next = started.QuadPart;
    for (n = 0; n < trials; n++) {
        if (l->paced) {
            next += frequency.QuadPart * ANIM_PERIOD_US / 1000000;
            for (;;) {
                QueryPerformanceCounter(&t0);
                if (t0.QuadPart >= next) {
                    break;
                }
                if (next - t0.QuadPart > frequency.QuadPart / 500) {
                    Sleep(1);
                }
            }
        } else {
            Sleep(60 + Random(b) % 100);
        }
        SerialMark('S', id, n, 0);
        QueryPerformanceCounter(&t0);
        l->action(b, n);
        if (!l->ownMarker) {
            DrawMarker(b, id, n);
        }
        GdiFlush();
        QueryPerformanceCounter(&t1);
        SerialMark('E', id, n, (DWORD)((t1.QuadPart - t0.QuadPart) * 1000000 / frequency.QuadPart));
    }
    if (counted && FlushControl(b, VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, &after)) {
        Report("FLUSH id=%d trial=%s trials=%lu requests=%lu submits=%lu rects=%lu timer=%lu shared=%lu\n",
               id, l->name, trials, after.Requests - before.Requests, after.Submits - before.Submits,
               after.Rects - before.Rects, after.TimerFires - before.TimerFires,
               after.SharedRequests - before.SharedRequests);
    }
    if (l->cleanup != NULL) {
        l->cleanup(b);
    }
    Sleep(500);
}

/* ---- Setup ------------------------------------------------------------------- */

static void
ReportDriver(
    void
    )
{
    DISPLAY_DEVICEA device;
    DWORD i;

    for (i = 0; ; i++) {
        ZeroMemory(&device, sizeof(device));
        device.cb = sizeof(device);
        if (!EnumDisplayDevicesA(NULL, i, &device, 0)) {
            break;
        }
        if (device.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) {
            Report("DRIVER %s\n", device.DeviceString);
            return;
        }
    }
    Report("DRIVER unknown\n");
}

static void
OpenDirectDraw(
    BENCH *b
    )
{
    DDSURFACEDESC2 desc;
    DDCAPS caps;
    HRESULT hr;

    hr = DirectDrawCreateEx(NULL, (void **)&b->dd, &IID_IDirectDraw7, NULL);
    if (FAILED(hr)) {
        Report("DDRAW unavailable create=0x%08lx\n", hr);
        b->dd = NULL;
        return;
    }
    hr = IDirectDraw7_SetCooperativeLevel(b->dd, b->window, DDSCL_NORMAL);
    if (SUCCEEDED(hr)) {
        ZeroMemory(&desc, sizeof(desc));
        desc.dwSize = sizeof(desc);
        desc.dwFlags = DDSD_CAPS;
        desc.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE;
        hr = IDirectDraw7_CreateSurface(b->dd, &desc, &b->primary, NULL);
    }
    if (FAILED(hr)) {
        Report("DDRAW unavailable primary=0x%08lx\n", hr);
        IDirectDraw7_Release(b->dd);
        b->dd = NULL;
        b->primary = NULL;
        return;
    }

    ZeroMemory(&caps, sizeof(caps));
    caps.dwSize = sizeof(caps);
    IDirectDraw7_GetCaps(b->dd, &caps, NULL);
    Report("DDRAW hal-blt=%d hal-stretch=%d hal-colorfill=%d vidmem-kb=%lu\n",
           (caps.dwCaps & DDCAPS_BLT) != 0, (caps.dwCaps & DDCAPS_BLTSTRETCH) != 0,
           (caps.dwCaps & DDCAPS_BLTCOLORFILL) != 0, caps.dwVidMemTotal / 1024);
}

static void
CloseDirectDraw(
    BENCH *b
    )
{
    if (b->primary != NULL) {
        IDirectDrawSurface7_Release(b->primary);
    }
    if (b->dd != NULL) {
        IDirectDraw7_Release(b->dd);
    }
    b->primary = NULL;
    b->dd = NULL;
}

static LRESULT CALLBACK
WindowProc(
    HWND window,
    UINT message,
    WPARAM wParam,
    LPARAM lParam
    )
{
    if (message == WM_SETCURSOR) {
        SetCursor(NULL);
        return TRUE;
    }
    return DefWindowProcA(window, message, wParam, lParam);
}

static BOOL
SetMode(
    int width,
    int height
    )
{
    DEVMODEA mode;
    LONG result;

    ZeroMemory(&mode, sizeof(mode));
    mode.dmSize = sizeof(mode);
    mode.dmPelsWidth = (DWORD)width;
    mode.dmPelsHeight = (DWORD)height;
    mode.dmBitsPerPel = 32;
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
    result = ChangeDisplaySettingsA(&mode, 0);
    if (result != DISP_CHANGE_SUCCESSFUL) {
        Report("ERROR mode %dx%dx32 refused: %ld\n", width, height, result);
        return FALSE;
    }
    Sleep(2000);
    return TRUE;
}

/* A millisecond argument; "-" leaves the driver's setting as it is. */
static ULONG
MsArgument(
    const char *text
    )
{
    return lstrcmpA(text, "-") == 0 ? VIOGPU_HOLDOFF_KEEP : strtoul(text, NULL, 10);
}

int __cdecl
main(
    int argc,
    char **argv
    )
{
    BENCH bench;
    BENCH *b = &bench;
    WNDCLASSA windowClass;
    int width = 0;
    int height = 0;
    DWORD seconds = 5;
    int passes = 3;
    int argument = 1;
    int pass;
    int id;
    int i;
    BOOL modeChanged = FALSE;
    BOOL latency = FALSE;
    DWORD trials = 40;
    ULONG holdOff = VIOGPU_HOLDOFF_KEEP;
    ULONG burstMax = VIOGPU_HOLDOFF_KEEP;
    ULONG shared = VIOGPU_HOLDOFF_KEEP;
    VIOGPU_FLUSH_STATS original;
    BOOL restoreHoldOff = FALSE;
    BOOL refused = FALSE;

    ZeroMemory(b, sizeof(*b));
    if (argc > 1 && lstrcmpiA(argv[1], "latency") == 0) {
        latency = TRUE;
        argc--;
        argv++;
    }
    if (argc > 2 && atoi(argv[1]) > 0) {
        width = atoi(argv[1]);
        height = atoi(argv[2]);
        argument = 3;
    }
    if (latency) {
        if (argc > argument) {
            trials = (DWORD)atoi(argv[argument]);
        }
        if (argc > argument + 1) {
            holdOff = MsArgument(argv[argument + 1]);
        }
        if (argc > argument + 2) {
            burstMax = MsArgument(argv[argument + 2]);
        }
        if (argc > argument + 3) {
            shared = MsArgument(argv[argument + 3]);
        }
    } else {
        if (argc > argument) {
            seconds = (DWORD)atoi(argv[argument]);
        }
        if (argc > argument + 1) {
            passes = atoi(argv[argument + 1]);
        }
    }
    if (seconds == 0 || passes <= 0 || trials == 0) {
        printf("usage: gfxbench [width height] [seconds] [passes]\n"
               "       gfxbench latency [width height] [trials] [hold-off ms|-] [burst cap ms|-] [shared 0|1|-]\n");
        return 2;
    }

    g_log = fopen("C:\\gfxbench.log", "w");
    g_serial = CreateFileA("COM1", GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);

    if (width > 0) {
        if (!SetMode(width, height)) {
            Report("DONE\n");
            return 1;
        }
        modeChanged = TRUE;
    }

    ZeroMemory(&windowClass, sizeof(windowClass));
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = GetModuleHandleA(NULL);
    windowClass.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    windowClass.lpszClassName = "gfxbench";
    RegisterClassA(&windowClass);

    b->width = GetSystemMetrics(SM_CXSCREEN);
    b->height = GetSystemMetrics(SM_CYSCREEN);
    b->window = CreateWindowExA(WS_EX_TOPMOST, "gfxbench", "gfxbench", WS_POPUP | WS_VISIBLE,
                                0, 0, b->width, b->height, NULL, NULL, windowClass.hInstance, NULL);
    if (b->window == NULL) {
        Report("ERROR no window: %lu\nDONE\n", GetLastError());
        return 1;
    }
    SetForegroundWindow(b->window);
    SetCursorPos(b->width - 1, b->height - 1);
    Pump();
    b->dc = GetDC(b->window);
    b->bitsPerPixel = GetDeviceCaps(b->dc, BITSPIXEL);

    for (i = 0; i < 8; i++) {
        COLORREF colour = RGB((i & 1) ? 255 : 64, (i & 2) ? 255 : 64, (i & 4) ? 255 : 64);

        b->brushes[i] = CreateSolidBrush(colour);
        b->pens[i] = CreatePen(PS_SOLID, 0, colour);
    }

    if (latency) {
        Report("GFXBENCH latency mode=%dx%dx%d trials=%lu\n", b->width, b->height,
               b->bitsPerPixel, trials);
        ReportDriver();
        {
            ULONG escape = VIOGPU_ESCAPE_FLUSH_CONTROL;

            g_flushControl = ExtEscape(b->dc, QUERYESCSUPPORT, sizeof(escape), (LPCSTR)&escape,
                                       0, NULL) > 0;
        }
        if (FlushControl(b, VIOGPU_HOLDOFF_KEEP, VIOGPU_HOLDOFF_KEEP, &original)) {
            VIOGPU_FLUSH_STATS now;

            restoreHoldOff = holdOff != VIOGPU_HOLDOFF_KEEP || burstMax != VIOGPU_HOLDOFF_KEEP ||
                             shared != VIOGPU_HOLDOFF_KEEP;
            g_shared = shared;
            if (FlushControl(b, holdOff, burstMax, &now)) {
                Report("FLUSH holdoff=%lu burst=%lu shared=%lu was=%lu/%lu/%lu\n", now.HoldOffMs,
                       now.BurstMaxMs, now.Shared, original.HoldOffMs, original.BurstMaxMs, original.Shared);
            } else {
                /* A free build without the tuning switch (viogpu_ioctl.h): run nothing. */
                Report("ERROR flush settings refused: set AllowTuning (DESIGN.md section 6.3)\n");
                refused = TRUE;
                restoreHoldOff = FALSE;
            }
        } else if (holdOff != VIOGPU_HOLDOFF_KEEP) {
            Report("FLUSH unavailable: hold-off %lu not set\n", holdOff);
        }
        if (!refused) {
            timeBeginPeriod(1);
            /* A marker for the host to find the screen by, then a quiet screen. */
            DrawMarker(b, IDLE_WORKLOAD, 0);
            GdiFlush();
            Sleep(5000);
            for (id = 0; id < (int)LATENCY_COUNT; id++) {
                RunLatency(b, id, g_latency[id].paced ? trials * 5 : trials);
            }
            timeEndPeriod(1);
        }
        if (restoreHoldOff) {
            g_shared = original.Shared;
            FlushControl(b, original.HoldOffMs, original.BurstMaxMs, &original);
        }
        Report("DONE\n");
    } else {
        Report("GFXBENCH mode=%dx%dx%d seconds=%lu passes=%d\n", b->width, b->height,
               b->bitsPerPixel, seconds, passes);
        ReportDriver();
        OpenDirectDraw(b);

        /* Let the host's VNC refresh settle at its fastest rate before timing. */
        Idle(b, 3000);
        for (pass = 1; pass <= passes; pass++) {
            for (id = 0; id < (int)WORKLOAD_COUNT; id++) {
                RunWorkload(b, pass, id, seconds);
            }
        }
        Idle(b, 1000);
        Report("DONE\n");
    }

    CloseDirectDraw(b);
    for (i = 0; i < 8; i++) {
        DeleteObject(b->brushes[i]);
        DeleteObject(b->pens[i]);
    }
    ReleaseDC(b->window, b->dc);
    DestroyWindow(b->window);
    if (modeChanged) {
        ChangeDisplaySettingsA(NULL, 0);
    }
    if (g_serial != INVALID_HANDLE_VALUE) {
        CloseHandle(g_serial);
    }
    if (g_log != NULL) {
        fclose(g_log);
    }
    return 0;
}
