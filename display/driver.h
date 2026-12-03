/*
 * viogpud.dll - virtio-gpu GDI display driver for Windows XP.
 * Shared declarations. See DESIGN.md sections 8 and 9.
 */

#ifndef VIOGPUD_DRIVER_H
#define VIOGPUD_DRIVER_H

#include <stddef.h>
#include <stdarg.h>
#include <limits.h>
#include <windef.h>
#include <wingdi.h>
#include <winddi.h>
#include <devioctl.h>
#include <ntddvdeo.h>
#include "viogpu_ioctl.h"

#define ALLOC_TAG   'dgoV'
#define DLL_NAME    L"viogpud"

/* A video-memory surface as DdBlt and the overlay read it (ddraw.c). */
typedef struct _DDSURF {
    ULONG ulFormat;                     /* FMT_* in ddraw.c */
    PBYTE pjBits;                       /* kernel address; the Y plane for YV12 */
    LONG lPitch;                        /* of the Y plane for YV12 */
    ULONG cx;
    ULONG cy;
} DDSURF;

/*
 * A vertical-sync flip counts as done at the next faked vertical blank (or
 * the nth, for DDFLIP_INTERVALn); until then the buffer it left may not be
 * written and the chain may not flip again (ddraw.c, DESIGN.md 12.7).
 */
typedef struct _FLIPWAIT {
    BOOL bPending;
    ULONG ulFrom;                       /* video-memory offset of the buffer flipped away from */
    LONGLONG llDue;                     /* performance counter at which the flip is done */
} FLIPWAIT, *PFLIPWAIT;

typedef struct _PDEV {
    HANDLE hDriver;             /* miniport handle for EngDeviceIoControl */
    HDEV hdevEng;
    HSURF hsurf;                /* primary surface, NULL while disabled */
    HPALETTE hpalDefault;

    ULONG ulMode;               /* miniport mode index */
    LONG cxScreen;
    LONG cyScreen;
    LONG lDelta;                /* bytes per scan line */
    PBYTE pjScreen;             /* framebuffer, mapped by the miniport */

    /* Video memory (DESIGN.md 12.3), offsets from pjScreen; no heap if ulHeapBytes is 0. */
    ULONG ulVramBytes;
    ULONG ulHeapOffset;
    ULONG ulHeapBytes;
    ULONG ulCompositeOffset;
    ULONG ulCompositeBytes;

    /*
     * The overlay (DESIGN.md 12.6). While bOverlay is set the host reads the
     * composite region, and every flush first rebuilds its rectangle there
     * from the primary and the overlay surface. Guarded by the device lock.
     */
    BOOL bOverlayCaps;          /* heap and a composite region that holds this mode */
    BOOL bOverlay;              /* an overlay is shown */
    ULONG ulOverlayOffset;      /* video-memory offset of the buffer it shows (flips move it) */
    DDSURF Overlay;
    RECTL rclOverlaySrc;
    RECTL rclOverlayDst;        /* in screen coordinates, may reach off the screen */
    BOOL bOverlayKey;           /* video only where the primary has ulOverlayKey */
    ULONG ulOverlayKey;
    BOOL bOverlayLocked;        /* locked for writing since the last unlock */

    /*
     * Flipping (DESIGN.md 12.7). ulPrimaryOffset is the video-memory offset
     * of the primary buffer that is shown: 0 (GDI's) unless a full-screen
     * application has flipped to a back buffer. The host reads it, or the
     * composite region built from it while an overlay is shown.
     */
    ULONG ulPrimaryOffset;
    ULONG ulGdiFlippedFrom;     /* the buffer FlipToGDISurface hid, shown again when DirectDraw flips back; 0 if none */
    FLIPWAIT FlipPrimary;       /* the last flip of the primary chain */
    FLIPWAIT FlipOverlay;       /* the last flip of the overlay chain */

    /* The faked display refresh, in performance-counter units; llFrame 0 if there is no counter. */
    ULONG ulRefresh;            /* Hz, from the mode */
    LONGLONG llVblankBase;      /* a frame starts here and every llFrame after */
    LONGLONG llFrame;
    LONGLONG llActive;          /* the part of a frame before the blank */
    ULONG cyTotal;              /* scan lines in a frame, blank included */

    PBYTE pjCursor;             /* miniport's 64x64 BGRA cursor buffer, or NULL */
    BOOL bHwCursor;             /* the current pointer shape is on the host */

    /* Area of the primary that DirectDraw applications have locked for writing. */
    BOOL bDdLocked;
    RECTL rclDdLock;

    /*
     * SSE2 blit routines (DESIGN.md 12.12). The save buffer is for
     * EngSaveFloatingPointState, used under the device lock that every
     * DirectDraw callback holds; NULL if SSE2 is unavailable.
     */
    PVOID pvFloatSave;
    ULONG cjFloatSave;
    BOOL bSimd;                 /* use the SSE2 routines (needs pvFloatSave) */
    ULONG ulSimdMinPixels;      /* smaller blits stay scalar */
    ULONG cSimdBlits;

    /* Bounds gathered within one drawing call; guarded by GDI's device lock. */
    BOOL bDirty;
    RECTL rclDirty;

    /* The miniport's shared flush slots (DESIGN.md section 8), or NULL: then every flush is an IOCTL. */
    VIOGPU_FLUSH_SHARED *pShared;
} PDEV, *PPDEV;

/* enable.c */
BOOL bSetMode(PPDEV ppdev);

/* ddraw.c */
VOID vInitSimd(VOID);
VOID vEnableSimd(PPDEV ppdev);
VOID vDisableSimd(PPDEV ppdev);
VOID vSimdControl(PPDEV ppdev, const VIOGPU_SIMD_CONTROL *pControl, VIOGPU_SIMD_STATE *pState);
VOID vOverlayComposite(PPDEV ppdev, const RECTL *prcl);
VOID vOverlayAssertMode(PPDEV ppdev);
VOID vFlipReset(PPDEV ppdev);

/* draw.c */
#define FLUSH_HOOKS (HOOK_BITBLT | HOOK_COPYBITS | HOOK_STRETCHBLT | HOOK_STRETCHBLTROP | \
                     HOOK_PLGBLT | HOOK_TEXTOUT | HOOK_PAINT | HOOK_LINETO | \
                     HOOK_STROKEPATH | HOOK_FILLPATH | HOOK_STROKEANDFILLPATH | \
                     HOOK_ALPHABLEND | HOOK_TRANSPARENTBLT | HOOK_GRADIENTFILL)

VOID vDirtyAll(PPDEV ppdev);
VOID vFlush(PPDEV ppdev);
VOID vFlushRect(PPDEV ppdev, const RECTL *prcl);

/* debug.c */
#if DBG
VOID __cdecl DbgLog(const char *pszFormat, ...);
#define LOG(args) DbgLog args
#else
#define LOG(args)
#endif

#endif /* VIOGPUD_DRIVER_H */
