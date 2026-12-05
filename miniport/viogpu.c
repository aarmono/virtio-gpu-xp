/*
 * viogpu.sys - virtio-gpu video miniport for Windows XP.
 *
 * Stage 1 of DESIGN.md: PCI/virtio transport, device bring-up, mode list,
 * mode set, the standard IOCTLs, reset and power.
 *
 * Screen updates (IOCTL_VIOGPU_FLUSH) are asynchronous: a request is merged
 * into a pending rectangle, at most one TRANSFER/FLUSH pair is in flight, and
 * the completion DPC sends whatever accumulated meanwhile (DESIGN.md
 * section 8). Bring-up and mode-set commands are synchronous: submit, kick,
 * and poll with the lock held.
 *
 * The hardware cursor (DESIGN.md 5.4, 5.5) is asynchronous too: a shape is
 * transferred on the control queue, and UPDATE_CURSOR / MOVE_CURSOR go out
 * one at a time on the cursor queue, keeping only the latest state. Plain
 * moves are sent by the display driver itself through a gate in the shared
 * block (viogpu_ioctl.h), and the cursor queue runs without interrupts.
 *
 * Host resize (DESIGN.md 5.6): a config interrupt only sets a flag. The next
 * IOCTL_VIOGPU_GET_PREFERRED_MODE, polled by the resize helper through the
 * display driver, acknowledges the event, re-reads the display info and adds
 * the new size to the mode list.
 *
 * DirectDraw (DESIGN.md sections 7 and 12): video memory is the framebuffer
 * plus an off-screen heap and an overlay composite region, all backing
 * resource 1. IOCTL_VIDEO_SHARE_VIDEO_MEMORY maps it into the calling process
 * through an MDL, and IOCTL_VIOGPU_SET_SOURCE chooses which screen-sized
 * region of it the host reads.
 */

#include "dderror.h"
#include "devioctl.h"
#include "miniport.h"
#include "ntddvdeo.h"
#include "video.h"
#include <stddef.h>
#include <stdarg.h>
#include "virtio_gpu.h"
#include "viogpu_ioctl.h"

/* videoprt has no call that returns a physical address for RAM. */
__declspec(dllimport) PHYSICAL_ADDRESS __stdcall MmGetPhysicalAddress(PVOID BaseAddress);

/*
 * Nor one that maps RAM into a process, which DirectDraw needs for the
 * framebuffer (DESIGN.md section 7). An MDL is opaque here; the header that
 * defines it cannot be mixed with miniport.h.
 */
__declspec(dllimport) PVOID __stdcall IoAllocateMdl(PVOID VirtualAddress, ULONG Length,
                                                    BOOLEAN SecondaryBuffer, BOOLEAN ChargeQuota,
                                                    PVOID Irp);
__declspec(dllimport) VOID __stdcall MmBuildMdlForNonPagedPool(PVOID Mdl);
__declspec(dllimport) PVOID __stdcall MmMapLockedPagesSpecifyCache(PVOID Mdl, CCHAR AccessMode,
                                                                   ULONG CacheType,
                                                                   PVOID BaseAddress,
                                                                   ULONG BugCheckOnFailure,
                                                                   ULONG Priority);
__declspec(dllimport) VOID __stdcall MmUnmapLockedPages(PVOID BaseAddress, PVOID Mdl);

/*
 * Video memory for DirectDraw (DESIGN.md 12.3) is too large for pool, so it
 * comes as loose pages described by an MDL and mapped into system space.
 */
__declspec(dllimport) PVOID __stdcall MmAllocatePagesForMdl(PHYSICAL_ADDRESS LowAddress,
                                                            PHYSICAL_ADDRESS HighAddress,
                                                            PHYSICAL_ADDRESS SkipBytes,
                                                            SIZE_T TotalBytes);
__declspec(dllimport) VOID __stdcall MmFreePagesFromMdl(PVOID Mdl);
__declspec(dllimport) VOID __stdcall ExFreePool(PVOID P);

/* The start of an x86 MDL, for the byte count MmAllocatePagesForMdl achieved. */
typedef struct _VIOGPU_MDL_HEADER {
    PVOID Next;
    SHORT Size;
    SHORT MdlFlags;
    PVOID Process;
    PVOID MappedSystemVa;
    PVOID StartVa;
    ULONG ByteCount;
    ULONG ByteOffset;
} VIOGPU_MDL_HEADER;

#define VIOGPU_KERNEL_MODE          0       /* KPROCESSOR_MODE KernelMode */

/*
 * Nor a one-shot timer shorter than a second, which the flush hold-off needs
 * (DESIGN.md section 8). KTIMER and KDPC are opaque here for the same reason
 * as the MDL; on 32-bit XP they are 40 and 32 bytes.
 */
__declspec(dllimport) VOID __stdcall KeInitializeTimer(PVOID Timer);
__declspec(dllimport) VOID __stdcall KeInitializeDpc(PVOID Dpc, PVOID DeferredRoutine,
                                                     PVOID DeferredContext);
__declspec(dllimport) BOOLEAN __stdcall KeSetTimer(PVOID Timer, LARGE_INTEGER DueTime, PVOID Dpc);

#define VIOGPU_KOBJECT_QWORDS       8       /* 64 bytes: room for either object */

/*
 * Nor a read of the driver's service key, where the measurement switch
 * (VIOGPU_TUNING_VALUE) lives at a path that does not depend on the install.
 * VideoPortGetRegistryParameters reads the device's own key, whose name
 * holds a GUID chosen at install time.
 */
typedef LONG (__stdcall *VIOGPU_QUERY_ROUTINE)(PWSTR ValueName, ULONG ValueType, PVOID ValueData,
                                               ULONG ValueLength, PVOID Context, PVOID EntryContext);

typedef struct _VIOGPU_QUERY_TABLE {    /* RTL_QUERY_REGISTRY_TABLE */
    VIOGPU_QUERY_ROUTINE QueryRoutine;
    ULONG Flags;
    PWSTR Name;
    PVOID EntryContext;
    ULONG DefaultType;
    PVOID DefaultData;
    ULONG DefaultLength;
} VIOGPU_QUERY_TABLE;

__declspec(dllimport) LONG __stdcall RtlQueryRegistryValues(ULONG RelativeTo, const WCHAR *Path,
                                                            VIOGPU_QUERY_TABLE *QueryTable,
                                                            PVOID Context, PVOID Environment);

#define VIOGPU_RTL_REGISTRY_SERVICES    1
#define VIOGPU_REG_DWORD                4

#ifndef ERROR_ACCESS_DENIED     /* not in dderror.h; any failure fails EngDeviceIoControl */
#define ERROR_ACCESS_DENIED             5L
#endif

#define VIOGPU_USER_MODE            1       /* KPROCESSOR_MODE UserMode */
#define VIOGPU_MM_CACHED            1       /* MEMORY_CACHING_TYPE MmCached */
#define VIOGPU_NORMAL_PAGE_PRIORITY 16      /* MM_PAGE_PRIORITY NormalPagePriority */
#define VIOGPU_CURRENT_PROCESS      ((HANDLE)(LONG_PTR)-1)

#define VIOGPU_PAGE_SIZE        4096
#define VIOGPU_QUEUE_SIZE       64          /* ring fits one page at this size */
#define VIOGPU_NUM_QUEUES       2
#define VIOGPU_MAX_MODES        24
#define VIOGPU_MAX_WIDTH        1920
#define VIOGPU_MAX_HEIGHT       1200
#define VIOGPU_FB_BYTES         (VIOGPU_MAX_WIDTH * VIOGPU_MAX_HEIGHT * 4)
#define VIOGPU_FB_RESOURCE      1
#define VIOGPU_NO_MODE          0xFFFFFFFF

/*
 * Video memory (DESIGN.md 12.3): the primary region (the GDI framebuffer),
 * then DirectDraw's off-screen heap, then the overlay composite. All of it
 * backs resource 1. If it cannot be had, the primary region alone is
 * allocated as before and DirectDraw gets no heap.
 */
#define VIOGPU_HEAP_BYTES       (24 * 1024 * 1024)
#define VIOGPU_COMPOSITE_BYTES  VIOGPU_FB_BYTES
#define VIOGPU_VRAM_BYTES       (VIOGPU_FB_BYTES + VIOGPU_HEAP_BYTES + VIOGPU_COMPOSITE_BYTES)
C_ASSERT(VIOGPU_HEAP_BYTES % 4096 == 0);

/* Ring layout inside a queue's page. */
#define VIOGPU_AVAIL_OFFSET     (VIOGPU_QUEUE_SIZE * sizeof(VRING_DESC))
#define VIOGPU_USED_OFFSET      1160
C_ASSERT(VIOGPU_AVAIL_OFFSET + 4 + 2 * VIOGPU_QUEUE_SIZE + 2 <= VIOGPU_USED_OFFSET);
C_ASSERT(VIOGPU_USED_OFFSET + 4 + 8 * VIOGPU_QUEUE_SIZE + 2 <= VIOGPU_PAGE_SIZE);

/* One backing entry per video memory page in the worst case; QEMU takes 16384. */
#define VIOGPU_MAX_ENTRIES      (VIOGPU_VRAM_BYTES / VIOGPU_PAGE_SIZE)
C_ASSERT(VIOGPU_MAX_ENTRIES <= 16384);
#define VIOGPU_ENTRY_BYTES      (VIOGPU_MAX_ENTRIES * sizeof(VIRTIO_GPU_MEM_ENTRY))
C_ASSERT(VIOGPU_FB_BYTES % VIOGPU_PAGE_SIZE == 0);

/*
 * DMA block: one page per queue, one page of command/response buffers, one
 * page of flush slots, then the framebuffer's backing entry array.
 */
#define VIOGPU_SLOT_PAGE_OFFSET ((VIOGPU_NUM_QUEUES + 1) * VIOGPU_PAGE_SIZE)
#define VIOGPU_ENTRY_OFFSET     ((VIOGPU_NUM_QUEUES + 2) * VIOGPU_PAGE_SIZE)
#define VIOGPU_ENTRY_PAGES      ((VIOGPU_ENTRY_BYTES + VIOGPU_PAGE_SIZE - 1) / VIOGPU_PAGE_SIZE)

/* The cursor shape buffer follows, so it is contiguous and page aligned. */
#define VIOGPU_CURSOR_RESOURCE  2
#define VIOGPU_CURSOR_BYTES     (VIOGPU_CURSOR_SIZE * VIOGPU_CURSOR_SIZE * 4)
#define VIOGPU_CURSOR_OFFSET    (VIOGPU_ENTRY_OFFSET + VIOGPU_ENTRY_PAGES * VIOGPU_PAGE_SIZE)
#define VIOGPU_DMA_BYTES        (VIOGPU_CURSOR_OFFSET + VIOGPU_CURSOR_BYTES)
#define VIOGPU_CMD_OFFSET       0
#define VIOGPU_CMD_BYTES        256
#define VIOGPU_RESP_OFFSET      VIOGPU_CMD_BYTES
#define VIOGPU_RESP_BYTES       sizeof(VIRTIO_GPU_RESP_EDID)
C_ASSERT(VIOGPU_RESP_OFFSET + VIOGPU_RESP_BYTES <= VIOGPU_PAGE_SIZE);

/* The asynchronous cursor requests have their own buffers in the same page. */
#define VIOGPU_FLUSH_OFFSET     2048
#define VIOGPU_CURSOR_XFER_CMD  256     /* control queue: cursor shape transfer */
#define VIOGPU_CURSOR_XFER_RESP 320
#define VIOGPU_CURSOR_ENTRY     384     /* the cursor resource's backing entry */
#define VIOGPU_CURSOR_CMD       448     /* cursor queue: UPDATE_CURSOR / MOVE_CURSOR */
#define VIOGPU_SHARED_OFFSET    512     /* VIOGPU_FLUSH_SHARED; never given to the device */
C_ASSERT(VIOGPU_CURSOR_CMD + sizeof(VIRTIO_GPU_UPDATE_CURSOR) <= VIOGPU_SHARED_OFFSET);
C_ASSERT(VIOGPU_SHARED_OFFSET % 8 == 0);
C_ASSERT(VIOGPU_FLUSH_OFFSET + VIOGPU_SHARED_OFFSET + sizeof(VIOGPU_FLUSH_SHARED) <= VIOGPU_PAGE_SIZE);
C_ASSERT(VIOGPU_RESP_OFFSET + VIOGPU_RESP_BYTES <= VIOGPU_FLUSH_OFFSET);

/*
 * Screen updates go out in batches of up to VIOGPU_FLUSH_SLOTS rectangles,
 * each a TRANSFER_TO_HOST_2D and RESOURCE_FLUSH pair with its own buffers in
 * the slot page and its own descriptors.
 */
#define VIOGPU_FLUSH_SLOTS      4
#define VIOGPU_SLOT_BYTES       256
#define VIOGPU_TRANSFER_CMD     0       /* offsets within a slot */
#define VIOGPU_TRANSFER_RESP    64
#define VIOGPU_FLUSH_CMD        128
#define VIOGPU_FLUSH_RESP       192
C_ASSERT(VIOGPU_FLUSH_SLOTS * VIOGPU_SLOT_BYTES <= VIOGPU_PAGE_SIZE);

/*
 * Rectangles are merged while they wait if the union covers at most this many
 * pixels that neither covers alone; copying that much costs less than another
 * command.
 */
#define VIOGPU_MERGE_SLACK      4096

/*
 * After a batch goes out, hold the next one back this long (DESIGN.md
 * section 8). The timer fires on a clock tick, so anything from 1 up to the
 * tick length means "at the next tick". 0 turns the hold-off off.
 */
#define VIOGPU_FLUSH_HOLDOFF_MS 1

/*
 * While drawing keeps arriving within the hold-off, each window is twice the
 * last, up to this cap; a window that catches nothing ends the burst and the
 * next one is VIOGPU_FLUSH_HOLDOFF_MS again (DESIGN.md section 8). A cap at
 * or below the hold-off keeps it fixed.
 */
#define VIOGPU_FLUSH_BURST_MAX_MS 8

/*
 * Control-queue descriptors are assigned statically, so the head index in a
 * used-ring entry says which request completed.
 */
#define VIOGPU_DESC_SYNC        0       /* 0..2: synchronous command */
#define VIOGPU_DESC_CURSOR_XFER 7       /* 7..8: cursor shape TRANSFER_TO_HOST_2D */
#define VIOGPU_DESC_SLOT        9       /* four per flush slot: transfer, flush */
#define VIOGPU_DESC_COUNT       (VIOGPU_DESC_SLOT + 4 * VIOGPU_FLUSH_SLOTS)
C_ASSERT(VIOGPU_DESC_COUNT <= VIOGPU_QUEUE_SIZE);

/* 20 us stalls; about two seconds before a command is declared lost. */
#define VIOGPU_POLL_STALL_US    20
#define VIOGPU_POLL_LIMIT       100000

typedef struct _VIOGPU_QUEUE {
    USHORT Index;
    USHORT Size;
    USHORT LastUsed;
    ULONGLONG PagePa;
    VRING_DESC *Desc;
    volatile VRING_AVAIL *Avail;
    volatile VRING_USED *Used;
    PUSHORT Notify;
} VIOGPU_QUEUE;

typedef struct _VIOGPU_MODE {
    USHORT Width;
    USHORT Height;
} VIOGPU_MODE;

typedef struct _VIOGPU_DEVICE_EXTENSION {
    /* Mapped virtio configuration structures. */
    PUCHAR CommonCfg;
    PUCHAR NotifyCfg;
    PUCHAR IsrCfg;
    PUCHAR DeviceCfg;
    ULONG NotifyCfgLength;
    ULONG NotifyOffMultiplier;

    /* Rings and command buffers. */
    PUCHAR Dma;
    ULONGLONG DmaPa;
    VIOGPU_QUEUE Queue[VIOGPU_NUM_QUEUES];
    PUCHAR Cmd;
    PUCHAR Resp;
    ULONGLONG CmdPa;
    ULONGLONG RespPa;
    PUCHAR FlushBuf;
    ULONGLONG FlushBufPa;
    PSPIN_LOCK Lock;            /* guards the queues, buffers and flush state */
    BOOLEAN Initialized;        /* HwInitialize has run, so the ISR may queue the DPC */

    /* DESIGN.md section 8. All guarded by Lock. */
    BOOLEAN SyncDone;           /* the synchronous command has completed */
    BOOLEAN HoldOffActive;      /* the hold-off timer is set and has not fired */
    BOOLEAN TimerReady;
    PUCHAR SlotBuf;             /* VIOGPU_FLUSH_SLOTS command/response buffers */
    ULONGLONG SlotBufPa;
    ULONG FlushInFlight;        /* flush pairs on the queue; 0 when idle */
    ULONG NumPending;           /* rectangles in Pending[] to send next */
    VIOGPU_RECT Pending[VIOGPU_FLUSH_SLOTS];
    ULONG HoldOffMs;            /* the first window after idle; 0 turns the hold-off off */
    ULONG BurstMaxMs;           /* the longest window during a burst */
    ULONG HoldOffNowMs;         /* the window last set */
    BOOLEAN BurstContinues;     /* the last window ended with requests waiting */
    VIOGPU_FLUSH_SHARED *Shared;    /* slots the display driver fills while we are busy */
    BOOLEAN SharedEnabled;      /* arm the slots when a batch goes out */
    BOOLEAN SharedArmed;        /* the slots are armed: a completion or the timer will collect them */
    ULONG FlushRequests;
    ULONG FlushSubmits;
    ULONG FlushRects;
    ULONG FlushTimerFires;
    ULONGLONG HoldOffTimer[VIOGPU_KOBJECT_QWORDS];  /* KTIMER */
    ULONGLONG HoldOffDpc[VIOGPU_KOBJECT_QWORDS];    /* KDPC */

    /* Hardware cursor, DESIGN.md 5.4 and 5.5. All guarded by Lock. */
    PUCHAR CursorBuffer;        /* 64x64 BGRA, written by the display driver */
    ULONGLONG CursorBufferPa;
    BOOLEAN CursorResourceCreated;
    BOOLEAN CursorShapeValid;   /* the display driver has set a shape */
    BOOLEAN CursorShapeDirty;   /* CursorBuffer is newer than the host's copy */
    BOOLEAN CursorShapeOnHost;  /* at least one transfer has completed */
    BOOLEAN CursorTransferInFlight;
    BOOLEAN CursorUpdatePending;    /* shape or visibility changed */
    BOOLEAN CursorMovePending;
    BOOLEAN CursorVisible;
    BOOLEAN SharedCursorEnabled;    /* let the display driver send moves (Shared->Cursor) */
    BOOLEAN Tuning;             /* the measurement controls may change settings (VIOGPU_TUNING_VALUE) */
    LONG CursorX;               /* hot spot position on screen */
    LONG CursorY;
    ULONG CursorHotX;
    ULONG CursorHotY;
    ULONG CursorSends;          /* cursor commands the miniport sent */

    PUCHAR FrameBuffer;         /* video memory: the primary region first */
    PVOID FrameBufferMdl;       /* for user-mode mappings; NULL if it could not be built */
    ULONG VramBytes;            /* VIOGPU_VRAM_BYTES, or VIOGPU_FB_BYTES without a heap */
    ULONG SourceOffset;         /* added to every transfer's offset (12.4); guarded by Lock */
    VIRTIO_GPU_MEM_ENTRY *Entries;  /* physical runs backing FrameBuffer */
    ULONGLONG EntriesPa;
    ULONG NumEntries;

    BOOLEAN QueuesLive;         /* device initialised and answering */
    BOOLEAN EdidNegotiated;
    BOOLEAN ResourceCreated;
    BOOLEAN ModeActive;
    BOOLEAN EdidValid;
    ULONG CurrentMode;
    ULONG NumModes;
    VIOGPU_MODE Modes[VIOGPU_MAX_MODES];

    /* Host resize, DESIGN.md 5.6. */
    BOOLEAN DisplayEventPending;    /* set by the ISR and by a device start */
    ULONG PreferredWidth;
    ULONG PreferredHeight;
    ULONG PreferredChangeCount;
    ULONG FirstCustomMode;      /* Modes[] from here on hold host-chosen sizes */
    ULONG NextCustomMode;       /* next of those to recycle when the list is full */
    UCHAR Edid[128];
} VIOGPU_DEVICE_EXTENSION, *PVIOGPU_DEVICE_EXTENSION;

static const VIOGPU_MODE ViogpuStandardModes[] = {
    {  640,  480 }, {  800,  600 }, { 1024,  768 }, { 1152,  864 },
    { 1280,  720 }, { 1280,  800 }, { 1280,  960 }, { 1280, 1024 },
    { 1366,  768 }, { 1440,  900 }, { 1600,  900 }, { 1600, 1200 },
    { 1680, 1050 }, { 1920, 1080 }, { 1920, 1200 },
};

/* ---- Debug log ---------------------------------------------------------- */

#if DBG

int __cdecl _vsnprintf(char *buffer, size_t count, const char *format, va_list args);

/*
 * Checked builds log to I/O port 0xE9, which QEMU's isa-debugcon device
 * (-debugcon file:...) writes to a host file. No kernel debugger needed.
 */
static VOID
ViogpuLogPrint(
    const char *Format,
    ...
    )
{
    char text[200];
    char *p;
    va_list args;

    va_start(args, Format);
    _vsnprintf(text, sizeof(text) - 1, Format, args);
    va_end(args);
    text[sizeof(text) - 1] = '\0';

    for (p = "viogpu: "; *p != '\0'; p++) {
        VideoPortWritePortUchar((PUCHAR)(ULONG_PTR)0xE9, (UCHAR)*p);
    }
    for (p = text; *p != '\0'; p++) {
        VideoPortWritePortUchar((PUCHAR)(ULONG_PTR)0xE9, (UCHAR)*p);
    }
}

#define ViogpuLog(args) ViogpuLogPrint args

#else

#define ViogpuLog(args)

#endif

/* ---- Register access ---------------------------------------------------- */

#define CommonRead8(ext, off)       VideoPortReadRegisterUchar((ext)->CommonCfg + (off))
#define CommonRead16(ext, off)      VideoPortReadRegisterUshort((PUSHORT)((ext)->CommonCfg + (off)))
#define CommonRead32(ext, off)      VideoPortReadRegisterUlong((PULONG)((ext)->CommonCfg + (off)))
#define CommonWrite8(ext, off, v)   VideoPortWriteRegisterUchar((ext)->CommonCfg + (off), (UCHAR)(v))
#define CommonWrite16(ext, off, v)  VideoPortWriteRegisterUshort((PUSHORT)((ext)->CommonCfg + (off)), (USHORT)(v))
#define CommonWrite32(ext, off, v)  VideoPortWriteRegisterUlong((PULONG)((ext)->CommonCfg + (off)), (ULONG)(v))

static VOID
CommonWrite64(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG Offset,
    ULONGLONG Value
    )
{
    CommonWrite32(Ext, Offset, (ULONG)Value);
    CommonWrite32(Ext, Offset + 4, (ULONG)(Value >> 32));
}

/* ---- Transport ---------------------------------------------------------- */

static VOID ViogpuDropShared(PVIOGPU_DEVICE_EXTENSION Ext);
static VOID ViogpuCursorClose(PVIOGPU_DEVICE_EXTENSION Ext);

/*
 * Put the device back in its reset state. On virtio-vga this hands the
 * display back to the VGA side. Callable at any IRQL, including bugcheck.
 */
static VOID
ViogpuResetDevice(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    ULONG i;

    Ext->QueuesLive = FALSE;
    Ext->ModeActive = FALSE;
    Ext->ResourceCreated = FALSE;

    /*
     * Whatever was on the queues will never complete. A hold-off timer that
     * is set stays set: it fires, finds nothing to send and clears its flag.
     */
    Ext->FlushInFlight = 0;
    Ext->NumPending = 0;
    Ext->SourceOffset = 0;
    ViogpuDropShared(Ext);

    /* The host forgets the cursor; CursorShapeValid lets mode set replay it. */
    Ext->CursorResourceCreated = FALSE;
    Ext->CursorShapeOnHost = FALSE;
    Ext->CursorTransferInFlight = FALSE;
    Ext->CursorUpdatePending = FALSE;
    Ext->CursorMovePending = FALSE;
    ViogpuCursorClose(Ext);

    if (Ext->CommonCfg == NULL) {
        return;
    }

    CommonWrite8(Ext, VIRTIO_COMMON_STATUS, 0);
    for (i = 0; i < 1000 && CommonRead8(Ext, VIRTIO_COMMON_STATUS) != 0; i++) {
        VideoPortStallExecution(50);
    }
}

/* ViogpuResetDevice for normal contexts, where the DPC may be running. */
static VOID
ViogpuResetDeviceLocked(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    UCHAR irql;

    VideoPortAcquireSpinLock(Ext, Ext->Lock, &irql);
    ViogpuResetDevice(Ext);
    VideoPortReleaseSpinLock(Ext, Ext->Lock, irql);
}

static BOOLEAN
ViogpuSetupQueue(
    PVIOGPU_DEVICE_EXTENSION Ext,
    USHORT Index
    )
{
    VIOGPU_QUEUE *q = &Ext->Queue[Index];
    PUCHAR page = Ext->Dma + Index * VIOGPU_PAGE_SIZE;
    USHORT size;
    ULONG notifyOffset;

    CommonWrite16(Ext, VIRTIO_COMMON_Q_SELECT, Index);
    size = CommonRead16(Ext, VIRTIO_COMMON_Q_SIZE);
    if (size < (Index == VIRTIO_GPU_QUEUE_CONTROL ? VIOGPU_DESC_COUNT : 2)) {
        ViogpuLog(("queue %u: size %u unusable\n", Index, size));
        return FALSE;
    }

    /* The driver may shrink a queue; one page holds a 64-entry ring. */
    if (size > VIOGPU_QUEUE_SIZE) {
        size = VIOGPU_QUEUE_SIZE;
    }
    CommonWrite16(Ext, VIRTIO_COMMON_Q_SIZE, size);

    VideoPortZeroMemory(page, VIOGPU_PAGE_SIZE);
    /* A smaller device queue keeps the page layout and uses fewer entries. */
    q->Index = Index;
    q->Size = size;
    q->LastUsed = 0;
    q->PagePa = Ext->DmaPa + Index * VIOGPU_PAGE_SIZE;
    q->Desc = (VRING_DESC *)page;
    q->Avail = (volatile VRING_AVAIL *)(page + VIOGPU_AVAIL_OFFSET);
    q->Used = (volatile VRING_USED *)(page + VIOGPU_USED_OFFSET);

    /*
     * The control queue completes through the DPC. The cursor queue is
     * reclaimed by polling when the next command goes out, and asks for an
     * interrupt only while a command waits behind one in flight.
     */
    q->Avail->Flags = Index == VIRTIO_GPU_QUEUE_CURSOR ? VRING_AVAIL_F_NO_INTERRUPT : 0;

    if (Index == VIRTIO_GPU_QUEUE_CURSOR) {
        /*
         * Every cursor command, the miniport's or the display driver's, is
         * one device-readable descriptor (the device writes no response
         * here): descriptor 0, always pointing at the same buffer.
         */
        VIOGPU_CURSOR_SHARED *c = &Ext->Shared->Cursor;

        q->Desc[0].Addr = Ext->FlushBufPa + VIOGPU_CURSOR_CMD;
        q->Desc[0].Len = sizeof(VIRTIO_GPU_UPDATE_CURSOR);
        q->Desc[0].Flags = 0;
        q->Desc[0].Next = 0;
        c->Command = (volatile ULONG *)(Ext->FlushBuf + VIOGPU_CURSOR_CMD);
        c->AvailFlags = &q->Avail->Flags;
        c->AvailIdx = &q->Avail->Idx;
        c->AvailRing = &q->Avail->Ring[0];
        c->UsedIdx = &q->Used->Idx;
        c->QueueSize = (USHORT)size;
        c->QueueIndex = (USHORT)Index;
        c->LastUsed = 0;
        c->InFlight = 0;
    }

    notifyOffset = (ULONG)CommonRead16(Ext, VIRTIO_COMMON_Q_NOFF) * Ext->NotifyOffMultiplier;
    if (notifyOffset + sizeof(USHORT) > Ext->NotifyCfgLength) {
        ViogpuLog(("queue %u: notify offset %u outside the mapping\n", Index, notifyOffset));
        return FALSE;
    }
    q->Notify = (PUSHORT)(Ext->NotifyCfg + notifyOffset);
    if (Index == VIRTIO_GPU_QUEUE_CURSOR) {
        /* A system-space mapping, so the display driver can write it too. */
        Ext->Shared->Cursor.Notify = q->Notify;
    }

    CommonWrite64(Ext, VIRTIO_COMMON_Q_DESC, q->PagePa);
    CommonWrite64(Ext, VIRTIO_COMMON_Q_AVAIL, q->PagePa + VIOGPU_AVAIL_OFFSET);
    CommonWrite64(Ext, VIRTIO_COMMON_Q_USED, q->PagePa + VIOGPU_USED_OFFSET);
    CommonWrite16(Ext, VIRTIO_COMMON_Q_ENABLE, 1);
    return TRUE;
}

/* DESIGN.md 5.1 steps 2 to 6. Safe to call again after a reset. */
static BOOLEAN
ViogpuStartDevice(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    ULONG featuresLo;
    ULONG featuresHi;
    UCHAR status;
    USHORT i;

    ViogpuResetDeviceLocked(Ext);

    status = VIRTIO_STATUS_ACKNOWLEDGE;
    CommonWrite8(Ext, VIRTIO_COMMON_STATUS, status);
    status |= VIRTIO_STATUS_DRIVER;
    CommonWrite8(Ext, VIRTIO_COMMON_STATUS, status);

    CommonWrite32(Ext, VIRTIO_COMMON_DFSELECT, 0);
    featuresLo = CommonRead32(Ext, VIRTIO_COMMON_DF);
    CommonWrite32(Ext, VIRTIO_COMMON_DFSELECT, 1);
    featuresHi = CommonRead32(Ext, VIRTIO_COMMON_DF);
    ViogpuLog(("device features %08x:%08x\n", featuresHi, featuresLo));

    if ((featuresHi & VIRTIO_F_VERSION_1_HI) == 0) {
        ViogpuLog(("device does not offer VIRTIO_F_VERSION_1\n"));
        goto Fail;
    }

    Ext->EdidNegotiated = (BOOLEAN)((featuresLo & VIRTIO_GPU_F_EDID_LO) != 0);
    CommonWrite32(Ext, VIRTIO_COMMON_GFSELECT, 0);
    CommonWrite32(Ext, VIRTIO_COMMON_GF, featuresLo & VIRTIO_GPU_F_EDID_LO);
    CommonWrite32(Ext, VIRTIO_COMMON_GFSELECT, 1);
    CommonWrite32(Ext, VIRTIO_COMMON_GF, VIRTIO_F_VERSION_1_HI);

    status |= VIRTIO_STATUS_FEATURES_OK;
    CommonWrite8(Ext, VIRTIO_COMMON_STATUS, status);
    if ((CommonRead8(Ext, VIRTIO_COMMON_STATUS) & VIRTIO_STATUS_FEATURES_OK) == 0) {
        ViogpuLog(("device rejected the feature set\n"));
        goto Fail;
    }

    if (CommonRead16(Ext, VIRTIO_COMMON_NUMQ) < VIOGPU_NUM_QUEUES) {
        ViogpuLog(("device has too few queues\n"));
        goto Fail;
    }
    for (i = 0; i < VIOGPU_NUM_QUEUES; i++) {
        if (!ViogpuSetupQueue(Ext, i)) {
            goto Fail;
        }
    }

    status |= VIRTIO_STATUS_DRIVER_OK;
    CommonWrite8(Ext, VIRTIO_COMMON_STATUS, status);

    Ext->QueuesLive = TRUE;

    /* The host's preferred size may have changed while the device was down. */
    Ext->DisplayEventPending = TRUE;
    ViogpuLog(("device started, status %02x\n", CommonRead8(Ext, VIRTIO_COMMON_STATUS)));
    return TRUE;

Fail:
    CommonWrite8(Ext, VIRTIO_COMMON_STATUS, status | VIRTIO_STATUS_FAILED);
    return FALSE;
}

/* ---- Shared flush slots (DESIGN.md section 8) ---------------------------- */

static VOID ViogpuAddPending(PVIOGPU_DEVICE_EXTENSION Ext, const VIOGPU_RECT *Rect);

/* Swap a slot's value for Value and return the old one, atomically. */
static LONGLONG
ViogpuSlotExchange(
    volatile LONGLONG *Slot,
    LONGLONG Value
    )
{
    LONGLONG old = *Slot;   /* a torn read only costs another round */

    for (;;) {
        LONGLONG seen = _InterlockedCompareExchange64(Slot, Value, old);

        if (seen == old) {
            return old;
        }
        old = seen;
    }
}

/* A batch has gone out: let the display driver leave rectangles in the slots. Lock held. */
static VOID
ViogpuArmShared(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    ULONG i;

    if (Ext->Shared == NULL || !Ext->SharedEnabled || Ext->SharedArmed) {
        return;
    }
    /* Slots that are not armed are 0 and the display driver leaves them alone. */
    for (i = 0; i < VIOGPU_SHARED_SLOTS; i++) {
        ViogpuSlotExchange(&Ext->Shared->Slot[i], (LONGLONG)VIOGPU_SLOT_ARMED);
    }
    Ext->SharedArmed = TRUE;
}

/* Move whatever the display driver left in the slots to the pending list; they stay armed. Lock held. */
static VOID
ViogpuCollectShared(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    ULONG i;

    if (!Ext->SharedArmed) {
        return;
    }
    for (i = 0; i < VIOGPU_SHARED_SLOTS; i++) {
        ULONGLONG old = (ULONGLONG)ViogpuSlotExchange(&Ext->Shared->Slot[i],
                                                      (LONGLONG)VIOGPU_SLOT_ARMED);
        VIOGPU_RECT rect;

        if ((old & VIOGPU_SLOT_RECT_MASK) == 0 || !Ext->ModeActive) {
            continue;
        }
        rect.Left = VIOGPU_SLOT_LEFT(old);
        rect.Top = VIOGPU_SLOT_TOP(old);
        rect.Right = VIOGPU_SLOT_RIGHT(old);
        rect.Bottom = VIOGPU_SLOT_BOTTOM(old);
        if (rect.Right > (LONG)Ext->Modes[Ext->CurrentMode].Width) {
            rect.Right = Ext->Modes[Ext->CurrentMode].Width;
        }
        if (rect.Bottom > (LONG)Ext->Modes[Ext->CurrentMode].Height) {
            rect.Bottom = Ext->Modes[Ext->CurrentMode].Height;
        }
        if (rect.Left < rect.Right && rect.Top < rect.Bottom) {
            ViogpuAddPending(Ext, &rect);
        }
    }
}

/*
 * Idle with nothing pending: make the display driver call again. FALSE if a
 * rectangle arrived meanwhile; the caller collects it and tries again. Lock held.
 */
static BOOLEAN
ViogpuDisarmShared(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    ULONG i;

    if (!Ext->SharedArmed) {
        return TRUE;
    }
    for (i = 0; i < VIOGPU_SHARED_SLOTS; i++) {
        if (_InterlockedCompareExchange64(&Ext->Shared->Slot[i], 0, (LONGLONG)VIOGPU_SLOT_ARMED) !=
            (LONGLONG)VIOGPU_SLOT_ARMED) {
            return FALSE;
        }
    }
    Ext->SharedArmed = FALSE;
    return TRUE;
}

/* Reset or mode set: forget the slots' rectangles along with the pending list. Lock held or no DPCs. */
static VOID
ViogpuDropShared(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    ULONG i;

    if (Ext->Shared == NULL) {
        return;
    }
    for (i = 0; i < VIOGPU_SHARED_SLOTS; i++) {
        ViogpuSlotExchange(&Ext->Shared->Slot[i], 0);
    }
    Ext->SharedArmed = FALSE;
}

/* ---- Asynchronous flush ------------------------------------------------- */

/*
 * Put every rectangle in Ext->Pending on the control queue, each as a
 * TRANSFER_TO_HOST_2D and RESOURCE_FLUSH pair (DESIGN.md 5.3), with one kick,
 * and start the hold-off. Lock held; nothing in flight, hold-off not active.
 */
static VOID
ViogpuSubmitPendingFlush(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    VIOGPU_QUEUE *q = &Ext->Queue[VIRTIO_GPU_QUEUE_CONTROL];
    ULONG stride;
    ULONG count = Ext->NumPending;
    USHORT availIdx;
    ULONG i;

    Ext->NumPending = 0;
    if (count == 0 || !Ext->QueuesLive || !Ext->ModeActive) {
        return;
    }

    stride = Ext->Modes[Ext->CurrentMode].Width * 4;
    availIdx = q->Avail->Idx;

    for (i = 0; i < count; i++) {
        PUCHAR slot = Ext->SlotBuf + i * VIOGPU_SLOT_BYTES;
        ULONGLONG slotPa = Ext->SlotBufPa + i * VIOGPU_SLOT_BYTES;
        USHORT desc = (USHORT)(VIOGPU_DESC_SLOT + 4 * i);
        VIRTIO_GPU_TRANSFER_TO_HOST_2D *transfer =
            (VIRTIO_GPU_TRANSFER_TO_HOST_2D *)(slot + VIOGPU_TRANSFER_CMD);
        VIRTIO_GPU_RESOURCE_FLUSH *flush =
            (VIRTIO_GPU_RESOURCE_FLUSH *)(slot + VIOGPU_FLUSH_CMD);
        VIRTIO_GPU_RECT rect;

        rect.X = Ext->Pending[i].Left;
        rect.Y = Ext->Pending[i].Top;
        rect.Width = Ext->Pending[i].Right - Ext->Pending[i].Left;
        rect.Height = Ext->Pending[i].Bottom - Ext->Pending[i].Top;

        VideoPortZeroMemory(transfer, sizeof(*transfer));
        transfer->Hdr.Type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
        transfer->Rect = rect;
        /* SourceOffset picks which screen-sized region the host reads (12.4). */
        transfer->Offset = Ext->SourceOffset + (ULONGLONG)rect.Y * stride + (ULONGLONG)rect.X * 4;
        transfer->ResourceId = VIOGPU_FB_RESOURCE;

        VideoPortZeroMemory(flush, sizeof(*flush));
        flush->Hdr.Type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
        flush->Rect = rect;
        flush->ResourceId = VIOGPU_FB_RESOURCE;

        q->Desc[desc].Addr = slotPa + VIOGPU_TRANSFER_CMD;
        q->Desc[desc].Len = sizeof(*transfer);
        q->Desc[desc].Flags = VRING_DESC_F_NEXT;
        q->Desc[desc].Next = desc + 1;
        q->Desc[desc + 1].Addr = slotPa + VIOGPU_TRANSFER_RESP;
        q->Desc[desc + 1].Len = sizeof(VIRTIO_GPU_CTRL_HDR);
        q->Desc[desc + 1].Flags = VRING_DESC_F_WRITE;
        q->Desc[desc + 1].Next = 0;

        q->Desc[desc + 2].Addr = slotPa + VIOGPU_FLUSH_CMD;
        q->Desc[desc + 2].Len = sizeof(*flush);
        q->Desc[desc + 2].Flags = VRING_DESC_F_NEXT;
        q->Desc[desc + 2].Next = desc + 3;
        q->Desc[desc + 3].Addr = slotPa + VIOGPU_FLUSH_RESP;
        q->Desc[desc + 3].Len = sizeof(VIRTIO_GPU_CTRL_HDR);
        q->Desc[desc + 3].Flags = VRING_DESC_F_WRITE;
        q->Desc[desc + 3].Next = 0;

        q->Avail->Ring[availIdx % q->Size] = desc;
        availIdx++;
        q->Avail->Ring[availIdx % q->Size] = (USHORT)(desc + 2);
        availIdx++;
    }

    /* Every request, in order, with one kick. */
    q->Avail->Idx = availIdx;
    VideoPortWriteRegisterUshort(q->Notify, q->Index);

    Ext->FlushInFlight = count;
    Ext->FlushSubmits++;
    Ext->FlushRects += count;
    if ((Ext->FlushSubmits & 0xFF) == 0) {
        ViogpuLog(("flush: %u requests, %u submits, %u rects, %u timer\n", Ext->FlushRequests,
                   Ext->FlushSubmits, Ext->FlushRects, Ext->FlushTimerFires));
    }

    /*
     * Whatever is drawn before the timer fires goes out as the next batch.
     * Each batch is a round trip that stalls the guest while the host shows
     * it, so a long burst gets longer windows and fewer batches; a burst's
     * first window stays short so that small updates are not held back.
     */
    if (Ext->HoldOffMs != 0 && Ext->TimerReady) {
        LARGE_INTEGER due;
        ULONG ms = Ext->HoldOffMs;

        if (Ext->BurstContinues) {
            ULONG cap = Ext->BurstMaxMs > Ext->HoldOffMs ? Ext->BurstMaxMs : Ext->HoldOffMs;

            ms = Ext->HoldOffNowMs * 2;
            if (ms < Ext->HoldOffMs) {
                ms = Ext->HoldOffMs;
            }
            if (ms > cap) {
                ms = cap;
            }
        }
        Ext->HoldOffNowMs = ms;
        due.QuadPart = -(LONGLONG)ms * 10000;   /* relative, 100 ns units */
        Ext->HoldOffActive = TRUE;
        KeSetTimer(Ext->HoldOffTimer, due, Ext->HoldOffDpc);
    }
    Ext->BurstContinues = FALSE;
}

/*
 * Send what is pending, the shared slots included, unless a batch is in
 * flight or the hold-off is running. The slots stay armed while either is,
 * since a completion or the timer will call here again; once neither is and
 * nothing is left, they are disarmed. Lock held.
 */
static VOID
ViogpuTrySubmitFlush(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    for (;;) {
        ViogpuCollectShared(Ext);
        if (Ext->FlushInFlight != 0 || Ext->HoldOffActive) {
            return;
        }
        if (Ext->NumPending != 0) {
            ViogpuSubmitPendingFlush(Ext);
            if (Ext->FlushInFlight != 0 || Ext->HoldOffActive) {
                ViogpuArmShared(Ext);
                return;
            }
            /* Nothing went out (no mode): nothing will come back to collect. */
        }
        if (ViogpuDisarmShared(Ext)) {
            return;
        }
    }
}

/* The hold-off timer's DPC: the window is over, so send what gathered in it. */
static VOID __stdcall
ViogpuHoldOffDpc(
    PVOID Dpc,
    PVOID Context,
    PVOID SystemArgument1,
    PVOID SystemArgument2
    )
{
    PVIOGPU_DEVICE_EXTENSION ext = Context;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    VideoPortAcquireSpinLockAtDpcLevel(ext, ext->Lock);
    ext->HoldOffActive = FALSE;
    ext->FlushTimerFires++;
    /* Drawing arrived during the window: the burst goes on (sent now or at completion). */
    ViogpuCollectShared(ext);
    ext->BurstContinues = (BOOLEAN)(ext->NumPending != 0);
    ViogpuTrySubmitFlush(ext);
    VideoPortReleaseSpinLockFromDpcLevel(ext, ext->Lock);
}

/* Log an asynchronous request's response that is not OK_NODATA. Lock held. */
static VOID
ViogpuCheckResponse(
    const UCHAR *Response,
    ULONG Id
    )
{
    const VIRTIO_GPU_CTRL_HDR *resp = (const VIRTIO_GPU_CTRL_HDR *)Response;

    UNREFERENCED_PARAMETER(Id);
    if (resp->Type != VIRTIO_GPU_RESP_OK_NODATA) {
        ViogpuLog(("async request %u: response %04x\n", Id, resp->Type));
    }
}

/* ---- Hardware cursor ---------------------------------------------------- */

/*
 * The cursor queue is shared with the display driver, which sends plain
 * moves itself while the gate is open (viogpu_ioctl.h, DESIGN.md 5.5). The
 * miniport touches the queue only between ViogpuCursorTake and
 * ViogpuCursorRelease, with the lock held, so the lock and the gate's BUSY
 * bit never wait on each other.
 */

/* The gate, read in one piece. */
static LONGLONG
ViogpuGateRead(
    VIOGPU_CURSOR_SHARED *Cursor
    )
{
    return _InterlockedCompareExchange64(&Cursor->Gate, 0, 0);
}

/* Free the cursor queue if the device has finished its command. Gate BUSY. */
static VOID
ViogpuReclaimCursor(
    VIOGPU_CURSOR_SHARED *Cursor
    )
{
    if (Cursor->InFlight && *Cursor->UsedIdx != Cursor->LastUsed) {
        Cursor->LastUsed = *Cursor->UsedIdx;
        Cursor->InFlight = 0;
    }
}

/*
 * Take the cursor queue. If the display driver has it, mark the gate WANT
 * and return FALSE: it calls IOCTL_VIOGPU_MOVE_CURSOR when it is done, and
 * that brings the miniport back. Picks up the position the display driver
 * last sent and any move it left behind. Lock held.
 */
static BOOLEAN
ViogpuCursorTake(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    VIOGPU_CURSOR_SHARED *c = &Ext->Shared->Cursor;
    LONGLONG s = ViogpuGateRead(c);
    LONGLONG n;
    LONGLONG seen;

    for (;;) {
        if (s & VIOGPU_GATE_BUSY) {
            n = s | VIOGPU_GATE_WANT;
        } else {
            n = (s | VIOGPU_GATE_BUSY) & ~(LONGLONG)(VIOGPU_GATE_OPEN | VIOGPU_GATE_PENDING);
        }
        seen = _InterlockedCompareExchange64(&c->Gate, n, s);
        if (seen == s) {
            break;
        }
        s = seen;
    }
    if (s & VIOGPU_GATE_BUSY) {
        return FALSE;
    }

    /* Only the holder writes the position, so it is the latest either side sent. */
    Ext->CursorX = VIOGPU_GATE_X(s);
    Ext->CursorY = VIOGPU_GATE_Y(s);
    if (s & VIOGPU_GATE_PENDING) {
        Ext->CursorMovePending = TRUE;
    }
    if (Ext->QueuesLive) {
        ViogpuReclaimCursor(c);
    }
    return TRUE;
}

/*
 * Give the cursor queue back, with the latest position, and open the gate if
 * a plain move is all that can happen next: the pointer shown, its shape on
 * the host, and nothing of the miniport's waiting to be sent. Lock held.
 */
static VOID
ViogpuCursorRelease(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    VIOGPU_CURSOR_SHARED *c = &Ext->Shared->Cursor;
    BOOLEAN open = (BOOLEAN)(Ext->SharedCursorEnabled && Ext->QueuesLive && Ext->ModeActive &&
                             Ext->CursorVisible && Ext->CursorShapeOnHost &&
                             !Ext->CursorTransferInFlight && !Ext->CursorShapeDirty &&
                             !Ext->CursorUpdatePending && !Ext->CursorMovePending);
    LONGLONG s = ViogpuGateRead(c);
    LONGLONG n;
    LONGLONG seen;

    if (open) {
        VideoPortZeroMemory(c->Move, sizeof(c->Move));
        c->Move[0] = VIRTIO_GPU_CMD_MOVE_CURSOR;
        c->Move[10] = VIOGPU_CURSOR_RESOURCE;
        c->Move[VIOGPU_MOVE_HOT_X] = Ext->CursorHotX;
        c->Move[VIOGPU_MOVE_HOT_Y] = Ext->CursorHotY;
    }
    /* Nobody else changes the gate while it is BUSY; the loop is only care. */
    for (;;) {
        n = (s & ~(LONGLONG)(VIOGPU_GATE_BUSY | VIOGPU_GATE_WANT | VIOGPU_GATE_OPEN |
                             VIOGPU_GATE_PENDING | VIOGPU_GATE_POS_MASK)) |
            (LONGLONG)VIOGPU_GATE_PACK(Ext->CursorX, Ext->CursorY) |
            (open ? (LONGLONG)VIOGPU_GATE_OPEN : 0);
        seen = _InterlockedCompareExchange64(&c->Gate, n, s);
        if (seen == s) {
            break;
        }
        s = seen;
    }
}

/*
 * Close the gate and forget the queue's state, for a device reset or a lost
 * device. The display driver only sends from DrvMovePointer, which GDI does
 * not run alongside the mode changes and resets that call this. Any IRQL.
 */
static VOID
ViogpuCursorClose(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    VIOGPU_CURSOR_SHARED *c;
    LONGLONG s;
    LONGLONG seen;

    if (Ext->Shared == NULL) {
        return;
    }
    c = &Ext->Shared->Cursor;
    s = ViogpuGateRead(c);
    for (;;) {
        seen = _InterlockedCompareExchange64(&c->Gate, s & (LONGLONG)VIOGPU_GATE_POS_MASK, s);
        if (seen == s) {
            break;
        }
        s = seen;
    }
    c->InFlight = 0;
}

/*
 * Send the next cursor command if the cursor queue is free: UPDATE_CURSOR if
 * the shape or visibility changed, else MOVE_CURSOR if only the position did.
 * One command is in flight at a time and only the latest state is kept.
 * The queue runs without interrupts (ViogpuSetupQueue); only when a command
 * has to wait for the one in flight is the device asked for one, so that the
 * DPC sends it. Lock held, gate BUSY.
 */
static VOID
ViogpuKickCursor(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    VIOGPU_QUEUE *q = &Ext->Queue[VIRTIO_GPU_QUEUE_CURSOR];
    VIOGPU_CURSOR_SHARED *c = &Ext->Shared->Cursor;
    VIRTIO_GPU_UPDATE_CURSOR *cmd =
        (VIRTIO_GPU_UPDATE_CURSOR *)(Ext->FlushBuf + VIOGPU_CURSOR_CMD);
    BOOLEAN visible;
    USHORT availIdx;
    LONG fence = 0;

    if (!Ext->QueuesLive || !Ext->ModeActive ||
        (!Ext->CursorUpdatePending && !Ext->CursorMovePending)) {
        return;
    }
    ViogpuReclaimCursor(c);
    if (c->InFlight) {
        /*
         * Ask for an interrupt, then look again: the device may have finished
         * before it could see the flag, and would then not interrupt. The
         * locked exchange keeps the flag's store ahead of the second look.
         */
        q->Avail->Flags = 0;
        _InterlockedExchange(&fence, 1);
        ViogpuReclaimCursor(c);
        if (c->InFlight) {
#if DBG
            static ULONG waits;

            waits++;
            if ((waits & (waits - 1)) == 0) {
                ViogpuLog(("cursor: %u commands waited for an interrupt\n", waits));
            }
#endif
            return;
        }
    }
    q->Avail->Flags = VRING_AVAIL_F_NO_INTERRUPT;

    /* Never show pixels the host has not been given yet. */
    visible = (BOOLEAN)(Ext->CursorVisible && Ext->CursorShapeOnHost);

    VideoPortZeroMemory(cmd, sizeof(*cmd));
    cmd->Hdr.Type = Ext->CursorUpdatePending ? VIRTIO_GPU_CMD_UPDATE_CURSOR
                                             : VIRTIO_GPU_CMD_MOVE_CURSOR;
    cmd->Pos.ScanoutId = 0;
    /* The device positions the image's top-left corner, not the hot spot. */
    cmd->Pos.X = (ULONG)(Ext->CursorX - (LONG)Ext->CursorHotX);
    cmd->Pos.Y = (ULONG)(Ext->CursorY - (LONG)Ext->CursorHotY);
    cmd->ResourceId = visible ? VIOGPU_CURSOR_RESOURCE : 0;
    cmd->HotX = Ext->CursorHotX;
    cmd->HotY = Ext->CursorHotY;
    Ext->CursorUpdatePending = FALSE;
    Ext->CursorMovePending = FALSE;

    availIdx = q->Avail->Idx;
    q->Avail->Ring[availIdx % q->Size] = 0;
    q->Avail->Idx = (USHORT)(availIdx + 1);
    VideoPortWriteRegisterUshort(q->Notify, q->Index);

    c->InFlight = 1;
    Ext->CursorSends++;
}

/* Take the cursor queue, send what waits, give it back. Lock held. */
static VOID
ViogpuCursorRun(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    if (ViogpuCursorTake(Ext)) {
        ViogpuKickCursor(Ext);
        ViogpuCursorRelease(Ext);
    }
}

/*
 * Copy the cursor buffer to the host resource (control queue). UPDATE_CURSOR
 * follows from the completion, because the two queues are not ordered
 * relative to each other. Lock held; no cursor transfer in flight.
 */
static VOID
ViogpuSubmitCursorTransfer(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    VIOGPU_QUEUE *q = &Ext->Queue[VIRTIO_GPU_QUEUE_CONTROL];
    VIRTIO_GPU_TRANSFER_TO_HOST_2D *transfer =
        (VIRTIO_GPU_TRANSFER_TO_HOST_2D *)(Ext->FlushBuf + VIOGPU_CURSOR_XFER_CMD);
    USHORT availIdx;

    /* Left dirty if it cannot go now; mode set replays it. */
    if (!Ext->QueuesLive || !Ext->ModeActive || !Ext->CursorResourceCreated) {
        return;
    }

    VideoPortZeroMemory(transfer, sizeof(*transfer));
    transfer->Hdr.Type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    transfer->Rect.Width = VIOGPU_CURSOR_SIZE;
    transfer->Rect.Height = VIOGPU_CURSOR_SIZE;
    transfer->ResourceId = VIOGPU_CURSOR_RESOURCE;

    q->Desc[VIOGPU_DESC_CURSOR_XFER].Addr = Ext->FlushBufPa + VIOGPU_CURSOR_XFER_CMD;
    q->Desc[VIOGPU_DESC_CURSOR_XFER].Len = sizeof(*transfer);
    q->Desc[VIOGPU_DESC_CURSOR_XFER].Flags = VRING_DESC_F_NEXT;
    q->Desc[VIOGPU_DESC_CURSOR_XFER].Next = VIOGPU_DESC_CURSOR_XFER + 1;
    q->Desc[VIOGPU_DESC_CURSOR_XFER + 1].Addr = Ext->FlushBufPa + VIOGPU_CURSOR_XFER_RESP;
    q->Desc[VIOGPU_DESC_CURSOR_XFER + 1].Len = sizeof(VIRTIO_GPU_CTRL_HDR);
    q->Desc[VIOGPU_DESC_CURSOR_XFER + 1].Flags = VRING_DESC_F_WRITE;
    q->Desc[VIOGPU_DESC_CURSOR_XFER + 1].Next = 0;

    availIdx = q->Avail->Idx;
    q->Avail->Ring[availIdx % q->Size] = VIOGPU_DESC_CURSOR_XFER;
    q->Avail->Idx = (USHORT)(availIdx + 1);
    VideoPortWriteRegisterUshort(q->Notify, q->Index);

    Ext->CursorShapeDirty = FALSE;
    Ext->CursorTransferInFlight = TRUE;
}

/*
 * IOCTL_VIOGPU_SET_CURSOR: the display driver has written a new shape. The
 * gate closes until the host has it.
 */
static VOID
ViogpuSetCursor(
    PVIOGPU_DEVICE_EXTENSION Ext,
    const VIOGPU_CURSOR_SHAPE *Shape
    )
{
    BOOLEAN taken;
    UCHAR irql;

    VideoPortAcquireSpinLock(Ext, Ext->Lock, &irql);
    taken = ViogpuCursorTake(Ext);
    Ext->CursorX = Shape->Pos.X;
    Ext->CursorY = Shape->Pos.Y;
    Ext->CursorVisible = (BOOLEAN)(Shape->Pos.Visible != 0);
    Ext->CursorHotX = Shape->HotX;
    Ext->CursorHotY = Shape->HotY;
    Ext->CursorShapeValid = TRUE;
    Ext->CursorShapeDirty = TRUE;
    if (!Ext->CursorTransferInFlight) {
        ViogpuSubmitCursorTransfer(Ext);
    }
    if (taken) {
        ViogpuCursorRelease(Ext);
    }
    VideoPortReleaseSpinLock(Ext, Ext->Lock, irql);
}

/*
 * IOCTL_VIOGPU_MOVE_CURSOR: new position, or show/hide. Also what the display
 * driver calls after finding the gate marked WANT.
 */
static VOID
ViogpuMoveCursor(
    PVIOGPU_DEVICE_EXTENSION Ext,
    const VIOGPU_CURSOR_POS *Pos
    )
{
    BOOLEAN visible = (BOOLEAN)(Pos->Visible != 0);
    BOOLEAN taken;
    UCHAR irql;

    VideoPortAcquireSpinLock(Ext, Ext->Lock, &irql);
    taken = ViogpuCursorTake(Ext);
    if (visible != Ext->CursorVisible) {
        Ext->CursorVisible = visible;
        Ext->CursorUpdatePending = TRUE;
    } else {
        Ext->CursorMovePending = TRUE;
    }
    if (visible) {
        Ext->CursorX = Pos->X;
        Ext->CursorY = Pos->Y;
    }
    if (taken) {
        ViogpuKickCursor(Ext);
        ViogpuCursorRelease(Ext);
    }
    VideoPortReleaseSpinLock(Ext, Ext->Lock, irql);
}

/* ---- Completion --------------------------------------------------------- */

/*
 * Take completions off both queues. Lock held. Called from the DPC and from
 * the synchronous-command poll loop, which runs with the lock held and so
 * cannot rely on the DPC.
 */
static VOID
ViogpuDrain(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    VIOGPU_QUEUE *q = &Ext->Queue[VIRTIO_GPU_QUEUE_CONTROL];
    VIOGPU_CURSOR_SHARED *cursor;
    ULONG id;

    if (!Ext->QueuesLive) {
        return;
    }

    while (q->LastUsed != q->Used->Idx) {
        id = q->Used->Ring[q->LastUsed % q->Size].Id;
        q->LastUsed++;

        switch (id) {
        case VIOGPU_DESC_SYNC:
            Ext->SyncDone = TRUE;
            break;

        case VIOGPU_DESC_CURSOR_XFER:
            /* The host has the pixels; now it may be told to use them. */
            ViogpuCheckResponse(Ext->FlushBuf + VIOGPU_CURSOR_XFER_RESP, id);
            Ext->CursorTransferInFlight = FALSE;
            Ext->CursorShapeOnHost = TRUE;
            Ext->CursorUpdatePending = TRUE;
            if (Ext->CursorShapeDirty) {
                ViogpuSubmitCursorTransfer(Ext);
            }
            ViogpuCursorRun(Ext);
            break;

        default:
            if (id >= VIOGPU_DESC_SLOT && id < VIOGPU_DESC_COUNT && (id - VIOGPU_DESC_SLOT) % 2 == 0) {
                PUCHAR slot = Ext->SlotBuf + (id - VIOGPU_DESC_SLOT) / 4 * VIOGPU_SLOT_BYTES;

                if ((id - VIOGPU_DESC_SLOT) % 4 == 0) {
                    ViogpuCheckResponse(slot + VIOGPU_TRANSFER_RESP, id);
                } else {
                    /* A pair is done; the batch is done when its last pair is. */
                    ViogpuCheckResponse(slot + VIOGPU_FLUSH_RESP, id);
                    if (Ext->FlushInFlight != 0) {
                        Ext->FlushInFlight--;
                    }
                    ViogpuTrySubmitFlush(Ext);
                }
            } else {
                ViogpuLog(("unexpected used id %u\n", id));
            }
            break;
        }
    }

    /*
     * Cursor queue: an interrupt is asked for only when a command waits
     * behind the one in flight, the miniport's or one the display driver
     * left (PENDING). A look without the gate is enough to decide; taking it
     * settles the rest.
     */
    cursor = &Ext->Shared->Cursor;
    if ((cursor->InFlight && *cursor->UsedIdx != cursor->LastUsed) ||
        (ViogpuGateRead(cursor) & VIOGPU_GATE_PENDING)) {
        ViogpuCursorRun(Ext);
    }
}

/*
 * Add a rectangle to the pending list. It is merged into the listed
 * rectangle whose union with it wastes the fewest pixels (pixels in the
 * union that neither covers), if that is within VIOGPU_MERGE_SLACK or the
 * list is full; otherwise it takes a new entry. Lock held.
 */
static VOID
ViogpuAddPending(
    PVIOGPU_DEVICE_EXTENSION Ext,
    const VIOGPU_RECT *Rect
    )
{
    LONG area = (Rect->Right - Rect->Left) * (Rect->Bottom - Rect->Top);
    LONG bestWaste = 0;
    ULONG best = VIOGPU_FLUSH_SLOTS;
    VIOGPU_RECT *p;
    ULONG i;

    for (i = 0; i < Ext->NumPending; i++) {
        LONG left;
        LONG top;
        LONG right;
        LONG bottom;
        LONG waste;

        p = &Ext->Pending[i];
        left = Rect->Left < p->Left ? Rect->Left : p->Left;
        top = Rect->Top < p->Top ? Rect->Top : p->Top;
        right = Rect->Right > p->Right ? Rect->Right : p->Right;
        bottom = Rect->Bottom > p->Bottom ? Rect->Bottom : p->Bottom;

        /* Negative when they overlap; the screen is small enough for a LONG. */
        waste = (right - left) * (bottom - top) - area -
                (p->Right - p->Left) * (p->Bottom - p->Top);
        if (best == VIOGPU_FLUSH_SLOTS || waste < bestWaste) {
            best = i;
            bestWaste = waste;
        }
    }

    if (best == VIOGPU_FLUSH_SLOTS ||
        (bestWaste > VIOGPU_MERGE_SLACK && Ext->NumPending < VIOGPU_FLUSH_SLOTS)) {
        Ext->Pending[Ext->NumPending] = *Rect;
        Ext->NumPending++;
        return;
    }

    p = &Ext->Pending[best];
    if (Rect->Left < p->Left) {
        p->Left = Rect->Left;
    }
    if (Rect->Top < p->Top) {
        p->Top = Rect->Top;
    }
    if (Rect->Right > p->Right) {
        p->Right = Rect->Right;
    }
    if (Rect->Bottom > p->Bottom) {
        p->Bottom = Rect->Bottom;
    }
}

/*
 * IOCTL_VIOGPU_FLUSH: add a (clipped, non-empty) rectangle to the pending
 * list and send the list, unless a batch is in flight or the hold-off is
 * running; then the completion or the timer sends it. Never waits.
 */
static VOID
ViogpuQueueFlush(
    PVIOGPU_DEVICE_EXTENSION Ext,
    LONG Left,
    LONG Top,
    LONG Right,
    LONG Bottom
    )
{
    VIOGPU_RECT rect;
    UCHAR irql;

    rect.Left = Left;
    rect.Top = Top;
    rect.Right = Right;
    rect.Bottom = Bottom;

    VideoPortAcquireSpinLock(Ext, Ext->Lock, &irql);
    Ext->FlushRequests++;
    ViogpuAddPending(Ext, &rect);
    ViogpuTrySubmitFlush(Ext);
    VideoPortReleaseSpinLock(Ext, Ext->Lock, irql);
}

/*
 * IOCTL_VIOGPU_SET_SOURCE (DESIGN.md 12.4): from now on the host reads the
 * screen from Offset bytes into video memory, at the screen's own stride.
 * The whole screen is queued for sending. Refused if the screen would run
 * past the end of video memory or no mode is set.
 */
static BOOLEAN
ViogpuSetSource(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG Offset
    )
{
    VIOGPU_RECT rect;
    ULONG screenBytes;
    BOOLEAN ok = FALSE;
    UCHAR irql;

    VideoPortAcquireSpinLock(Ext, Ext->Lock, &irql);
    if (Ext->ModeActive) {
        rect.Left = 0;
        rect.Top = 0;
        rect.Right = Ext->Modes[Ext->CurrentMode].Width;
        rect.Bottom = Ext->Modes[Ext->CurrentMode].Height;
        screenBytes = (ULONG)rect.Right * (ULONG)rect.Bottom * 4;
        if ((Offset & 3) == 0 && Offset <= Ext->VramBytes && screenBytes <= Ext->VramBytes - Offset) {
            Ext->SourceOffset = Offset;
            Ext->FlushRequests++;
            ViogpuAddPending(Ext, &rect);
            ViogpuTrySubmitFlush(Ext);
            ok = TRUE;
        }
    }
    VideoPortReleaseSpinLock(Ext, Ext->Lock, irql);

    ViogpuLog(("set source %x: %s\n", Offset, ok ? "done" : "refused"));
    return ok;
}

/* RtlQueryRegistryValues callback: take VIOGPU_TUNING_VALUE if it is a DWORD. */
static LONG __stdcall
ViogpuTuningValue(
    PWSTR ValueName,
    ULONG ValueType,
    PVOID ValueData,
    ULONG ValueLength,
    PVOID Context,
    PVOID EntryContext
    )
{
    UNREFERENCED_PARAMETER(ValueName);
    UNREFERENCED_PARAMETER(Context);

    if (ValueType == VIOGPU_REG_DWORD && ValueLength == sizeof(ULONG)) {
        *(ULONG *)EntryContext = *(ULONG *)ValueData;
    }
    return 0;   /* STATUS_SUCCESS: a value of another type is ignored */
}

/*
 * May the measurement controls change settings? Any process can reach them
 * through ExtEscape, so a free build needs the switch in the service key
 * (viogpu_ioctl.h); a checked build always allows them. PASSIVE_LEVEL.
 */
static BOOLEAN
ViogpuReadTuning(
    VOID
    )
{
    VIOGPU_QUERY_TABLE table[2];
    ULONG value = 0;
    LONG status;

    VideoPortZeroMemory(table, sizeof(table));
    table[0].QueryRoutine = ViogpuTuningValue;
    table[0].Name = VIOGPU_TUNING_VALUE;
    table[0].EntryContext = &value;
    status = RtlQueryRegistryValues(VIOGPU_RTL_REGISTRY_SERVICES, VIOGPU_TUNING_KEY, table, NULL, NULL);
    ViogpuLog(("tuning: %ws %u (status %x)\n", VIOGPU_TUNING_VALUE, value, status));
    UNREFERENCED_PARAMETER(status);
#if DBG
    return TRUE;
#else
    return (BOOLEAN)(value == 1);
#endif
}

/*
 * IOCTL_VIOGPU_FLUSH_CONTROL: report the counters; optionally set the
 * hold-off, its burst cap and whether the shared slots are used. Control is
 * a copy: the buffered IOCTL's input and output share memory. Returns FALSE,
 * changing nothing and reporting nothing, for a change while tuning is not
 * allowed.
 */
static BOOLEAN
ViogpuFlushControl(
    PVIOGPU_DEVICE_EXTENSION Ext,
    const VIOGPU_FLUSH_CONTROL *Control,
    VIOGPU_FLUSH_STATS *Stats
    )
{
    ULONG note = Control->Note;
    ULONG sharedRequests;
    UCHAR irql;

    UNREFERENCED_PARAMETER(note);

    if (!Ext->Tuning &&
        (Control->HoldOffMs != VIOGPU_HOLDOFF_KEEP || Control->BurstMaxMs != VIOGPU_HOLDOFF_KEEP ||
         Control->Shared != VIOGPU_HOLDOFF_KEEP || Control->SharedCursor != VIOGPU_HOLDOFF_KEEP)) {
        ViogpuLog(("flush control: change refused, tuning not allowed\n"));
        return FALSE;
    }

    VideoPortAcquireSpinLock(Ext, Ext->Lock, &irql);
    if (Control->HoldOffMs != VIOGPU_HOLDOFF_KEEP) {
        Ext->HoldOffMs = Control->HoldOffMs > VIOGPU_HOLDOFF_MAX_MS ? VIOGPU_HOLDOFF_MAX_MS
                                                                    : Control->HoldOffMs;
    }
    if (Control->BurstMaxMs != VIOGPU_HOLDOFF_KEEP) {
        Ext->BurstMaxMs = Control->BurstMaxMs > VIOGPU_HOLDOFF_MAX_MS ? VIOGPU_HOLDOFF_MAX_MS
                                                                      : Control->BurstMaxMs;
    }
    if (Control->Shared != VIOGPU_HOLDOFF_KEEP) {
        /* Turning them off takes effect when the slots are next disarmed. */
        Ext->SharedEnabled = (BOOLEAN)(Control->Shared != 0 && Ext->Shared != NULL);
    }
    if (Control->SharedCursor != VIOGPU_HOLDOFF_KEEP) {
        /* The gate opens or closes as the cursor queue is given back. */
        Ext->SharedCursorEnabled = (BOOLEAN)(Control->SharedCursor != 0);
        ViogpuCursorRun(Ext);
    }
    sharedRequests = Ext->Shared != NULL ? (ULONG)Ext->Shared->Requests : 0;
    Stats->SharedCursor = Ext->SharedCursorEnabled;
    Stats->CursorMoves = (ULONG)Ext->Shared->Cursor.Moves;
    Stats->CursorLeft = (ULONG)Ext->Shared->Cursor.Left;
    Stats->CursorSends = Ext->CursorSends;
    Stats->HoldOffMs = Ext->HoldOffMs;
    Stats->BurstMaxMs = Ext->BurstMaxMs;
    Stats->Shared = Ext->SharedEnabled;
    Stats->SharedRequests = sharedRequests;
    Stats->Requests = Ext->FlushRequests + sharedRequests;
    Stats->Submits = Ext->FlushSubmits;
    Stats->Rects = Ext->FlushRects;
    Stats->TimerFires = Ext->FlushTimerFires;
    Stats->SourceOffset = Ext->SourceOffset;
    Stats->Tuning = Ext->Tuning;
    VideoPortReleaseSpinLock(Ext, Ext->Lock, irql);

    ViogpuLog(("flush control: note %u, hold-off %u ms (burst %u ms, shared %u), %u requests (%u shared), %u submits, %u rects, %u timer\n",
               note, Stats->HoldOffMs, Stats->BurstMaxMs, Stats->Shared, Stats->Requests,
               Stats->SharedRequests, Stats->Submits, Stats->Rects, Stats->TimerFires));
    ViogpuLog(("cursor: shared %u, %u moves sent by the display driver (%u left), %u sent here\n",
               Stats->SharedCursor, Stats->CursorMoves, Stats->CursorLeft, Stats->CursorSends));
    return TRUE;
}

static VOID
ViogpuDpc(
    PVOID HwDeviceExtension,
    PVOID Context
    )
{
    PVIOGPU_DEVICE_EXTENSION ext = HwDeviceExtension;

    UNREFERENCED_PARAMETER(Context);

    VideoPortAcquireSpinLockAtDpcLevel(ext, ext->Lock);
    ViogpuDrain(ext);
    VideoPortReleaseSpinLockFromDpcLevel(ext, ext->Lock);
}

/* ---- Synchronous commands ----------------------------------------------- */

/*
 * Start a command: take the lock, clear the command buffer and set the type.
 * Every ViogpuBegin must be paired with ViogpuEnd.
 */
static PVOID
ViogpuBegin(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG Type,
    ULONG CmdBytes,
    PUCHAR OldIrql
    )
{
    VIRTIO_GPU_CTRL_HDR *hdr = (VIRTIO_GPU_CTRL_HDR *)Ext->Cmd;

    VideoPortAcquireSpinLock(Ext, Ext->Lock, OldIrql);
    VideoPortZeroMemory(Ext->Cmd, CmdBytes);
    hdr->Type = Type;
    return Ext->Cmd;
}

/*
 * Submit the prepared command on a queue and poll for its response. Returns
 * TRUE if the response type is the expected one. The response stays valid in
 * Ext->Resp until ViogpuEnd. ExtraBytes, if nonzero, describes a second
 * device-readable buffer that continues the command.
 */
static BOOLEAN
ViogpuSubmitEx(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG QueueIndex,
    ULONG CmdBytes,
    ULONGLONG ExtraPa,
    ULONG ExtraBytes,
    ULONG RespBytes,
    ULONG ExpectedType
    )
{
    VIOGPU_QUEUE *q = &Ext->Queue[QueueIndex];
    VIRTIO_GPU_CTRL_HDR *cmd = (VIRTIO_GPU_CTRL_HDR *)Ext->Cmd;
    VIRTIO_GPU_CTRL_HDR *resp = (VIRTIO_GPU_CTRL_HDR *)Ext->Resp;
    USHORT availIdx;
    USHORT last = 0;
    ULONG i;

    if (!Ext->QueuesLive) {
        return FALSE;
    }

    resp->Type = 0;
    Ext->SyncDone = FALSE;

    /* One synchronous command at a time: descriptors VIOGPU_DESC_SYNC onward. */
    q->Desc[0].Addr = Ext->CmdPa;
    q->Desc[0].Len = CmdBytes;
    q->Desc[0].Flags = VRING_DESC_F_NEXT;
    if (ExtraBytes != 0) {
        last = 1;
        q->Desc[0].Next = last;
        q->Desc[last].Addr = ExtraPa;
        q->Desc[last].Len = ExtraBytes;
        q->Desc[last].Flags = VRING_DESC_F_NEXT;
    }
    last++;
    q->Desc[last - 1].Next = last;
    q->Desc[last].Addr = Ext->RespPa;
    q->Desc[last].Len = RespBytes;
    q->Desc[last].Flags = VRING_DESC_F_WRITE;
    q->Desc[last].Next = 0;

    availIdx = q->Avail->Idx;
    q->Avail->Ring[availIdx % q->Size] = VIOGPU_DESC_SYNC;
    q->Avail->Idx = (USHORT)(availIdx + 1);

    VideoPortWriteRegisterUshort(q->Notify, q->Index);

    /*
     * Poll with the lock held. The DPC cannot run meanwhile, so drain here;
     * that also completes (and resubmits) any flush pair sharing the queue.
     */
    for (i = 0; ; i++) {
        ViogpuDrain(Ext);
        if (Ext->SyncDone) {
            break;
        }
        if (i == VIOGPU_POLL_LIMIT) {
            /* Stop using the device rather than stall on every command. */
            Ext->QueuesLive = FALSE;
            Ext->ModeActive = FALSE;
            Ext->FlushInFlight = 0;
            Ext->NumPending = 0;
            ViogpuDropShared(Ext);
            Ext->CursorTransferInFlight = FALSE;
            ViogpuCursorClose(Ext);
            ViogpuLog(("command %04x timed out\n", cmd->Type));
            return FALSE;
        }
        VideoPortStallExecution(VIOGPU_POLL_STALL_US);
    }

    if (resp->Type != ExpectedType) {
        ViogpuLog(("command %04x: response %04x, expected %04x\n",
                   cmd->Type, resp->Type, ExpectedType));
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN
ViogpuSubmit(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG QueueIndex,
    ULONG CmdBytes,
    ULONG RespBytes,
    ULONG ExpectedType
    )
{
    return ViogpuSubmitEx(Ext, QueueIndex, CmdBytes, 0, 0, RespBytes, ExpectedType);
}

static VOID
ViogpuEnd(
    PVIOGPU_DEVICE_EXTENSION Ext,
    UCHAR OldIrql
    )
{
    VideoPortReleaseSpinLock(Ext, Ext->Lock, OldIrql);
}

static BOOLEAN
ViogpuGetDisplayInfo(
    PVIOGPU_DEVICE_EXTENSION Ext,
    PULONG Width,
    PULONG Height
    )
{
    VIRTIO_GPU_RESP_DISPLAY_INFO *resp = (VIRTIO_GPU_RESP_DISPLAY_INFO *)Ext->Resp;
    BOOLEAN ok;
    UCHAR irql;

    ViogpuBegin(Ext, VIRTIO_GPU_CMD_GET_DISPLAY_INFO, sizeof(VIRTIO_GPU_CTRL_HDR), &irql);
    ok = ViogpuSubmit(Ext, VIRTIO_GPU_QUEUE_CONTROL, sizeof(VIRTIO_GPU_CTRL_HDR),
                      sizeof(*resp), VIRTIO_GPU_RESP_OK_DISPLAY_INFO);
    if (ok) {
        ok = (BOOLEAN)(resp->Modes[0].Enabled != 0);
        *Width = resp->Modes[0].Rect.Width;
        *Height = resp->Modes[0].Rect.Height;
    }
    ViogpuEnd(Ext, irql);
    return ok;
}

static VOID
ViogpuGetEdid(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    VIRTIO_GPU_GET_EDID *cmd;
    VIRTIO_GPU_RESP_EDID *resp = (VIRTIO_GPU_RESP_EDID *)Ext->Resp;
    UCHAR irql;

    cmd = ViogpuBegin(Ext, VIRTIO_GPU_CMD_GET_EDID, sizeof(*cmd), &irql);
    cmd->Scanout = 0;
    if (ViogpuSubmit(Ext, VIRTIO_GPU_QUEUE_CONTROL, sizeof(*cmd), sizeof(*resp),
                     VIRTIO_GPU_RESP_OK_EDID) &&
        resp->Size >= sizeof(Ext->Edid)) {
        VideoPortMoveMemory(Ext->Edid, resp->Edid, sizeof(Ext->Edid));
        Ext->EdidValid = TRUE;
    }
    ViogpuEnd(Ext, irql);
}

static BOOLEAN
ViogpuResourceCreate2d(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG ResourceId,
    ULONG Format,
    ULONG Width,
    ULONG Height
    )
{
    VIRTIO_GPU_RESOURCE_CREATE_2D *cmd;
    BOOLEAN ok;
    UCHAR irql;

    cmd = ViogpuBegin(Ext, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D, sizeof(*cmd), &irql);
    cmd->ResourceId = ResourceId;
    cmd->Format = Format;
    cmd->Width = Width;
    cmd->Height = Height;
    ok = ViogpuSubmit(Ext, VIRTIO_GPU_QUEUE_CONTROL, sizeof(*cmd),
                      sizeof(VIRTIO_GPU_CTRL_HDR), VIRTIO_GPU_RESP_OK_NODATA);
    ViogpuEnd(Ext, irql);
    return ok;
}

/* RESOURCE_UNREF or RESOURCE_DETACH_BACKING. */
static BOOLEAN
ViogpuResourceIdCommand(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG Type,
    ULONG ResourceId
    )
{
    VIRTIO_GPU_RESOURCE_ID_CMD *cmd;
    BOOLEAN ok;
    UCHAR irql;

    cmd = ViogpuBegin(Ext, Type, sizeof(*cmd), &irql);
    cmd->ResourceId = ResourceId;
    ok = ViogpuSubmit(Ext, VIRTIO_GPU_QUEUE_CONTROL, sizeof(*cmd),
                      sizeof(VIRTIO_GPU_CTRL_HDR), VIRTIO_GPU_RESP_OK_NODATA);
    ViogpuEnd(Ext, irql);
    return ok;
}

/* Attach guest memory, described by an entry array, as a resource's backing. */
static BOOLEAN
ViogpuAttachBacking(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG ResourceId,
    ULONGLONG EntriesPa,
    ULONG NumEntries
    )
{
    VIRTIO_GPU_RESOURCE_ATTACH_BACKING *cmd;
    BOOLEAN ok;
    UCHAR irql;

    cmd = ViogpuBegin(Ext, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING, sizeof(*cmd), &irql);
    cmd->ResourceId = ResourceId;
    cmd->NrEntries = NumEntries;
    ok = ViogpuSubmitEx(Ext, VIRTIO_GPU_QUEUE_CONTROL, sizeof(*cmd), EntriesPa,
                        NumEntries * sizeof(VIRTIO_GPU_MEM_ENTRY),
                        sizeof(VIRTIO_GPU_CTRL_HDR), VIRTIO_GPU_RESP_OK_NODATA);
    ViogpuEnd(Ext, irql);
    return ok;
}

static BOOLEAN
ViogpuSetScanout(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG ResourceId,
    ULONG Width,
    ULONG Height
    )
{
    VIRTIO_GPU_SET_SCANOUT *cmd;
    BOOLEAN ok;
    UCHAR irql;

    cmd = ViogpuBegin(Ext, VIRTIO_GPU_CMD_SET_SCANOUT, sizeof(*cmd), &irql);
    cmd->Rect.Width = Width;
    cmd->Rect.Height = Height;
    cmd->ScanoutId = 0;
    cmd->ResourceId = ResourceId;
    ok = ViogpuSubmit(Ext, VIRTIO_GPU_QUEUE_CONTROL, sizeof(*cmd),
                      sizeof(VIRTIO_GPU_CTRL_HDR), VIRTIO_GPU_RESP_OK_NODATA);
    ViogpuEnd(Ext, irql);
    return ok;
}

/* DESIGN.md 5.3: TRANSFER_TO_HOST_2D then RESOURCE_FLUSH for one rectangle. */
static BOOLEAN
ViogpuFlushRect(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG X,
    ULONG Y,
    ULONG Width,
    ULONG Height,
    ULONG Stride
    )
{
    VIRTIO_GPU_TRANSFER_TO_HOST_2D *transfer;
    VIRTIO_GPU_RESOURCE_FLUSH *flush;
    BOOLEAN ok;
    UCHAR irql;

    transfer = ViogpuBegin(Ext, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D, sizeof(*transfer), &irql);
    transfer->Rect.X = X;
    transfer->Rect.Y = Y;
    transfer->Rect.Width = Width;
    transfer->Rect.Height = Height;
    transfer->Offset = (ULONGLONG)Y * Stride + (ULONGLONG)X * 4;
    transfer->ResourceId = VIOGPU_FB_RESOURCE;
    ok = ViogpuSubmit(Ext, VIRTIO_GPU_QUEUE_CONTROL, sizeof(*transfer),
                      sizeof(VIRTIO_GPU_CTRL_HDR), VIRTIO_GPU_RESP_OK_NODATA);
    ViogpuEnd(Ext, irql);
    if (!ok) {
        return FALSE;
    }

    flush = ViogpuBegin(Ext, VIRTIO_GPU_CMD_RESOURCE_FLUSH, sizeof(*flush), &irql);
    flush->Rect.X = X;
    flush->Rect.Y = Y;
    flush->Rect.Width = Width;
    flush->Rect.Height = Height;
    flush->ResourceId = VIOGPU_FB_RESOURCE;
    ok = ViogpuSubmit(Ext, VIRTIO_GPU_QUEUE_CONTROL, sizeof(*flush),
                      sizeof(VIRTIO_GPU_CTRL_HDR), VIRTIO_GPU_RESP_OK_NODATA);
    ViogpuEnd(Ext, irql);
    return ok;
}

/* ---- Modes -------------------------------------------------------------- */

static VOID
ViogpuAddMode(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG Width,
    ULONG Height
    )
{
    ULONG i;

    if (Width < 640 || Height < 480 ||
        Width > VIOGPU_MAX_WIDTH || Height > VIOGPU_MAX_HEIGHT ||
        Ext->NumModes == VIOGPU_MAX_MODES) {
        return;
    }
    for (i = 0; i < Ext->NumModes; i++) {
        if (Ext->Modes[i].Width == Width && Ext->Modes[i].Height == Height) {
            return;
        }
    }
    Ext->Modes[Ext->NumModes].Width = (USHORT)Width;
    Ext->Modes[Ext->NumModes].Height = (USHORT)Height;
    Ext->NumModes++;
}

static VOID
ViogpuFillModeInfo(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG Index,
    PVIDEO_MODE_INFORMATION Info
    )
{
    ULONG width = Ext->Modes[Index].Width;
    ULONG height = Ext->Modes[Index].Height;

    VideoPortZeroMemory(Info, sizeof(*Info));
    Info->Length = sizeof(*Info);
    Info->ModeIndex = Index;
    Info->VisScreenWidth = width;
    Info->VisScreenHeight = height;
    Info->ScreenStride = width * 4;
    Info->NumberOfPlanes = 1;
    Info->BitsPerPlane = 32;
    Info->Frequency = 60;
    Info->XMillimeter = 320;
    Info->YMillimeter = 240;
    Info->NumberRedBits = 8;
    Info->NumberGreenBits = 8;
    Info->NumberBlueBits = 8;
    Info->RedMask = 0x00FF0000;
    Info->GreenMask = 0x0000FF00;
    Info->BlueMask = 0x000000FF;
    Info->AttributeFlags = VIDEO_MODE_COLOR | VIDEO_MODE_GRAPHICS;
    Info->VideoMemoryBitmapWidth = width;
    Info->VideoMemoryBitmapHeight = height;
}

/* Limit a host-requested size to what the framebuffer and XP can take. */
static VOID
ViogpuClampSize(
    PULONG Width,
    PULONG Height
    )
{
    if (*Width < 640) {
        *Width = 640;
    }
    if (*Height < 480) {
        *Height = 480;
    }
    if (*Width > VIOGPU_MAX_WIDTH) {
        *Width = VIOGPU_MAX_WIDTH;
    }
    if (*Height > VIOGPU_MAX_HEIGHT) {
        *Height = VIOGPU_MAX_HEIGHT;
    }
}

/*
 * Make sure a host-chosen size is in the mode list. Sizes that are not
 * standard modes go in the slots after FirstCustomMode; when the list is
 * full the oldest of those is reused, never the current mode.
 */
static VOID
ViogpuAddCustomMode(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG Width,
    ULONG Height
    )
{
    ULONG count = VIOGPU_MAX_MODES - Ext->FirstCustomMode;
    ULONG slot;
    ULONG i;

    for (i = 0; i < Ext->NumModes; i++) {
        if (Ext->Modes[i].Width == Width && Ext->Modes[i].Height == Height) {
            return;
        }
    }
    if (Ext->NumModes < VIOGPU_MAX_MODES) {
        ViogpuAddMode(Ext, Width, Height);
        return;
    }
    if (count == 0) {
        return;
    }

    slot = Ext->FirstCustomMode + Ext->NextCustomMode % count;
    Ext->NextCustomMode++;
    if (slot == Ext->CurrentMode) {
        if (count == 1) {
            return;
        }
        slot = Ext->FirstCustomMode + Ext->NextCustomMode % count;
        Ext->NextCustomMode++;
    }
    Ext->Modes[slot].Width = (USHORT)Width;
    Ext->Modes[slot].Height = (USHORT)Height;
}

/*
 * DESIGN.md 5.6 steps 1 to 3, deferred from the interrupt to the next query:
 * acknowledge a display event, re-read the display info, and record the size.
 * Passive level, from HwStartIO.
 */
static VOID
ViogpuRefreshPreferredMode(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    ULONG width = 0;
    ULONG height = 0;

    if (!Ext->DisplayEventPending || !Ext->QueuesLive) {
        return;
    }

    /* Clear the flag first so that an event arriving now is not lost. */
    Ext->DisplayEventPending = FALSE;
    if (Ext->DeviceCfg != NULL &&
        (VideoPortReadRegisterUlong((PULONG)(Ext->DeviceCfg + VIRTIO_GPU_CFG_EVENTS_READ)) &
         VIRTIO_GPU_EVENT_DISPLAY) != 0) {
        VideoPortWriteRegisterUlong((PULONG)(Ext->DeviceCfg + VIRTIO_GPU_CFG_EVENTS_CLEAR),
                                    VIRTIO_GPU_EVENT_DISPLAY);
    }

    if (!ViogpuGetDisplayInfo(Ext, &width, &height)) {
        return;
    }
    ViogpuClampSize(&width, &height);
    if (width == Ext->PreferredWidth && height == Ext->PreferredHeight) {
        return;
    }

    Ext->PreferredWidth = width;
    Ext->PreferredHeight = height;
    Ext->PreferredChangeCount++;
    ViogpuAddCustomMode(Ext, width, height);
    ViogpuLog(("host preferred size now %ux%u (change %u)\n",
               width, height, Ext->PreferredChangeCount));
}

/* DESIGN.md 5.2. */
static VP_STATUS
ViogpuSetMode(
    PVIOGPU_DEVICE_EXTENSION Ext,
    ULONG Index
    )
{
    ULONG width;
    ULONG height;
    UCHAR irql;

    if (Index >= Ext->NumModes) {
        return ERROR_INVALID_PARAMETER;
    }
    width = Ext->Modes[Index].Width;
    height = Ext->Modes[Index].Height;
    ViogpuLog(("set mode %u: %ux%u\n", Index, width, height));

    /*
     * Stop new flushes. A batch already on the queue is ahead of the commands
     * below, so it still completes against the old resource.
     */
    VideoPortAcquireSpinLock(Ext, Ext->Lock, &irql);
    Ext->ModeActive = FALSE;
    Ext->NumPending = 0;
    Ext->SourceOffset = 0;
    ViogpuDropShared(Ext);
    ViogpuCursorRun(Ext);       /* closes the gate: no mode */
    VideoPortReleaseSpinLock(Ext, Ext->Lock, irql);

    /* A reset (text mode, power) leaves the device needing bring-up again. */
    if (!Ext->QueuesLive && !ViogpuStartDevice(Ext)) {
        return ERROR_DEV_NOT_EXIST;
    }

    if (Ext->ResourceCreated) {
        ViogpuSetScanout(Ext, 0, 0, 0);
        ViogpuResourceIdCommand(Ext, VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING, VIOGPU_FB_RESOURCE);
        ViogpuResourceIdCommand(Ext, VIRTIO_GPU_CMD_RESOURCE_UNREF, VIOGPU_FB_RESOURCE);
        Ext->ResourceCreated = FALSE;
    }

    VideoPortZeroMemory(Ext->FrameBuffer, width * height * 4);

    if (!ViogpuResourceCreate2d(Ext, VIOGPU_FB_RESOURCE, VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM,
                                width, height)) {
        return ERROR_INVALID_FUNCTION;
    }
    Ext->ResourceCreated = TRUE;

    if (!ViogpuAttachBacking(Ext, VIOGPU_FB_RESOURCE, Ext->EntriesPa, Ext->NumEntries) ||
        !ViogpuSetScanout(Ext, VIOGPU_FB_RESOURCE, width, height) ||
        !ViogpuFlushRect(Ext, 0, 0, width, height, width * 4)) {
        return ERROR_INVALID_FUNCTION;
    }

    /*
     * The cursor resource (DESIGN.md 5.4) is created once per device start.
     * Failure only costs the hardware cursor, so the mode set still succeeds.
     */
    if (!Ext->CursorResourceCreated) {
        VIRTIO_GPU_MEM_ENTRY *entry =
            (VIRTIO_GPU_MEM_ENTRY *)(Ext->FlushBuf + VIOGPU_CURSOR_ENTRY);

        entry->Addr = Ext->CursorBufferPa;
        entry->Length = VIOGPU_CURSOR_BYTES;
        entry->Padding = 0;
        if (ViogpuResourceCreate2d(Ext, VIOGPU_CURSOR_RESOURCE, VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM,
                                   VIOGPU_CURSOR_SIZE, VIOGPU_CURSOR_SIZE) &&
            ViogpuAttachBacking(Ext, VIOGPU_CURSOR_RESOURCE,
                                Ext->FlushBufPa + VIOGPU_CURSOR_ENTRY, 1)) {
            Ext->CursorResourceCreated = TRUE;
        } else {
            ViogpuLog(("cursor resource creation failed\n"));
        }
    }

    VideoPortAcquireSpinLock(Ext, Ext->Lock, &irql);
    Ext->CurrentMode = Index;
    Ext->ModeActive = TRUE;

    /* Replay the cursor: a reset lost it, and requests may have been held. */
    if (Ext->CursorShapeValid && !Ext->CursorShapeOnHost) {
        Ext->CursorShapeDirty = TRUE;
    }
    if (Ext->CursorShapeDirty && !Ext->CursorTransferInFlight) {
        ViogpuSubmitCursorTransfer(Ext);
    }
    ViogpuCursorRun(Ext);
    VideoPortReleaseSpinLock(Ext, Ext->Lock, irql);
    ViogpuLog(("mode %u active\n", Index));
    return NO_ERROR;
}

/* ---- PCI discovery ------------------------------------------------------ */

/* Describe video memory as runs of physically adjacent pages. */
static VOID
ViogpuBuildBacking(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    VIRTIO_GPU_MEM_ENTRY *entries = Ext->Entries;
    ULONGLONG pa;
    ULONG offset;
    ULONG n = 0;

    for (offset = 0; offset < Ext->VramBytes; offset += VIOGPU_PAGE_SIZE) {
        pa = (ULONGLONG)MmGetPhysicalAddress(Ext->FrameBuffer + offset).QuadPart;
        if (n > 0 && entries[n - 1].Addr + entries[n - 1].Length == pa) {
            entries[n - 1].Length += VIOGPU_PAGE_SIZE;
        } else {
            entries[n].Addr = pa;
            entries[n].Length = VIOGPU_PAGE_SIZE;
            entries[n].Padding = 0;
            n++;
        }
    }
    Ext->NumEntries = n;
}

/*
 * Allocate video memory (DESIGN.md 7 and 12.3) and its MDL for user-mode
 * mappings. First the full block as loose pages mapped into system space;
 * failing that, the primary region alone, contiguous or from nonpaged pool.
 */
static BOOLEAN
ViogpuAllocateVideoMemory(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS skip;
    PVOID mdl;

    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFF;
    skip.QuadPart = 0;

    mdl = MmAllocatePagesForMdl(low, high, skip, VIOGPU_VRAM_BYTES);
    if (mdl != NULL) {
        ULONG got = ((VIOGPU_MDL_HEADER *)mdl)->ByteCount;

        if (got == VIOGPU_VRAM_BYTES) {
            Ext->FrameBuffer = MmMapLockedPagesSpecifyCache(mdl, VIOGPU_KERNEL_MODE, VIOGPU_MM_CACHED,
                                                            NULL, FALSE, VIOGPU_NORMAL_PAGE_PRIORITY);
        }
        if (Ext->FrameBuffer != NULL) {
            Ext->FrameBufferMdl = mdl;
            Ext->VramBytes = VIOGPU_VRAM_BYTES;
            ViogpuLog(("video memory: %u bytes of pages, mapped at %p\n", got, Ext->FrameBuffer));
            return TRUE;
        }
        ViogpuLog(("video memory: got %u of %u bytes, mapping %s\n", got, VIOGPU_VRAM_BYTES,
                   got == VIOGPU_VRAM_BYTES ? "failed" : "not tried"));
        MmFreePagesFromMdl(mdl);
        ExFreePool(mdl);
    } else {
        ViogpuLog(("video memory: MmAllocatePagesForMdl failed\n"));
    }

    /*
     * The primary region alone. (In the XP SP3 test guest the 9.2 MB
     * contiguous request fails even at boot; the pool allocation succeeds and
     * has so far come back as a single physical run anyway.)
     */
    Ext->VramBytes = VIOGPU_FB_BYTES;
    Ext->FrameBuffer = VideoPortAllocateContiguousMemory(Ext, VIOGPU_FB_BYTES, high);
    if (Ext->FrameBuffer == NULL) {
        Ext->FrameBuffer = VideoPortAllocatePool(Ext, VpNonPagedPool, VIOGPU_FB_BYTES, 'ugoV');
    }
    if (Ext->FrameBuffer == NULL) {
        return FALSE;
    }
    Ext->FrameBufferMdl = IoAllocateMdl(Ext->FrameBuffer, VIOGPU_FB_BYTES, FALSE, FALSE, NULL);
    if (Ext->FrameBufferMdl != NULL) {
        MmBuildMdlForNonPagedPool(Ext->FrameBufferMdl);
    }
    return TRUE;
}

/* Map the structure a virtio PCI capability points at. */
static PUCHAR
ViogpuMapCapability(
    PVIOGPU_DEVICE_EXTENSION Ext,
    const UCHAR *PciHeader,
    const VIRTIO_PCI_CAP *Cap
    )
{
    PHYSICAL_ADDRESS address;
    ULONG barLow;
    ULONG barHigh = 0;

    if (Cap->Bar > 5 || Cap->Length == 0) {
        return NULL;
    }

    barLow = *(const ULONG UNALIGNED *)(PciHeader + PCI_CFG_BAR0 + Cap->Bar * 4);
    if (barLow & 1) {
        ViogpuLog(("BAR%u is an I/O BAR; not supported\n", Cap->Bar));
        return NULL;
    }
    if ((barLow & 0x6) == 0x4 && Cap->Bar < 5) {
        barHigh = *(const ULONG UNALIGNED *)(PciHeader + PCI_CFG_BAR0 + (Cap->Bar + 1) * 4);
    }

    address.LowPart = barLow & ~0xFu;
    address.HighPart = (LONG)barHigh;
    address.QuadPart += Cap->Offset;

    return VideoPortGetDeviceBase(Ext, address, Cap->Length, VIDEO_MEMORY_SPACE_MEMORY);
}

/* Walk the PCI capability list and map the four virtio structures. */
static BOOLEAN
ViogpuMapDevice(
    PVIOGPU_DEVICE_EXTENSION Ext
    )
{
    UCHAR header[64];
    VIRTIO_PCI_CAP cap;
    UCHAR offset;
    ULONG guard;

    if (VideoPortGetBusData(Ext, PCIConfiguration, 0, header, 0, sizeof(header)) != sizeof(header)) {
        return FALSE;
    }
    if (*(USHORT UNALIGNED *)&header[0] != VIRTIO_PCI_VENDOR_ID ||
        *(USHORT UNALIGNED *)&header[2] != VIRTIO_PCI_DEVICE_ID_GPU) {
        return FALSE;
    }
    if ((header[PCI_CFG_STATUS] & PCI_STATUS_CAP_LIST) == 0) {
        return FALSE;
    }

    offset = header[PCI_CFG_CAP_PTR] & 0xFC;
    for (guard = 0; offset >= 0x40 && guard < 48; guard++) {
        VideoPortZeroMemory(&cap, sizeof(cap));
        if (VideoPortGetBusData(Ext, PCIConfiguration, 0, &cap, offset, sizeof(cap)) < 2) {
            break;
        }

        if (cap.CapVndr == PCI_CAP_ID_VENDOR && cap.CapLen >= 16) {
            ViogpuLog(("cap type %u: BAR%u offset %x length %x\n",
                       cap.CfgType, cap.Bar, cap.Offset, cap.Length));

            /* The first capability of each type is the preferred one. */
            switch (cap.CfgType) {
            case VIRTIO_PCI_CAP_COMMON_CFG:
                if (Ext->CommonCfg == NULL && cap.Length >= VIRTIO_COMMON_MIN_LENGTH) {
                    Ext->CommonCfg = ViogpuMapCapability(Ext, header, &cap);
                }
                break;
            case VIRTIO_PCI_CAP_NOTIFY_CFG:
                if (Ext->NotifyCfg == NULL && cap.CapLen >= 20) {
                    Ext->NotifyCfg = ViogpuMapCapability(Ext, header, &cap);
                    Ext->NotifyCfgLength = cap.Length;
                    Ext->NotifyOffMultiplier = cap.NotifyOffMultiplier;
                }
                break;
            case VIRTIO_PCI_CAP_ISR_CFG:
                if (Ext->IsrCfg == NULL) {
                    Ext->IsrCfg = ViogpuMapCapability(Ext, header, &cap);
                }
                break;
            case VIRTIO_PCI_CAP_DEVICE_CFG:
                if (Ext->DeviceCfg == NULL) {
                    Ext->DeviceCfg = ViogpuMapCapability(Ext, header, &cap);
                }
                break;
            }
        }
        offset = cap.CapNext & 0xFC;
    }

    return (BOOLEAN)(Ext->CommonCfg != NULL && Ext->NotifyCfg != NULL && Ext->IsrCfg != NULL);
}

/* ---- Miniport callbacks ------------------------------------------------- */

static VP_STATUS
ViogpuFindAdapter(
    PVOID HwDeviceExtension,
    PVOID HwContext,
    PWSTR ArgumentString,
    PVIDEO_PORT_CONFIG_INFO ConfigInfo,
    PUCHAR Again
    )
{
    static const WCHAR adapterString[] = L"QEMU virtio-vga";
    PVIOGPU_DEVICE_EXTENSION ext = HwDeviceExtension;
    VIDEO_ACCESS_RANGE ranges[6];
    PHYSICAL_ADDRESS highest;
    ULONG memorySize = VIOGPU_FB_BYTES;
    VP_STATUS spinLockStatus;
    ULONG width = 0;
    ULONG height = 0;
    ULONG i;

    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(ArgumentString);

    *Again = FALSE;
    if (ConfigInfo->Length < sizeof(VIDEO_PORT_CONFIG_INFO)) {
        return ERROR_INVALID_PARAMETER;
    }

    /* Claims the PCI resources and fills in the interrupt in ConfigInfo. */
    VideoPortZeroMemory(ranges, sizeof(ranges));
    if (VideoPortGetAccessRanges(ext, 0, NULL, 6, ranges, NULL, NULL, NULL) != NO_ERROR) {
        ViogpuLog(("VideoPortGetAccessRanges failed\n"));
        return ERROR_DEV_NOT_EXIST;
    }
    ViogpuLog(("interrupt level %u vector %u\n",
               ConfigInfo->BusInterruptLevel, ConfigInfo->BusInterruptVector));

    if (!ViogpuMapDevice(ext)) {
        ViogpuLog(("virtio capabilities missing or unmappable\n"));
        return ERROR_DEV_NOT_EXIST;
    }

    highest.LowPart = 0xFFFFFFFF;
    highest.HighPart = 0;
    ext->Dma = VideoPortAllocateContiguousMemory(ext, VIOGPU_DMA_BYTES, highest);
    spinLockStatus = VideoPortCreateSpinLock(ext, &ext->Lock);
    if (ext->Dma == NULL || !ViogpuAllocateVideoMemory(ext) || spinLockStatus != NO_ERROR) {
        ViogpuLog(("allocation failed: dma %p framebuffer %p spin lock status %u\n",
                   ext->Dma, ext->FrameBuffer, spinLockStatus));
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    ext->DmaPa = (ULONGLONG)MmGetPhysicalAddress(ext->Dma).QuadPart;
    ext->Cmd = ext->Dma + VIOGPU_NUM_QUEUES * VIOGPU_PAGE_SIZE + VIOGPU_CMD_OFFSET;
    ext->Resp = ext->Dma + VIOGPU_NUM_QUEUES * VIOGPU_PAGE_SIZE + VIOGPU_RESP_OFFSET;
    ext->CmdPa = ext->DmaPa + VIOGPU_NUM_QUEUES * VIOGPU_PAGE_SIZE + VIOGPU_CMD_OFFSET;
    ext->RespPa = ext->DmaPa + VIOGPU_NUM_QUEUES * VIOGPU_PAGE_SIZE + VIOGPU_RESP_OFFSET;
    ext->FlushBuf = ext->Dma + VIOGPU_NUM_QUEUES * VIOGPU_PAGE_SIZE + VIOGPU_FLUSH_OFFSET;
    ext->FlushBufPa = ext->DmaPa + VIOGPU_NUM_QUEUES * VIOGPU_PAGE_SIZE + VIOGPU_FLUSH_OFFSET;
    ext->SlotBuf = ext->Dma + VIOGPU_SLOT_PAGE_OFFSET;
    ext->SlotBufPa = ext->DmaPa + VIOGPU_SLOT_PAGE_OFFSET;
    ext->HoldOffMs = VIOGPU_FLUSH_HOLDOFF_MS;
    ext->BurstMaxMs = VIOGPU_FLUSH_BURST_MAX_MS;
    ext->Shared = (VIOGPU_FLUSH_SHARED *)(ext->FlushBuf + VIOGPU_SHARED_OFFSET);
    VideoPortZeroMemory(ext->Shared, sizeof(*ext->Shared));
    ext->SharedEnabled = TRUE;
    ext->SharedCursorEnabled = TRUE;
    ext->Tuning = ViogpuReadTuning();
    KeInitializeTimer(ext->HoldOffTimer);
    KeInitializeDpc(ext->HoldOffDpc, ViogpuHoldOffDpc, ext);
    ext->TimerReady = TRUE;
    ext->CursorBuffer = ext->Dma + VIOGPU_CURSOR_OFFSET;
    ext->CursorBufferPa = ext->DmaPa + VIOGPU_CURSOR_OFFSET;
    VideoPortZeroMemory(ext->CursorBuffer, VIOGPU_CURSOR_BYTES);
    ext->CurrentMode = VIOGPU_NO_MODE;
    ext->Entries = (VIRTIO_GPU_MEM_ENTRY *)(ext->Dma + VIOGPU_ENTRY_OFFSET);
    ext->EntriesPa = ext->DmaPa + VIOGPU_ENTRY_OFFSET;
    ViogpuBuildBacking(ext);
    ViogpuLog(("video memory va %p, %u bytes in %u physical runs\n", ext->FrameBuffer,
               ext->VramBytes, ext->NumEntries));
    memorySize = ext->VramBytes;

    /*
     * Bring the device up here rather than in HwInitialize: videoprt can ask
     * for the monitor child (and its EDID) before the first open.
     */
    if (!ViogpuStartDevice(ext)) {
        return ERROR_DEV_NOT_EXIST;
    }

    if (ViogpuGetDisplayInfo(ext, &width, &height)) {
        ViogpuLog(("host preferred size %ux%u\n", width, height));
        ViogpuClampSize(&width, &height);
        ext->PreferredWidth = width;
        ext->PreferredHeight = height;
        ViogpuAddMode(ext, width, height);
    }
    if (ext->EdidNegotiated) {
        ViogpuGetEdid(ext);
        ViogpuLog(("EDID %s\n", ext->EdidValid ? "read" : "not available"));
    }
    for (i = 0; i < sizeof(ViogpuStandardModes) / sizeof(ViogpuStandardModes[0]); i++) {
        ViogpuAddMode(ext, ViogpuStandardModes[i].Width, ViogpuStandardModes[i].Height);
    }
    ext->FirstCustomMode = ext->NumModes;

    /* Not VGA compatible as far as videoprt is concerned; vga.sys keeps text mode. */
    ConfigInfo->VdmPhysicalVideoMemoryAddress.QuadPart = 0;
    ConfigInfo->VdmPhysicalVideoMemoryLength = 0;
    ConfigInfo->NumEmulatorAccessEntries = 0;
    ConfigInfo->EmulatorAccessEntries = NULL;
    ConfigInfo->EmulatorAccessEntriesContext = 0;
    ConfigInfo->HardwareStateSize = 0;

    VideoPortSetRegistryParameters(ext, L"HardwareInformation.AdapterString",
                                   (PVOID)adapterString, sizeof(adapterString));
    VideoPortSetRegistryParameters(ext, L"HardwareInformation.MemorySize",
                                   &memorySize, sizeof(memorySize));

    /*
     * The commands above were polled, but each completion still set the ISR
     * status and raised INTx, and nothing has read it since. videoprt
     * connects the interrupt when this returns; with the line still raised,
     * KVM's in-kernel IOAPIC delivers it at once, before videoprt is ready
     * for VideoPortQueueDpc, and XP stops with 0xD1 at address 0. Reading
     * the status lowers the line.
     */
    if (VideoPortReadRegisterUchar(ext->IsrCfg) & VIRTIO_ISR_CONFIG) {
        ext->DisplayEventPending = TRUE;
    }

    return NO_ERROR;
}

static BOOLEAN
ViogpuInitialize(
    PVOID HwDeviceExtension
    )
{
    PVIOGPU_DEVICE_EXTENSION ext = HwDeviceExtension;

    /* The device was brought up in HwFindAdapter. videoprt is ready for DPCs by now. */
    ext->Initialized = TRUE;
    return TRUE;
}

static BOOLEAN
ViogpuInterrupt(
    PVOID HwDeviceExtension
    )
{
    PVIOGPU_DEVICE_EXTENSION ext = HwDeviceExtension;
    UCHAR isr;

    if (ext->IsrCfg == NULL) {
        return FALSE;
    }

    /* Reading the ISR status clears it and deasserts INTx. */
    isr = VideoPortReadRegisterUchar(ext->IsrCfg);
    if (isr == 0) {
        return FALSE;
    }

    /*
     * Only two bits are defined. Anything else is not a status: on waking
     * from standby the card's memory decoding is off until the PCI driver
     * restores it, and the read returns 0xFF. The interrupt line is shared,
     * so claiming such an interrupt would take it from the device that
     * raised it.
     */
    if (isr & ~(VIRTIO_ISR_QUEUE | VIRTIO_ISR_CONFIG)) {
        return FALSE;
    }
    if (isr & VIRTIO_ISR_CONFIG) {
        /* Picked up by the next IOCTL_VIOGPU_GET_PREFERRED_MODE. */
        ext->DisplayEventPending = TRUE;
    }
    /*
     * Before HwInitialize every command is polled, and videoprt may not be
     * ready to queue a DPC (see the end of ViogpuFindAdapter): the read
     * above has cleared the interrupt, which is all it needs.
     */
    if ((isr & VIRTIO_ISR_QUEUE) && ext->Initialized) {
        VideoPortQueueDpc(ext, ViogpuDpc, NULL);
    }
    return TRUE;
}

static BOOLEAN
ViogpuResetHw(
    PVOID HwDeviceExtension,
    ULONG Columns,
    ULONG Rows
    )
{
    UNREFERENCED_PARAMETER(Columns);
    UNREFERENCED_PARAMETER(Rows);

    ViogpuResetDevice(HwDeviceExtension);

    /* FALSE asks the HAL to set the text mode through the video BIOS. */
    return FALSE;
}

static VP_STATUS
ViogpuGetPowerState(
    PVOID HwDeviceExtension,
    ULONG HwId,
    PVIDEO_POWER_MANAGEMENT VideoPowerControl
    )
{
    UNREFERENCED_PARAMETER(HwDeviceExtension);

    /*
     * Refuse the adapter's sleeping states so that XP does not offer standby,
     * as the stock VGA driver does. Waking from S3 ends in a bugcheck
     * (DESIGN.md 5.7). Hibernate and shutdown power the machine off and come
     * back through a normal boot, so they stay allowed. The monitor child may
     * take any state; nothing is done for it.
     */
    if (HwId == DISPLAY_ADAPTER_HW_ID) {
        switch (VideoPowerControl->PowerState) {
        case VideoPowerOn:
        case VideoPowerHibernate:
        case VideoPowerShutdown:
            return NO_ERROR;
        default:
            return ERROR_INVALID_FUNCTION;
        }
    }
    return NO_ERROR;
}

static VP_STATUS
ViogpuSetPowerState(
    PVOID HwDeviceExtension,
    ULONG HwId,
    PVIDEO_POWER_MANAGEMENT VideoPowerControl
    )
{
    PVIOGPU_DEVICE_EXTENSION ext = HwDeviceExtension;

    /* Powering down is a reset; the next mode set brings the device back. */
    if (HwId == DISPLAY_ADAPTER_HW_ID &&
        VideoPowerControl->PowerState != VideoPowerOn &&
        VideoPowerControl->PowerState != VideoPowerHibernate) {
        ViogpuLog(("power state %u: reset\n", VideoPowerControl->PowerState));
        ViogpuResetDeviceLocked(ext);
    }
    return NO_ERROR;
}

static ULONG
ViogpuGetVideoChildDescriptor(
    PVOID HwDeviceExtension,
    PVIDEO_CHILD_ENUM_INFO ChildEnumInfo,
    PVIDEO_CHILD_TYPE VideoChildType,
    PUCHAR ChildDescriptor,
    PULONG UId,
    PULONG Unused
    )
{
    PVIOGPU_DEVICE_EXTENSION ext = HwDeviceExtension;

    /* Index 0 is reserved for ACPI enumeration; one monitor at index 1. */
    if (ChildEnumInfo->ChildIndex != 1) {
        return VIDEO_ENUM_NO_MORE_DEVICES;
    }

    *VideoChildType = Monitor;
    *UId = 1;
    *Unused = 0;
    if (ext->EdidValid && ChildDescriptor != NULL &&
        ChildEnumInfo->ChildDescriptorSize >= sizeof(ext->Edid)) {
        VideoPortMoveMemory(ChildDescriptor, ext->Edid, sizeof(ext->Edid));
    }
    return VIDEO_ENUM_MORE_DEVICES;
}

static BOOLEAN
ViogpuProbeSync(
    PVOID Context
    )
{
    UNREFERENCED_PARAMETER(Context);
    return TRUE;
}

/*
 * IOCTL_VIOGPU_PROBE: run Count iterations of one operation and stamp the
 * time stamp counter when done, for ddtest ioctl.
 */
static VOID
ViogpuProbe(
    PVIOGPU_DEVICE_EXTENSION Ext,
    VIOGPU_PROBE *Probe,
    ULONGLONG Enter
    )
{
    ULONG count = Probe->Count > VIOGPU_PROBE_MAX_COUNT ? VIOGPU_PROBE_MAX_COUNT : Probe->Count;
    volatile ULONG sink = 0;
    UCHAR irql;
    ULONG i;

    Probe->Enter = Enter;
    Probe->Irql = VideoPortGetCurrentIrql();
    for (i = 0; i < count; i++) {
        switch (Probe->Test) {
        case VIOGPU_PROBE_TSC:
            sink += (ULONG)__rdtsc();
            break;
        case VIOGPU_PROBE_IRQL:
            sink += VideoPortGetCurrentIrql();
            break;
        case VIOGPU_PROBE_SPINLOCK:
            VideoPortAcquireSpinLock(Ext, Ext->Lock, &irql);
            VideoPortReleaseSpinLock(Ext, Ext->Lock, irql);
            break;
        case VIOGPU_PROBE_SYNC:
            VideoPortSynchronizeExecution(Ext, VpHighPriority, ViogpuProbeSync, NULL);
            break;
        case VIOGPU_PROBE_QPC:
            sink += (ULONG)VideoPortQueryPerformanceCounter(Ext, NULL);
            break;
        case VIOGPU_PROBE_MMIO:
            sink += CommonRead8(Ext, VIRTIO_COMMON_STATUS);
            break;
        case VIOGPU_PROBE_PORT:
            sink += VideoPortReadPortUchar((PUCHAR)0x3CC);
            break;
        default:
            break;
        }
    }
    Probe->Leave = __rdtsc();
}

static BOOLEAN
ViogpuStartIO(
    PVOID HwDeviceExtension,
    PVIDEO_REQUEST_PACKET RequestPacket
    )
{
    PVIOGPU_DEVICE_EXTENSION ext = HwDeviceExtension;
    VP_STATUS status = ERROR_INVALID_FUNCTION;
    ULONG information = 0;
    ULONG i;

    switch (RequestPacket->IoControlCode) {

    case IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES: {
        PVIDEO_NUM_MODES out = RequestPacket->OutputBuffer;

        if (RequestPacket->OutputBufferLength < sizeof(*out)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        out->NumModes = ext->NumModes;
        out->ModeInformationLength = sizeof(VIDEO_MODE_INFORMATION);
        information = sizeof(*out);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIDEO_QUERY_AVAIL_MODES: {
        PVIDEO_MODE_INFORMATION out = RequestPacket->OutputBuffer;

        if (RequestPacket->OutputBufferLength < ext->NumModes * sizeof(*out)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        for (i = 0; i < ext->NumModes; i++) {
            ViogpuFillModeInfo(ext, i, &out[i]);
        }
        information = ext->NumModes * sizeof(*out);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIDEO_QUERY_CURRENT_MODE: {
        PVIDEO_MODE_INFORMATION out = RequestPacket->OutputBuffer;

        if (RequestPacket->OutputBufferLength < sizeof(*out)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        if (ext->CurrentMode == VIOGPU_NO_MODE) {
            status = ERROR_INVALID_FUNCTION;
            break;
        }
        ViogpuFillModeInfo(ext, ext->CurrentMode, out);
        information = sizeof(*out);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIDEO_SET_CURRENT_MODE: {
        PVIDEO_MODE in = RequestPacket->InputBuffer;

        if (RequestPacket->InputBufferLength < sizeof(*in)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        /* The top two bits are the NO_ZERO_MEMORY and MAP_MEM_LINEAR flags. */
        status = ViogpuSetMode(ext, in->RequestedMode & 0x3FFFFFFF);
        break;
    }

    case IOCTL_VIDEO_MAP_VIDEO_MEMORY: {
        PVIDEO_MEMORY_INFORMATION out = RequestPacket->OutputBuffer;

        if (RequestPacket->InputBufferLength < sizeof(VIDEO_MEMORY) ||
            RequestPacket->OutputBufferLength < sizeof(*out)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        /* Nonpaged system memory: valid in every process and session. */
        out->VideoRamBase = ext->FrameBuffer;
        out->VideoRamLength = ext->VramBytes;
        out->FrameBufferBase = ext->FrameBuffer;
        out->FrameBufferLength = VIOGPU_FB_BYTES;
        information = sizeof(*out);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIOGPU_FLUSH: {
        VIOGPU_RECT *in = RequestPacket->InputBuffer;
        LONG width;
        LONG height;
        LONG left;
        LONG top;
        LONG right;
        LONG bottom;

        if (RequestPacket->InputBufferLength < sizeof(*in)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        if (!ext->ModeActive) {
            status = ERROR_INVALID_FUNCTION;
            break;
        }

        /* Clip to the screen; an empty result is not an error. */
        width = ext->Modes[ext->CurrentMode].Width;
        height = ext->Modes[ext->CurrentMode].Height;
        left = in->Left < 0 ? 0 : in->Left;
        top = in->Top < 0 ? 0 : in->Top;
        right = in->Right > width ? width : in->Right;
        bottom = in->Bottom > height ? height : in->Bottom;
        if (left < right && top < bottom) {
            ViogpuQueueFlush(ext, left, top, right, bottom);
        }
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIOGPU_FLUSH_CONTROL: {
        VIOGPU_FLUSH_CONTROL *in = RequestPacket->InputBuffer;
        VIOGPU_FLUSH_STATS *out = RequestPacket->OutputBuffer;
        VIOGPU_FLUSH_CONTROL control;

        if (RequestPacket->InputBufferLength < sizeof(*in) ||
            RequestPacket->OutputBufferLength < sizeof(*out)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        /* The IOCTL is buffered: *in and *out are the same memory. */
        control = *in;
        if (!ViogpuFlushControl(ext, &control, out)) {
            status = ERROR_ACCESS_DENIED;
            break;
        }
        information = sizeof(*out);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIOGPU_SET_SOURCE: {
        ULONG *in = RequestPacket->InputBuffer;

        if (RequestPacket->InputBufferLength < sizeof(*in)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        status = ViogpuSetSource(ext, *in) ? NO_ERROR : ERROR_INVALID_PARAMETER;
        break;
    }

    case IOCTL_VIOGPU_GET_VIDEO_MEMORY: {
        VIOGPU_VIDEO_MEMORY *out = RequestPacket->OutputBuffer;

        if (RequestPacket->OutputBufferLength < sizeof(*out)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        out->TotalBytes = ext->VramBytes;
        out->PrimaryBytes = VIOGPU_FB_BYTES;
        if (ext->VramBytes == VIOGPU_VRAM_BYTES) {
            out->HeapOffset = VIOGPU_FB_BYTES;
            out->HeapBytes = VIOGPU_HEAP_BYTES;
            out->CompositeOffset = VIOGPU_FB_BYTES + VIOGPU_HEAP_BYTES;
            out->CompositeBytes = VIOGPU_COMPOSITE_BYTES;
        } else {
            out->HeapOffset = 0;
            out->HeapBytes = 0;
            out->CompositeOffset = 0;
            out->CompositeBytes = 0;
        }
        information = sizeof(*out);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIOGPU_GET_PREFERRED_MODE: {
        VIOGPU_PREFERRED_MODE *out = RequestPacket->OutputBuffer;

        if (RequestPacket->OutputBufferLength < sizeof(*out)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        ViogpuRefreshPreferredMode(ext);
        out->Width = ext->PreferredWidth;
        out->Height = ext->PreferredHeight;
        out->ChangeCount = ext->PreferredChangeCount;
        information = sizeof(*out);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIOGPU_GET_CURSOR_BUFFER: {
        PVOID *out = RequestPacket->OutputBuffer;

        if (RequestPacket->OutputBufferLength < sizeof(*out)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        /* Nonpaged system memory, like the framebuffer. */
        *out = ext->CursorBuffer;
        information = sizeof(*out);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIOGPU_GET_FLUSH_SHARED: {
        PVOID *out = RequestPacket->OutputBuffer;

        if (RequestPacket->OutputBufferLength < sizeof(*out)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        /* Nonpaged system memory in the DMA block; never given to the device. */
        *out = (PVOID)ext->Shared;
        information = sizeof(*out);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIOGPU_SET_CURSOR:
        if (RequestPacket->InputBufferLength < sizeof(VIOGPU_CURSOR_SHAPE)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        ViogpuSetCursor(ext, RequestPacket->InputBuffer);
        status = NO_ERROR;
        break;

    case IOCTL_VIOGPU_MOVE_CURSOR:
        if (RequestPacket->InputBufferLength < sizeof(VIOGPU_CURSOR_POS)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        ViogpuMoveCursor(ext, RequestPacket->InputBuffer);
        status = NO_ERROR;
        break;

    case IOCTL_VIOGPU_PROBE: {
        ULONGLONG enter = __rdtsc();
        VIOGPU_PROBE *probe = RequestPacket->InputBuffer;

        if (RequestPacket->InputBufferLength < sizeof(*probe) ||
            RequestPacket->OutputBufferLength < sizeof(*probe)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        if (!ext->Tuning) {
            status = ERROR_ACCESS_DENIED;
            break;
        }
        /* Buffered: the input is also the output. */
        ViogpuProbe(ext, probe, enter);
        information = sizeof(*probe);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIDEO_GET_CHILD_STATE: {
        PULONG out = RequestPacket->OutputBuffer;

        if (RequestPacket->OutputBufferLength < sizeof(*out)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        /* The one monitor child is always connected. */
        *out = VIDEO_CHILD_ACTIVE;
        information = sizeof(*out);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIDEO_UNMAP_VIDEO_MEMORY:
        status = NO_ERROR;
        break;

    case IOCTL_VIDEO_SHARE_VIDEO_MEMORY: {
        PVIDEO_SHARE_MEMORY in = RequestPacket->InputBuffer;
        PVIDEO_SHARE_MEMORY_INFORMATION out = RequestPacket->OutputBuffer;
        PVOID address = NULL;
        ULONG viewOffset;
        ULONG viewSize;

        if (RequestPacket->InputBufferLength < sizeof(*in) ||
            RequestPacket->OutputBufferLength < sizeof(*out)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        /* The IOCTL is buffered: *in and *out are the same memory. */
        viewOffset = in->ViewOffset;
        viewSize = in->ViewSize;
        /*
         * HwStartIO runs on the caller's thread, so the mapping goes into the
         * current process; that is the only process this can serve.
         */
        if (ext->FrameBufferMdl == NULL || in->ProcessHandle != VIOGPU_CURRENT_PROCESS ||
            viewOffset > ext->VramBytes || viewSize > ext->VramBytes - viewOffset) {
            ViogpuLog(("share video memory refused: process %p offset %u size %u\n",
                       in->ProcessHandle, viewOffset, viewSize));
            status = ERROR_INVALID_PARAMETER;
            break;
        }

        /* A user-mode mapping raises an exception on failure, not NULL. */
        __try {
            address = MmMapLockedPagesSpecifyCache(ext->FrameBufferMdl, VIOGPU_USER_MODE,
                                                   VIOGPU_MM_CACHED, NULL, FALSE,
                                                   VIOGPU_NORMAL_PAGE_PRIORITY);
        } __except (1) {
            address = NULL;
        }
        if (address == NULL) {
            ViogpuLog(("share video memory: mapping failed\n"));
            status = ERROR_NOT_ENOUGH_MEMORY;
            break;
        }

        /* All of video memory is mapped; the view starts ViewOffset into it. */
        out->SharedViewOffset = viewOffset;
        out->SharedViewSize = viewSize;
        out->VirtualAddress = (PUCHAR)address + viewOffset;
        information = sizeof(*out);
        status = NO_ERROR;
        ViogpuLog(("share video memory: mapped at %p\n", address));
        break;
    }

    case IOCTL_VIDEO_UNSHARE_VIDEO_MEMORY: {
        PVIDEO_SHARE_MEMORY in = RequestPacket->InputBuffer;

        if (RequestPacket->InputBufferLength < sizeof(*in)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }
        if (ext->FrameBufferMdl == NULL || in->ProcessHandle != VIOGPU_CURRENT_PROCESS ||
            in->RequestedVirtualAddress == NULL) {
            status = ERROR_INVALID_PARAMETER;
            break;
        }
        /* The display driver hands back the base address it was given. */
        MmUnmapLockedPages(in->RequestedVirtualAddress, ext->FrameBufferMdl);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIDEO_RESET_DEVICE:
        ViogpuLog(("reset device\n"));
        ViogpuResetDeviceLocked(ext);
        status = NO_ERROR;
        break;

    default:
        ViogpuLog(("unhandled ioctl %08x\n", RequestPacket->IoControlCode));
        break;
    }

    RequestPacket->StatusBlock->Status = status;
    RequestPacket->StatusBlock->Information = information;
    return TRUE;
}

ULONG
DriverEntry(
    PVOID Context1,
    PVOID Context2
    )
{
    VIDEO_HW_INITIALIZATION_DATA initData;

    VideoPortZeroMemory(&initData, sizeof(initData));
    initData.HwInitDataSize = sizeof(initData);
    initData.AdapterInterfaceType = PCIBus;
    initData.HwFindAdapter = ViogpuFindAdapter;
    initData.HwInitialize = ViogpuInitialize;
    initData.HwStartIO = ViogpuStartIO;
    initData.HwInterrupt = ViogpuInterrupt;
    initData.HwResetHw = ViogpuResetHw;
    initData.HwGetPowerState = ViogpuGetPowerState;
    initData.HwSetPowerState = ViogpuSetPowerState;
    initData.HwGetVideoChildDescriptor = ViogpuGetVideoChildDescriptor;
    initData.HwDeviceExtensionSize = sizeof(VIOGPU_DEVICE_EXTENSION);

    return VideoPortInitialize(Context1, Context2, &initData, NULL);
}
