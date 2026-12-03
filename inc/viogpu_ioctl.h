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
 * Measurement controls. Any process can send these escapes, so a free build
 * only lets them change the driver's settings (or run the probe below) when
 * this value is 1, as a REG_DWORD; it is read once at boot. Checked builds
 * always do. Without it, reading the settings and counters still works and
 * a change is refused as a whole. DESIGN.md section 6.3.
 *
 *     reg add HKLM\SYSTEM\CurrentControlSet\Services\viogpu\Parameters
 *         /v AllowTuning /t REG_DWORD /d 1 /f
 */
#define VIOGPU_TUNING_KEY       L"viogpu\\Parameters"   /* under Services */
#define VIOGPU_TUNING_VALUE     L"AllowTuning"

/*
 * Flush hold-off (DESIGN.md section 8): read the flush counters and
 * optionally change the hold-off, for measurements. A change fails with
 * ERROR_ACCESS_DENIED, leaving every setting as it was, unless tuning is
 * allowed (above).
 * Input: VIOGPU_FLUSH_CONTROL. Output: VIOGPU_FLUSH_STATS.
 */
#define IOCTL_VIOGPU_FLUSH_CONTROL      VIOGPU_CTL_CODE(5)

#define VIOGPU_HOLDOFF_KEEP     0xFFFFFFFF  /* leave the hold-off as it is */
#define VIOGPU_HOLDOFF_MAX_MS   100

typedef struct _VIOGPU_FLUSH_CONTROL {
    ULONG HoldOffMs;    /* 0 turns the hold-off off; VIOGPU_HOLDOFF_KEEP only reads */
    ULONG Note;         /* written to the debug log with the counters */
    ULONG BurstMaxMs;   /* longest hold-off during a burst; at or below HoldOffMs keeps it fixed; KEEP leaves it */
    ULONG Shared;       /* 1 lets the display driver use the shared slots (below), 0 stops it; KEEP leaves it */
    ULONG SharedCursor; /* 1 lets the display driver send pointer moves itself (below), 0 stops it; KEEP leaves it */
} VIOGPU_FLUSH_CONTROL;

typedef struct _VIOGPU_FLUSH_STATS {
    ULONG HoldOffMs;    /* in effect after this call */
    ULONG BurstMaxMs;   /* in effect after this call */
    ULONG Shared;       /* in effect after this call */
    ULONG SharedRequests; /* rectangles the display driver left in the shared slots */
    ULONG Requests;     /* rectangles sent: IOCTL_VIOGPU_FLUSH calls and SharedRequests */
    ULONG Submits;      /* batches put on the control queue (one kick each) */
    ULONG Rects;        /* rectangles in those batches */
    ULONG TimerFires;   /* hold-off timer expiries */
    ULONG SourceOffset; /* where the host reads the screen from (DESIGN.md 12.4), for ddtest flip */
    ULONG SharedCursor; /* in effect after this call */
    ULONG CursorMoves;  /* MOVE_CURSOR commands the display driver sent itself */
    ULONG CursorLeft;   /* moves it left for the miniport, the queue being busy */
    ULONG CursorSends;  /* cursor commands the miniport sent */
    ULONG Tuning;       /* 1 if the controls may change settings (above) */
} VIOGPU_FLUSH_STATS;

/* The same for user mode, through ExtEscape, with the same two structures. */
#define VIOGPU_ESCAPE_FLUSH_CONTROL         0x00011002

/*
 * Shared flush slots (DESIGN.md section 8). Each IOCTL costs far more than
 * the drawing it reports under a hypervisor, so while the miniport has a
 * batch in flight or a hold-off running it arms these slots, and the display
 * driver merges its rectangle into one with a compare-exchange instead of
 * calling IOCTL_VIOGPU_FLUSH. The miniport collects them when its timer or a
 * completion comes, and disarms them once it is idle with nothing waiting.
 *
 * A slot is one 64-bit word: VIOGPU_SLOT_ARMED, and a rectangle of four
 * 15-bit coordinates, all zero when empty. Only the miniport arms and
 * disarms; the display driver only writes a slot that is armed, so a slot
 * that is not armed is always 0. Output: PVOID, the kernel address of a
 * VIOGPU_FLUSH_SHARED, which stays valid while the miniport is loaded.
 */
#define IOCTL_VIOGPU_GET_FLUSH_SHARED   VIOGPU_CTL_CODE(8)

#define VIOGPU_SHARED_SLOTS     4
#define VIOGPU_SLOT_ARMED       0x8000000000000000ULL
#define VIOGPU_SLOT_COORD_MAX   0x7FFF

/*
 * Pointer moves without the IOCTL (DESIGN.md 5.5). The display driver sends
 * a plain MOVE_CURSOR on the cursor queue itself, through the ring and the
 * notify register the miniport describes here, while the miniport keeps the
 * gate open: the pointer shown, its shape on the host, nothing else waiting.
 * Everything else (shape, show, hide) still goes through the IOCTLs.
 *
 * The gate is one 64-bit word changed only by compare-exchange. Either side
 * takes the cursor queue by setting BUSY and gives it back by clearing it.
 * The display driver takes it only while OPEN; the miniport, finding it BUSY
 * (its DPC can interrupt the display driver), sets WANT instead and leaves,
 * and the display driver then calls IOCTL_VIOGPU_MOVE_CURSOR, which lets the
 * miniport do what it came for. The low 32 bits hold the pointer's latest
 * hot spot position, 16 signed bits each, written by whoever holds BUSY.
 *
 * The queue runs without interrupts. A command is complete once the used
 * index passes LastUsed. If the last command is still in flight, the sender
 * asks for an interrupt, looks again, and if it is still in flight the
 * display driver leaves PENDING for the miniport's DPC to send the latest
 * position, as the miniport does with its own commands.
 */
#define VIOGPU_GATE_OPEN        0x8000000000000000ULL
#define VIOGPU_GATE_BUSY        0x4000000000000000ULL
#define VIOGPU_GATE_WANT        0x2000000000000000ULL
#define VIOGPU_GATE_PENDING     0x1000000000000000ULL
#define VIOGPU_GATE_POS_MASK    0x00000000FFFFFFFFULL
#define VIOGPU_GATE_PACK(x, y)  ((ULONGLONG)(USHORT)(SHORT)(x) | ((ULONGLONG)(USHORT)(SHORT)(y) << 16))
#define VIOGPU_GATE_X(g)        ((LONG)(SHORT)(USHORT)((ULONGLONG)(g) & 0xFFFF))
#define VIOGPU_GATE_Y(g)        ((LONG)(SHORT)(USHORT)(((ULONGLONG)(g) >> 16) & 0xFFFF))
#define VIOGPU_GATE_POS_MAX     0x7FFF

/* VIRTIO_GPU_UPDATE_CURSOR as 32-bit words; the position is the image's top-left corner. */
#define VIOGPU_MOVE_WORDS       14
#define VIOGPU_MOVE_X           7
#define VIOGPU_MOVE_Y           8
#define VIOGPU_MOVE_HOT_X       11
#define VIOGPU_MOVE_HOT_Y       12

#define VIOGPU_RING_NO_INTERRUPT 1  /* VRING_AVAIL_F_NO_INTERRUPT */

typedef struct _VIOGPU_CURSOR_SHARED {
    volatile LONGLONG Gate;
    ULONG Move[VIOGPU_MOVE_WORDS];  /* a MOVE_CURSOR for the current shape, valid while OPEN */
    /* The cursor queue, set up once the device runs; used only with BUSY held. */
    volatile ULONG *Command;        /* the command buffer descriptor 0 points at */
    volatile USHORT *AvailFlags;
    volatile USHORT *AvailIdx;
    volatile USHORT *AvailRing;
    volatile USHORT *UsedIdx;
    volatile USHORT *Notify;
    USHORT QueueSize;
    USHORT QueueIndex;
    USHORT LastUsed;
    USHORT InFlight;
    volatile LONG Moves;            /* only the display driver writes these two */
    volatile LONG Left;
} VIOGPU_CURSOR_SHARED;

typedef struct _VIOGPU_FLUSH_SHARED {
    volatile LONGLONG Slot[VIOGPU_SHARED_SLOTS];
    volatile LONG Requests;     /* rectangles the display driver merged into a slot */
    VIOGPU_CURSOR_SHARED Cursor;
} VIOGPU_FLUSH_SHARED;

#define VIOGPU_SLOT_PACK(l, t, r, b) \
    ((ULONGLONG)(l) | ((ULONGLONG)(t) << 15) | ((ULONGLONG)(r) << 30) | ((ULONGLONG)(b) << 45))
#define VIOGPU_SLOT_LEFT(s)     ((LONG)((ULONGLONG)(s) & 0x7FFF))
#define VIOGPU_SLOT_TOP(s)      ((LONG)(((ULONGLONG)(s) >> 15) & 0x7FFF))
#define VIOGPU_SLOT_RIGHT(s)    ((LONG)(((ULONGLONG)(s) >> 30) & 0x7FFF))
#define VIOGPU_SLOT_BOTTOM(s)   ((LONG)(((ULONGLONG)(s) >> 45) & 0x7FFF))
#define VIOGPU_SLOT_RECT_MASK   0x0FFFFFFFFFFFFFFFULL

/* The compiler's cmpxchg8b, for both kernel components (and nothing else to import). */
LONGLONG __cdecl _InterlockedCompareExchange64(LONGLONG volatile *Destination,
                                               LONGLONG Exchange, LONGLONG Comparand);
#pragma intrinsic(_InterlockedCompareExchange64)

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
 * VIOGPU_SIMD_STATE out; returns a positive value on success. A change
 * fails unless tuning is allowed (VIOGPU_TUNING_VALUE); reading does not.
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

/*
 * IOCTL timing probe, for measurements: where an escape that reaches the
 * miniport spends its time, and what single operations cost inside the
 * miniport. ExtEscape with VIOGPU_ESCAPE_PROBE and a VIOGPU_PROBE in and out;
 * the display driver passes it on as IOCTL_VIOGPU_PROBE. Each side reads the
 * time stamp counter as the call passes, and the miniport runs Count
 * iterations of Test between its two readings. Refused with
 * ERROR_ACCESS_DENIED unless tuning is allowed (VIOGPU_TUNING_VALUE): a long
 * loop holds up the miniport's other requests.
 */
#define IOCTL_VIOGPU_PROBE              VIOGPU_CTL_CODE(9)
#define VIOGPU_ESCAPE_PROBE                 0x00011006

#define VIOGPU_PROBE_NONE       0
#define VIOGPU_PROBE_TSC        1   /* read the time stamp counter */
#define VIOGPU_PROBE_IRQL       2   /* VideoPortGetCurrentIrql, which the APIC HALs read from the TPR */
#define VIOGPU_PROBE_SPINLOCK   3   /* take and drop a spin lock: to DISPATCH_LEVEL and back */
#define VIOGPU_PROBE_SYNC       4   /* VideoPortSynchronizeExecution with the interrupt */
#define VIOGPU_PROBE_QPC        5   /* VideoPortQueryPerformanceCounter */
#define VIOGPU_PROBE_MMIO       6   /* read the virtio device status register */
#define VIOGPU_PROBE_PORT       7   /* read VGA port 0x3CC */
#define VIOGPU_PROBE_TESTS      8
#define VIOGPU_PROBE_MAX_COUNT  100000

typedef struct _VIOGPU_PROBE {
    ULONG Test;             /* VIOGPU_PROBE_* */
    ULONG Count;            /* iterations of Test */
    ULONG Irql;             /* out: the IRQL HwStartIO runs at */
    ULONG Reserved;
    ULONGLONG Escape;       /* out: DrvEscape entered */
    ULONGLONG Call;         /* out: EngDeviceIoControl called */
    ULONGLONG Enter;        /* out: HwStartIO entered */
    ULONGLONG Leave;        /* out: HwStartIO returning */
    ULONGLONG Return;       /* out: EngDeviceIoControl returned */
} VIOGPU_PROBE;

unsigned __int64 __rdtsc(void);
#pragma intrinsic(__rdtsc)

#endif /* VIOGPU_IOCTL_H */
