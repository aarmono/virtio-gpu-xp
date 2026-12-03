/*
 * Private interface between the display driver (viogpud.dll) and the
 * miniport (viogpu.sys). DESIGN.md section 6.3.
 */

#ifndef VIOGPU_IOCTL_H
#define VIOGPU_IOCTL_H

#define VIOGPU_CTL_CODE(n) \
    CTL_CODE(FILE_DEVICE_VIDEO, 0x800 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)

/*
 * Push a rectangle of the framebuffer to the host.
 * Input: VIOGPU_RECT in screen pixels, right and bottom exclusive (a RECTL).
 */
#define IOCTL_VIOGPU_FLUSH      VIOGPU_CTL_CODE(0)

typedef struct _VIOGPU_RECT {
    LONG Left;
    LONG Top;
    LONG Right;
    LONG Bottom;
} VIOGPU_RECT;

/*
 * Hardware cursor. The shape lives in a VIOGPU_CURSOR_SIZE square of 32-bit
 * B,G,R,A pixels owned by the miniport; the display driver writes it directly.
 * X and Y are the hot spot's screen position.
 */
#define VIOGPU_CURSOR_SIZE      64

/* Output: PVOID, the kernel address of the cursor pixel buffer. */
#define IOCTL_VIOGPU_GET_CURSOR_BUFFER  VIOGPU_CTL_CODE(1)

/* Input: VIOGPU_CURSOR_SHAPE. The pixels are already in the buffer. */
#define IOCTL_VIOGPU_SET_CURSOR         VIOGPU_CTL_CODE(2)

/* Input: VIOGPU_CURSOR_POS. */
#define IOCTL_VIOGPU_MOVE_CURSOR        VIOGPU_CTL_CODE(3)

typedef struct _VIOGPU_CURSOR_POS {
    LONG X;
    LONG Y;
    ULONG Visible;
} VIOGPU_CURSOR_POS;

typedef struct _VIOGPU_CURSOR_SHAPE {
    VIOGPU_CURSOR_POS Pos;
    ULONG HotX;
    ULONG HotY;
} VIOGPU_CURSOR_SHAPE;

/*
 * Host resize (DESIGN.md 5.6). The miniport tracks the size the host would
 * like the guest to use; ChangeCount goes up each time that size changes.
 * Output: VIOGPU_PREFERRED_MODE.
 */
#define IOCTL_VIOGPU_GET_PREFERRED_MODE VIOGPU_CTL_CODE(4)

typedef struct _VIOGPU_PREFERRED_MODE {
    ULONG Width;
    ULONG Height;
    ULONG ChangeCount;
} VIOGPU_PREFERRED_MODE;

/*
 * The same query for user mode: ExtEscape on a display DC with this code and
 * a VIOGPU_PREFERRED_MODE output buffer. Returns a positive value on success.
 */
#define VIOGPU_ESCAPE_GET_PREFERRED_MODE    0x00011001

/*
 * Flush hold-off (DESIGN.md section 8): read the flush counters and
 * optionally change the hold-off, for measurements.
 * Input: VIOGPU_FLUSH_CONTROL. Output: VIOGPU_FLUSH_STATS.
 */
#define IOCTL_VIOGPU_FLUSH_CONTROL      VIOGPU_CTL_CODE(5)

#define VIOGPU_HOLDOFF_KEEP     0xFFFFFFFF  /* leave the hold-off as it is */
#define VIOGPU_HOLDOFF_MAX_MS   100

typedef struct _VIOGPU_FLUSH_CONTROL {
    ULONG HoldOffMs;    /* 0 turns the hold-off off; VIOGPU_HOLDOFF_KEEP only reads */
    ULONG Note;         /* written to the debug log with the counters */
    ULONG BurstMaxMs;   /* longest hold-off during a burst; at or below HoldOffMs keeps it fixed; KEEP leaves it */
} VIOGPU_FLUSH_CONTROL;

typedef struct _VIOGPU_FLUSH_STATS {
    ULONG HoldOffMs;    /* in effect after this call */
    ULONG BurstMaxMs;   /* in effect after this call */
    ULONG Requests;     /* IOCTL_VIOGPU_FLUSH calls with a non-empty rectangle */
    ULONG Submits;      /* batches put on the control queue (one kick each) */
    ULONG Rects;        /* rectangles in those batches */
    ULONG TimerFires;   /* hold-off timer expiries */
    ULONG SourceOffset; /* where the host reads the screen from (DESIGN.md 12.4), for ddtest flip */
} VIOGPU_FLUSH_STATS;

/* The same for user mode, through ExtEscape, with the same two structures. */
#define VIOGPU_ESCAPE_FLUSH_CONTROL         0x00011002

/*
 * Transfer source (DESIGN.md 12.4): the byte offset into video memory from
 * which the host reads the screen, at the screen's stride. 0 is the primary.
 * The miniport queues a full-screen flush. Input: ULONG offset.
 */
#define IOCTL_VIOGPU_SET_SOURCE         VIOGPU_CTL_CODE(6)

/*
 * The same for user mode, in checked builds of the display driver only, for
 * testing: ExtEscape with a ULONG offset in, nothing out.
 */
#define VIOGPU_ESCAPE_SET_SOURCE            0x00011003

/*
 * Video memory layout (DESIGN.md 12.3). Offsets are from the start of the
 * framebuffer mapping. HeapBytes and CompositeBytes are 0 if the miniport
 * could only allocate the primary region. Output: VIOGPU_VIDEO_MEMORY.
 */
#define IOCTL_VIOGPU_GET_VIDEO_MEMORY   VIOGPU_CTL_CODE(7)

typedef struct _VIOGPU_VIDEO_MEMORY {
    ULONG TotalBytes;
    ULONG PrimaryBytes;
    ULONG HeapOffset;
    ULONG HeapBytes;
    ULONG CompositeOffset;
    ULONG CompositeBytes;
} VIOGPU_VIDEO_MEMORY;

/*
 * The same layout for user mode: ExtEscape with no input and a
 * VIOGPU_VIDEO_MEMORY output buffer; returns a positive value on success.
 * The offsets also hold in a DirectDraw application's mapping of video
 * memory, which starts at the primary surface, so ddtest can read the
 * overlay's composite region (DESIGN.md 12.6).
 */
#define VIOGPU_ESCAPE_GET_VIDEO_MEMORY      0x00011005

/*
 * SIMD blit routines (DESIGN.md 12.12), handled by the display driver alone:
 * read the state and optionally switch the SSE2 routines off or on, or
 * change the smallest blit they are used for, so that measurements can
 * compare both in one boot. ExtEscape with VIOGPU_SIMD_CONTROL in and
 * VIOGPU_SIMD_STATE out; returns a positive value on success.
 */
#define VIOGPU_ESCAPE_SIMD_CONTROL          0x00011004

#define VIOGPU_SIMD_KEEP        0xFFFFFFFF  /* leave the setting as it is */

typedef struct _VIOGPU_SIMD_CONTROL {
    ULONG Enable;       /* 0 scalar only, 1 SSE2 where it applies (if available) */
    ULONG MinPixels;    /* blits of fewer pixels stay scalar */
} VIOGPU_SIMD_CONTROL;

typedef struct _VIOGPU_SIMD_STATE {
    ULONG Available;    /* the system enabled SSE2 and the driver can save the FPU state */
    ULONG Enabled;      /* in effect after this call */
    ULONG MinPixels;
    ULONG SimdBlits;    /* blits that ran an SSE2 routine since the PDEV was enabled */
    ULONG SaveBytes;    /* EngSaveFloatingPointState's buffer size, 0 if unavailable */
    ULONG Tcg;          /* running under QEMU's TCG, where the SSE2 routines start off */
} VIOGPU_SIMD_STATE;

#endif /* VIOGPU_IOCTL_H */
