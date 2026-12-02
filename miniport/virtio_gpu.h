/*
 * Virtio PCI transport, split-ring and virtio-gpu wire definitions.
 *
 * Written from the virtio 1.2 specification (sections 2.7, 4.1 and 5.7).
 * Field layouts match Linux's include/uapi/linux/virtio_gpu.h; the size
 * assertions below guard against packing mistakes.
 */

#ifndef VIRTIO_GPU_H
#define VIRTIO_GPU_H

#ifndef C_ASSERT
#define C_ASSERT(e) typedef char __C_ASSERT__[(e) ? 1 : -1]
#endif

/* ---- PCI ---------------------------------------------------------------- */

#define VIRTIO_PCI_VENDOR_ID            0x1AF4
#define VIRTIO_PCI_DEVICE_ID_GPU        0x1050

#define PCI_CFG_STATUS                  0x06
#define PCI_CFG_BAR0                    0x10
#define PCI_CFG_CAP_PTR                 0x34
#define PCI_STATUS_CAP_LIST             0x10
#define PCI_CAP_ID_VENDOR               0x09

#define VIRTIO_PCI_CAP_COMMON_CFG       1
#define VIRTIO_PCI_CAP_NOTIFY_CFG       2
#define VIRTIO_PCI_CAP_ISR_CFG          3
#define VIRTIO_PCI_CAP_DEVICE_CFG       4

typedef struct _VIRTIO_PCI_CAP {
    UCHAR CapVndr;
    UCHAR CapNext;
    UCHAR CapLen;
    UCHAR CfgType;
    UCHAR Bar;
    UCHAR Id;
    UCHAR Padding[2];
    ULONG Offset;
    ULONG Length;
    ULONG NotifyOffMultiplier;      /* VIRTIO_PCI_CAP_NOTIFY_CFG only */
} VIRTIO_PCI_CAP;
C_ASSERT(sizeof(VIRTIO_PCI_CAP) == 20);

/* Common configuration structure, byte offsets. */
#define VIRTIO_COMMON_DFSELECT          0x00
#define VIRTIO_COMMON_DF                0x04
#define VIRTIO_COMMON_GFSELECT          0x08
#define VIRTIO_COMMON_GF                0x0C
#define VIRTIO_COMMON_MSIX              0x10
#define VIRTIO_COMMON_NUMQ              0x12
#define VIRTIO_COMMON_STATUS            0x14
#define VIRTIO_COMMON_CFGGEN            0x15
#define VIRTIO_COMMON_Q_SELECT          0x16
#define VIRTIO_COMMON_Q_SIZE            0x18
#define VIRTIO_COMMON_Q_MSIX            0x1A
#define VIRTIO_COMMON_Q_ENABLE          0x1C
#define VIRTIO_COMMON_Q_NOFF            0x1E
#define VIRTIO_COMMON_Q_DESC            0x20
#define VIRTIO_COMMON_Q_AVAIL           0x28
#define VIRTIO_COMMON_Q_USED            0x30
#define VIRTIO_COMMON_MIN_LENGTH        0x38

#define VIRTIO_STATUS_ACKNOWLEDGE       0x01
#define VIRTIO_STATUS_DRIVER            0x02
#define VIRTIO_STATUS_DRIVER_OK         0x04
#define VIRTIO_STATUS_FEATURES_OK       0x08
#define VIRTIO_STATUS_FAILED            0x80

#define VIRTIO_ISR_QUEUE                0x01
#define VIRTIO_ISR_CONFIG               0x02

/* Feature bits, split into the two 32-bit selector words. */
#define VIRTIO_GPU_F_EDID_LO            (1u << 1)   /* bit 1  */
#define VIRTIO_F_VERSION_1_HI           (1u << 0)   /* bit 32 */

/* ---- Split virtqueue ---------------------------------------------------- */

#define VRING_DESC_F_NEXT               1
#define VRING_DESC_F_WRITE              2
#define VRING_AVAIL_F_NO_INTERRUPT      1

typedef struct _VRING_DESC {
    ULONGLONG Addr;
    ULONG Len;
    USHORT Flags;
    USHORT Next;
} VRING_DESC;
C_ASSERT(sizeof(VRING_DESC) == 16);

typedef struct _VRING_AVAIL {
    USHORT Flags;
    USHORT Idx;
    USHORT Ring[1];
} VRING_AVAIL;

typedef struct _VRING_USED_ELEM {
    ULONG Id;
    ULONG Len;
} VRING_USED_ELEM;

typedef struct _VRING_USED {
    USHORT Flags;
    USHORT Idx;
    VRING_USED_ELEM Ring[1];
} VRING_USED;

/* ---- virtio-gpu --------------------------------------------------------- */

#define VIRTIO_GPU_QUEUE_CONTROL        0
#define VIRTIO_GPU_QUEUE_CURSOR         1

/* Device configuration structure, byte offsets. */
#define VIRTIO_GPU_CFG_EVENTS_READ      0x00
#define VIRTIO_GPU_CFG_EVENTS_CLEAR     0x04
#define VIRTIO_GPU_CFG_NUM_SCANOUTS     0x08
#define VIRTIO_GPU_CFG_NUM_CAPSETS      0x0C
#define VIRTIO_GPU_EVENT_DISPLAY        (1u << 0)

#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO         0x0100
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D       0x0101
#define VIRTIO_GPU_CMD_RESOURCE_UNREF           0x0102
#define VIRTIO_GPU_CMD_SET_SCANOUT              0x0103
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH           0x0104
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D      0x0105
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING  0x0106
#define VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING  0x0107
#define VIRTIO_GPU_CMD_GET_EDID                 0x010A
#define VIRTIO_GPU_CMD_UPDATE_CURSOR            0x0300
#define VIRTIO_GPU_CMD_MOVE_CURSOR              0x0301

#define VIRTIO_GPU_RESP_OK_NODATA               0x1100
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO         0x1101
#define VIRTIO_GPU_RESP_OK_EDID                 0x1104

#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM        1
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM        2

#define VIRTIO_GPU_MAX_SCANOUTS                 16

typedef struct _VIRTIO_GPU_CTRL_HDR {
    ULONG Type;
    ULONG Flags;
    ULONGLONG FenceId;
    ULONG CtxId;
    UCHAR RingIdx;
    UCHAR Padding[3];
} VIRTIO_GPU_CTRL_HDR;
C_ASSERT(sizeof(VIRTIO_GPU_CTRL_HDR) == 24);

typedef struct _VIRTIO_GPU_RECT {
    ULONG X;
    ULONG Y;
    ULONG Width;
    ULONG Height;
} VIRTIO_GPU_RECT;

typedef struct _VIRTIO_GPU_RESOURCE_CREATE_2D {
    VIRTIO_GPU_CTRL_HDR Hdr;
    ULONG ResourceId;
    ULONG Format;
    ULONG Width;
    ULONG Height;
} VIRTIO_GPU_RESOURCE_CREATE_2D;
C_ASSERT(sizeof(VIRTIO_GPU_RESOURCE_CREATE_2D) == 40);

/* RESOURCE_UNREF and RESOURCE_DETACH_BACKING share this body. */
typedef struct _VIRTIO_GPU_RESOURCE_ID_CMD {
    VIRTIO_GPU_CTRL_HDR Hdr;
    ULONG ResourceId;
    ULONG Padding;
} VIRTIO_GPU_RESOURCE_ID_CMD;
C_ASSERT(sizeof(VIRTIO_GPU_RESOURCE_ID_CMD) == 32);

typedef struct _VIRTIO_GPU_SET_SCANOUT {
    VIRTIO_GPU_CTRL_HDR Hdr;
    VIRTIO_GPU_RECT Rect;
    ULONG ScanoutId;
    ULONG ResourceId;
} VIRTIO_GPU_SET_SCANOUT;
C_ASSERT(sizeof(VIRTIO_GPU_SET_SCANOUT) == 48);

typedef struct _VIRTIO_GPU_RESOURCE_FLUSH {
    VIRTIO_GPU_CTRL_HDR Hdr;
    VIRTIO_GPU_RECT Rect;
    ULONG ResourceId;
    ULONG Padding;
} VIRTIO_GPU_RESOURCE_FLUSH;
C_ASSERT(sizeof(VIRTIO_GPU_RESOURCE_FLUSH) == 48);

typedef struct _VIRTIO_GPU_TRANSFER_TO_HOST_2D {
    VIRTIO_GPU_CTRL_HDR Hdr;
    VIRTIO_GPU_RECT Rect;
    ULONGLONG Offset;
    ULONG ResourceId;
    ULONG Padding;
} VIRTIO_GPU_TRANSFER_TO_HOST_2D;
C_ASSERT(sizeof(VIRTIO_GPU_TRANSFER_TO_HOST_2D) == 56);

typedef struct _VIRTIO_GPU_MEM_ENTRY {
    ULONGLONG Addr;
    ULONG Length;
    ULONG Padding;
} VIRTIO_GPU_MEM_ENTRY;

C_ASSERT(sizeof(VIRTIO_GPU_MEM_ENTRY) == 16);

/* Followed by NrEntries VIRTIO_GPU_MEM_ENTRY structures. */
typedef struct _VIRTIO_GPU_RESOURCE_ATTACH_BACKING {
    VIRTIO_GPU_CTRL_HDR Hdr;
    ULONG ResourceId;
    ULONG NrEntries;
} VIRTIO_GPU_RESOURCE_ATTACH_BACKING;
C_ASSERT(sizeof(VIRTIO_GPU_RESOURCE_ATTACH_BACKING) == 32);

typedef struct _VIRTIO_GPU_DISPLAY_ONE {
    VIRTIO_GPU_RECT Rect;
    ULONG Enabled;
    ULONG Flags;
} VIRTIO_GPU_DISPLAY_ONE;

typedef struct _VIRTIO_GPU_RESP_DISPLAY_INFO {
    VIRTIO_GPU_CTRL_HDR Hdr;
    VIRTIO_GPU_DISPLAY_ONE Modes[VIRTIO_GPU_MAX_SCANOUTS];
} VIRTIO_GPU_RESP_DISPLAY_INFO;
C_ASSERT(sizeof(VIRTIO_GPU_RESP_DISPLAY_INFO) == 408);

typedef struct _VIRTIO_GPU_GET_EDID {
    VIRTIO_GPU_CTRL_HDR Hdr;
    ULONG Scanout;
    ULONG Padding;
} VIRTIO_GPU_GET_EDID;
C_ASSERT(sizeof(VIRTIO_GPU_GET_EDID) == 32);

typedef struct _VIRTIO_GPU_RESP_EDID {
    VIRTIO_GPU_CTRL_HDR Hdr;
    ULONG Size;
    ULONG Padding;
    UCHAR Edid[1024];
} VIRTIO_GPU_RESP_EDID;
C_ASSERT(sizeof(VIRTIO_GPU_RESP_EDID) == 1056);

typedef struct _VIRTIO_GPU_CURSOR_POS {
    ULONG ScanoutId;
    ULONG X;
    ULONG Y;
    ULONG Padding;
} VIRTIO_GPU_CURSOR_POS;

/* UPDATE_CURSOR and MOVE_CURSOR share this body. */
typedef struct _VIRTIO_GPU_UPDATE_CURSOR {
    VIRTIO_GPU_CTRL_HDR Hdr;
    VIRTIO_GPU_CURSOR_POS Pos;
    ULONG ResourceId;
    ULONG HotX;
    ULONG HotY;
    ULONG Padding;
} VIRTIO_GPU_UPDATE_CURSOR;
C_ASSERT(sizeof(VIRTIO_GPU_UPDATE_CURSOR) == 56);

#endif /* VIRTIO_GPU_H */
