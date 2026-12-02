# virtio-gpu XPDM driver for Windows XP: design

2026-12-01 · Status: draft for review

## 1. Summary

A two-part XPDM driver (video miniport plus GDI display driver) that drives QEMU's `virtio-vga` device from a 32-bit Windows XP guest. The guest renders with GDI's own software routines into a RAM framebuffer; the driver tracks dirty rectangles and pushes them to the host, and uses the device's cursor queue for a hardware pointer.

**In scope:** one scanout, 32bpp, arbitrary resolutions, hardware cursor, host-driven resize, a no-acceleration DirectDraw stub.

**Out of scope:** 3D (virgl), 8/16bpp modes, multi-monitor, XP x64, blob resources.

Wire-format numbers below are from memory of the virtio 1.2 spec (section 5.7) and Linux's `include/uapi/linux/virtio_gpu.h`. Copy the constants and structs from that header (it is BSD-licensed) instead of retyping them from this document. Items marked **Verify** are behaviours I have not confirmed against QEMU source or a running guest.

## 2. Components

| Component | Binary | Runs in | Responsibilities |
|---|---|---|---|
| Miniport | `viogpu.sys` (on `videoprt.sys`) | Kernel, system space | PCI and virtio transport, virtqueues, interrupts, mode list, framebuffer allocation, command submission |
| Display driver | `viogpud.dll` | Kernel, win32k session space | GDI surface, drawing hooks, dirty-rectangle accumulation, pointer shape conversion |
| Resize helper | `viogpusvc.exe` | User mode | Calls `ChangeDisplaySettingsEx` when the host window size changes |

The display driver talks to the miniport only through `EngDeviceIoControl`.

## 3. Device and transport

- **Device:** `-device virtio-vga` (PCI `1AF4:1050`). It is VGA-compatible, so text-mode setup and bugcheck screens work before and after the driver is loaded. `virtio-gpu-pci` has no VGA fallback.
- **Transport:** virtio 1.0 "modern" PCI only; virtio-gpu has no legacy interface. Walk the PCI capability list for vendor capabilities (cap ID `0x09`) and record BAR, offset and length for each `cfg_type`:

| `cfg_type` | Structure | Used for |
|---|---|---|
| 1 | Common config | Status, features, queue setup |
| 2 | Notify config | Queue kicks (`queue_notify_off × notify_off_multiplier`) |
| 3 | ISR status | INTx cause; reading clears it |
| 4 | Device config | `events_read`, `events_clear`, `num_scanouts`, `num_capsets` |

- **Interrupts:** INTx only (XP has no MSI-X). The line may be shared: `HwInterrupt` reads ISR status, returns `FALSE` if it is zero, otherwise queues a DPC. Bit 0 means a queue has used buffers; bit 1 means a config change.
- **Virtqueues:** split rings only. Queue 0 is `controlq`, queue 1 is `cursorq`.
- **Features to accept:** `VIRTIO_F_VERSION_1` (bit 32) and `VIRTIO_GPU_F_EDID` (bit 1). Do not accept `VIRTIO_GPU_F_VIRGL`, indirect descriptors or event-index; none are needed and each adds code.
- **Reusable code:** the `VirtIO` library in older `kvm-guest-drivers-windows` trees implements the modern transport behind an OS-callback table. It needs a shim over videoprt (`VideoPortGetBusData`, `VideoPortGetAccessRanges`, `VideoPortGetDeviceBase`, spin locks, contiguous allocation).

## 4. Wire format

Every control and cursor command starts with a 24-byte header, and every response starts with the same header.

```c
struct virtio_gpu_ctrl_hdr {
    le32 type;
    le32 flags;      /* VIRTIO_GPU_FLAG_FENCE = 1; not used here */
    le64 fence_id;
    le32 ctx_id;     /* 0 for 2D */
    u8   ring_idx;
    u8   padding[3];
};
struct virtio_gpu_rect { le32 x, y, width, height; };
```

| Command | Type | Body after header | Response |
|---|---|---|---|
| `GET_DISPLAY_INFO` | `0x0100` | none | `OK_DISPLAY_INFO` `0x1101`: 16 × { rect, enabled, flags } |
| `RESOURCE_CREATE_2D` | `0x0101` | resource_id, format, width, height | `OK_NODATA` `0x1100` |
| `RESOURCE_UNREF` | `0x0102` | resource_id, padding | `OK_NODATA` |
| `SET_SCANOUT` | `0x0103` | rect, scanout_id, resource_id | `OK_NODATA` |
| `RESOURCE_FLUSH` | `0x0104` | rect, resource_id, padding | `OK_NODATA` |
| `TRANSFER_TO_HOST_2D` | `0x0105` | rect, le64 offset, resource_id, padding | `OK_NODATA` |
| `RESOURCE_ATTACH_BACKING` | `0x0106` | resource_id, nr_entries, then entries { le64 addr, le32 length, le32 padding } | `OK_NODATA` |
| `RESOURCE_DETACH_BACKING` | `0x0107` | resource_id, padding | `OK_NODATA` |
| `GET_EDID` | `0x010A` | scanout, padding | `OK_EDID` `0x1104`: size, padding, 1024 bytes |
| `UPDATE_CURSOR` (cursorq) | `0x0300` | pos { scanout_id, x, y, padding }, resource_id, hot_x, hot_y, padding | `OK_NODATA` |
| `MOVE_CURSOR` (cursorq) | `0x0301` | same struct as `UPDATE_CURSOR` | `OK_NODATA` |

Errors are `0x1200`–`0x1205` (unspecified, out of memory, invalid scanout, invalid resource, invalid context, invalid parameter).

**Formats:** the XP 32bpp desktop is B, G, R, X in memory order, which is `VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM` (2). The cursor uses `B8G8R8A8_UNORM` (1).

**Resource IDs:** chosen by the guest, nonzero. Use 1 for the framebuffer and 2 for the cursor.

**Descriptor layout:** one device-readable descriptor for the request (two for `ATTACH_BACKING` if the entry array is separate), then one device-writable descriptor for the response. The descriptor head index maps back to the request, so fences are unnecessary.

## 5. Command sequences

### 5.1 Device bring-up (`HwFindAdapter` / `HwInitialize`)

1. Map the BARs named by the virtio capabilities.
2. Write status `0` (reset), then `ACKNOWLEDGE` (1), then `DRIVER` (2).
3. Read device features (select 0 and 1); write the accepted subset (section 3).
4. Set `FEATURES_OK` (8); read status back and fail if the bit did not stick.
5. For queues 0 and 1: select, read size, allocate ring memory, write descriptor, driver and device area addresses, set enable.
6. Set `DRIVER_OK` (4).
7. `GET_DISPLAY_INFO`; if EDID was negotiated, `GET_EDID` for scanout 0.
8. Build the mode list: the host's preferred size first, then a fixed table of common sizes, all 32bpp.
9. Allocate the framebuffer once, sized for the largest mode offered (section 7).

### 5.2 Mode set (`IOCTL_VIDEO_SET_CURRENT_MODE`)

If a framebuffer resource already exists, tear it down first:

1. `SET_SCANOUT` (scanout 0, resource_id 0) to disable the scanout.
2. `RESOURCE_DETACH_BACKING` (1).
3. `RESOURCE_UNREF` (1).

Then create the new one:

4. `RESOURCE_CREATE_2D` (id 1, format 2, width, height).
5. `RESOURCE_ATTACH_BACKING` (id 1, entries describing the framebuffer pages).
6. `SET_SCANOUT` (rect 0,0,w,h; scanout 0; resource 1). On `virtio-vga` this is the point where the host leaves VGA mode.
7. `TRANSFER_TO_HOST_2D` and `RESOURCE_FLUSH` for the full rectangle.

These run synchronously: submit, kick, and poll the used ring with short stalls. Mode sets are rare, and `HwStartIO` is serialized by videoprt.

### 5.3 Frame flush (steady state)

For a dirty rectangle `r` in a framebuffer with `stride = width × 4`:

1. `TRANSFER_TO_HOST_2D` with rect `r`, `offset = r.y × stride + r.x × 4`, resource 1.
2. `RESOURCE_FLUSH` with rect `r`, resource 1.

Both go on `controlq` in that order with one kick. They are asynchronous; completion is handled in the DPC. Policy is in section 8.

### 5.4 Cursor shape (`DrvSetPointerShape`)

One-time setup on `controlq`: `RESOURCE_CREATE_2D` (id 2, format 1, 64×64), then `RESOURCE_ATTACH_BACKING` to a 16 KB buffer.

Per shape change:

1. Convert the shape into the 64×64 BGRA buffer (section 9).
2. `TRANSFER_TO_HOST_2D` (full 64×64, resource 2) on `controlq`.
3. After that transfer's response arrives, `UPDATE_CURSOR` on `cursorq` with resource 2, the hot spot and the current position.

The two queues are not ordered relative to each other, so step 3 must wait for step 2 to complete. The host takes a snapshot of the pixels at `UPDATE_CURSOR`, so reusing resource 2 for every shape is fine. **Verify** in QEMU's `update_cursor` path.

### 5.5 Cursor move and hide (`DrvMovePointer`)

- Move: `MOVE_CURSOR` on `cursorq` with resource 2 and the new position. If a move is already in flight, keep only the latest position and send it on completion.
- Hide (`x == -1`): `UPDATE_CURSOR` with resource_id 0.

With `-device usb-tablet` the host pointer is absolute and the host draws the shape at its own position, so move latency is not guest-visible. Send the moves anyway for relative-mouse configurations.

### 5.6 Host resize

1. Config interrupt (ISR bit 1). In the DPC, read `events_read`.
2. If `VIRTIO_GPU_EVENT_DISPLAY` (bit 0) is set, write that bit to `events_clear`.
3. `GET_DISPLAY_INFO`; store the new preferred size and add it to the mode list.
4. Signal the helper, which polls a private `DrvEscape` code (or waits on an event) and calls `ChangeDisplaySettingsEx`. That arrives back as sequence 5.2.

### 5.7 Reset, text mode and power

- **`HwResetHw` (bugcheck, shutdown) and `IOCTL_VIDEO_RESET_DEVICE` (full-screen text):** write status `0`. A virtio reset should return `virtio-vga` to VGA mode. **Verify.** No allocation, no waiting, no interrupts in `HwResetHw`.
- **`DrvAssertMode(TRUE)` after a reset:** replay 5.1 steps 2–6, then 5.2, then the cursor setup and last shape.
- **`HwSetPowerState`:** treat D1–D3 as a reset; on D0 replay the same sequence.

## 6. Miniport interface

### 6.1 Callbacks

`HwFindAdapter`, `HwInitialize`, `HwStartIO`, `HwInterrupt`, `HwResetHw`, `HwSetPowerState`, `HwGetPowerState`, `HwGetVideoChildDescriptor` (one monitor child, returning the EDID from `GET_EDID` when available).

### 6.2 Standard IOCTLs

| IOCTL | Action |
|---|---|
| `IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES`, `IOCTL_VIDEO_QUERY_AVAIL_MODES` | Return the mode list from 5.1 |
| `IOCTL_VIDEO_SET_CURRENT_MODE` | Sequence 5.2 |
| `IOCTL_VIDEO_QUERY_CURRENT_MODE` | Current `VIDEO_MODE_INFORMATION` |
| `IOCTL_VIDEO_MAP_VIDEO_MEMORY`, `IOCTL_VIDEO_UNMAP_VIDEO_MEMORY` | Return the framebuffer's kernel address (section 7) |
| `IOCTL_VIDEO_RESET_DEVICE` | Sequence 5.7 |
| `IOCTL_VIDEO_SHARE_VIDEO_MEMORY`, `IOCTL_VIDEO_UNSHARE_VIDEO_MEMORY` | User-mode mapping for DirectDraw (stage 5) |

### 6.3 Private IOCTLs

Defined with `CTL_CODE(FILE_DEVICE_VIDEO, 0x800 + n, METHOD_BUFFERED, FILE_ANY_ACCESS)`.

| IOCTL | Input | Action |
|---|---|---|
| `IOCTL_VIOGPU_FLUSH` | `RECTL` | Sequence 5.3, subject to the policy in section 8 |
| `IOCTL_VIOGPU_SET_CURSOR` | hot spot, position, visible flag; pixels already in the shared cursor buffer | Sequence 5.4 |
| `IOCTL_VIOGPU_MOVE_CURSOR` | position, visible flag | Sequence 5.5 |
| `IOCTL_VIOGPU_GET_CURSOR_BUFFER` | none | Returns the kernel address of the 64×64 buffer |
| `IOCTL_VIOGPU_GET_PREFERRED_MODE` | none | Returns the size from the last `GET_DISPLAY_INFO` and a change counter |

## 7. Framebuffer memory

**Proposal:** the miniport allocates the framebuffer once at start, as contiguous nonpaged memory sized for the largest mode (1920×1200×4 is about 9.2 MB). Nonpaged system-space memory is valid in every process and session context, so the display driver can use the kernel virtual address directly, and `ATTACH_BACKING` needs a single entry.

- If a contiguous allocation fails, fall back to nonpaged pool and build the entry list page by page, merging adjacent physical pages. QEMU caps `nr_entries` at 16384. The entry array itself must then be described by physically contiguous descriptors.
- Changing mode re-creates the host resource (5.2) but reuses the same memory.
- DirectDraw needs the framebuffer mapped into the calling process. That requires an MDL and a user-mode mapping, which videoprt does not offer for RAM; the miniport will have to import from `ntoskrnl.exe` directly.

**Verify:** that win32k accepts a surface whose bits live in system space outside session space (the QXL and VirtualBox XPDM drivers are the references to check).

## 8. Flush policy

Goals: the first update after idle goes out immediately; bursts are coalesced; the last update is never stranded.

State in the miniport: `pending` (rectangle, possibly empty) and `inFlight` (boolean).

1. The display driver accumulates a bounding rectangle in its `PDEV` during each hooked call.
2. At the end of every hooked call it sends that rectangle with `IOCTL_VIOGPU_FLUSH` and clears it. The display driver does no throttling and keeps nothing between calls.
3. In the miniport, a flush request is merged into `pending`. If `inFlight` is false, the miniport submits `pending` as sequence 5.3 and sets `inFlight`.
4. The completion DPC clears `inFlight` and, if `pending` is non-empty, submits it.

Steps 3 and 4 run under one spin lock, using preallocated request and response buffers. Nothing in this path allocates or waits. The host round trip is the rate limit: at most one flush pair is outstanding, and everything drawn meanwhile goes out as one merged rectangle when it completes.

**Rejected: display-side throttle plus GDI's sync timer.** An earlier version of this section had the display driver hold back rectangles drawn within 8 ms of its last flush and rely on `DrvSynchronizeSurface` with `DSS_TIMER_EVENT` (`GCAPS2_SYNCTIMER`) to send them. Measured in the XP SP3 test guest under QEMU TCG, that timer fired 64 times in 4,781 ms, about 75 ms apart, so a held-back rectangle could wait that long. Two details from that experiment, in case the sync path is ever wanted again: GDI only calls `DrvSynchronizeSurface` if `HOOK_SYNCHRONIZE` is among the surface's hook flags, and it also calls it with `fl` 0 before touching the surface directly.

**Not yet observed:** the merge in step 3 under real load. In keystroke-driven tests the host answered every flush before the next request arrived, so requests and submissions were equal.

## 9. Display driver

### 9.1 Driver entry points

| Function | Notes |
|---|---|
| `DrvEnableDriver`, `DrvDisableDriver` | Returns the function table |
| `DrvEnablePDEV`, `DrvCompletePDEV`, `DrvDisablePDEV` | Fills `GDIINFO` and `DEVINFO`: `BMF_32BPP`, `GCAPS2_ALPHACURSOR` |
| `DrvGetModes` | From the miniport's mode list |
| `DrvEnableSurface`, `DrvDisableSurface` | Sets the mode, obtains the framebuffer address, creates and associates the surface (9.2) |
| `DrvAssertMode` | `FALSE`: reset device. `TRUE`: replay mode and cursor |
| `DrvResetPDEV` | Carries cursor state across a mode change |
| `DrvSetPointerShape`, `DrvMovePointer` | Section 9.4 |
| `DrvEscape` | Private codes for the resize helper |
| `DrvGetDirectDrawInfo`, `DrvEnableDirectDraw`, `DrvDisableDirectDraw` | Stage 5 |

`DrvSetPalette` and `DrvDitherColor` are not needed at 32bpp.

### 9.2 Surface

Create a device-managed surface with `EngCreateDeviceSurface`, then call `EngModifySurface` with the framebuffer's `pvScan0` and `lDelta` and the hook flags below. GDI can then draw on the surface directly, and each hook can pass the same `SURFOBJ` straight to the matching `Eng*` call. The older alternative, used by some drivers, is a device surface plus a separate locked engine bitmap over the same bits. **Verify** the exact pattern against the WDK 7.1 samples.

### 9.3 Drawing hooks

Every hook does the same three things: check that the destination is the primary surface, call the `Eng*` counterpart, and on success send the bounds (clipped to the screen) to the miniport as in section 8.

| Hook flag | Entry point | Punt to | Bounds source |
|---|---|---|---|
| `HOOK_BITBLT` | `DrvBitBlt` | `EngBitBlt` | `prclTrg` |
| `HOOK_COPYBITS` | `DrvCopyBits` | `EngCopyBits` | `prclDest` |
| `HOOK_STRETCHBLT` | `DrvStretchBlt` | `EngStretchBlt` | `prclDest`, normalized |
| `HOOK_STRETCHBLTROP` | `DrvStretchBltROP` | `EngStretchBltROP` | `prclDest`, normalized |
| `HOOK_PLGBLT` | `DrvPlgBlt` | `EngPlgBlt` | Clip bounds |
| `HOOK_TEXTOUT` | `DrvTextOut` | `EngTextOut` | Union of `pstro->rclBkGround`, `prclOpaque` and `prclExtra` |
| `HOOK_PAINT` | `DrvPaint` | `EngPaint` | `pco->rclBounds` |
| `HOOK_LINETO` | `DrvLineTo` | `EngLineTo` | `prclBounds` |
| `HOOK_STROKEPATH` | `DrvStrokePath` | `EngStrokePath` | Clip bounds |
| `HOOK_FILLPATH` | `DrvFillPath` | `EngFillPath` | Clip bounds |
| `HOOK_STROKEANDFILLPATH` | `DrvStrokeAndFillPath` | `EngStrokeAndFillPath` | Clip bounds |
| `HOOK_ALPHABLEND` | `DrvAlphaBlend` | `EngAlphaBlend` | `prclDest` |
| `HOOK_TRANSPARENTBLT` | `DrvTransparentBlt` | `EngTransparentBlt` | `prclDst` |
| `HOOK_GRADIENTFILL` | `DrvGradientFill` | `EngGradientFill` | `prclExtents` |

Rules for bounds:

- **Destination check:** `DrvCopyBits` and the blits are also called with the screen as the source only. Those calls must not dirty anything.
- **Clip bounds:** use `pco->rclBounds` when `pco` is non-null and `iDComplexity` is not `DC_TRIVIAL`; otherwise fall back to the whole screen. This is deliberately loose for the path calls; tighten with `PATHOBJ_vGetBounds` plus pen width later if profiling shows it matters.
- **Intersect** every rectangle with `pco->rclBounds` when a clip is present.
- **Normalize:** the stretch calls can pass rectangles with `left > right` or `top > bottom`.

### 9.4 Pointer

`DrvSetPointerShape` either accepts the shape for the hardware cursor (`SPS_ACCEPT_NOEXCLUDE`) or returns `SPS_DECLINE`, in which case GDI draws a software cursor through the hooks above.

| Input | Handling |
|---|---|
| Larger than 64×64 | Decline |
| `SPS_ALPHA` (32bpp with alpha) | Copy into the BGRA buffer. **Verify** whether the host expects premultiplied alpha |
| Colour (`psoColor` plus AND mask) | Translate through `pxlo` to 32bpp; alpha 0 where the AND bit is 1, else 255 |
| Monochrome (`psoMask` only, AND rows then XOR rows) | AND 0, XOR 0: opaque black. AND 0, XOR 1: opaque white. AND 1, XOR 0: transparent |
| Monochrome with any AND 1, XOR 1 pixel (invert) | Not expressible in ARGB. First version: decline. Later: approximate with a black pixel and white outline so the I-beam stays on the hardware path |

Clear the unused part of the 64×64 buffer to transparent on every shape change.

`GCAPS_ASYNCMOVE` lets GDI call `DrvMovePointer` without waiting for drawing to finish. It is worth enabling once the move path is known to touch only the cursor queue and its own lock.

## 10. Locking and context

| Path | Context | Rule |
|---|---|---|
| `HwStartIO` | Passive, serialized by videoprt | May poll for completion on mode-set commands only |
| `HwInterrupt` | Device IRQL | Read ISR status, queue DPC, nothing else |
| DPC | Dispatch | Drain used rings, complete requests, submit `pending` flush and latest cursor move |
| `HwResetHw` | Any, possibly bugcheck | Single register write |

One spin lock per virtqueue. `controlq` carries at most one flush pair, one cursor transfer and one synchronous command at a time, so a small fixed pool of request buffers is enough.

## 11. Open questions

1. ~~`GCAPS2_SYNCTIMER` period on XP SP3 (section 8).~~ Answered: about 75 ms in the test guest, so the sync timer is not used.
2. Whether a system-space framebuffer is acceptable to win32k, and the correct surface-creation pattern (sections 7 and 9.2).
3. Whether a virtio reset reliably returns `virtio-vga` to VGA mode, including for full-screen DOS sessions (section 5.7).
4. Cursor alpha premultiplication and whether `UPDATE_CURSOR` snapshots the resource (sections 5.4 and 9.4).
5. BAR layout of `virtio-vga` and whether any videoprt access-range claim conflicts with the VGA resources that `vga.sys` or `vgapnp.sys` already hold.
6. Which older `kvm-guest-drivers-windows` tag has the modern-transport `VirtIO` library still building with WDK 7.1.

## 12. References

- Virtio 1.2 specification, section 4.1 (PCI transport) and section 5.7 (GPU device).
- Linux `include/uapi/linux/virtio_gpu.h` for constants and structs; `drivers/gpu/drm/virtio/` for a working guest.
- QEMU `hw/display/virtio-gpu.c` and `hw/display/virtio-vga.c` for host behaviour.
- WDK 7.1.0 display samples (`framebuf`, `mirror`) and the XPDM reference pages for the `Drv*` and `Eng*` calls.
- Open-source XPDM drivers with the same structure: the SPICE QXL driver and VirtualBox's `VBoxDisp` and miniport.
