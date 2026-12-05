# virtio-gpu XPDM driver for Windows XP: design

2026-12-02 · Status: sections 1 to 12 implemented, with the gaps section 1.1 lists and the open items in 12.10

## 1. Summary

A two-part XPDM driver (video miniport plus GDI display driver) that drives QEMU's `virtio-vga` device from a 32-bit Windows XP guest. The guest renders with GDI's own software routines into a RAM framebuffer; the driver tracks dirty rectangles and pushes them to the host, and uses the device's cursor queue for a hardware pointer.

**In scope:** one scanout, 32bpp, arbitrary resolutions, hardware cursor, host-driven resize, DirectDraw with an off-screen heap, guest-side blits, YUV surfaces, an overlay, page flipping and faked vertical-blank timing (sections 9.5 and 12).

**Planned:** nothing beyond the open items in 12.10, which need real applications or, for flip timing, a slower host.

**Out of scope:** 3D (virgl), 8/16bpp modes, multi-monitor, XP x64, blob resources.

Wire-format numbers below are from memory of the virtio 1.2 spec (section 5.7) and Linux's `include/uapi/linux/virtio_gpu.h`. The implementation's `miniport/virtio_gpu.h` was written from this document, not copied from that header; its struct sizes are asserted at compile time and the commands it uses are accepted by QEMU 11.1. Items marked **Verify** are behaviours not yet confirmed against QEMU source or a running guest.

### 1.1 Implementation status

Tested in an XP SP3 guest under QEMU 11.1 (TCG) and, for the measurements in sections 5.5, 8, 12.11 and 12.12, the same guest under hardware virtualization (WHPX), driven headless by keystrokes and absolute mouse events, with QEMU's `virtio_gpu_update_cursor` trace and a port-0xE9 debug log as evidence.

| Area | State |
|---|---|
| Transport, bring-up, mode list, mode set (sections 3, 5.1, 5.2) | Working |
| Drawing hooks and flush (sections 5.3, 8, 9.3) | Working. Flushes are batched once per clock tick (section 8); measured under TCG and WHPX, and it gains more under WHPX. Each hooked GDI call is slow next to QXL and std VGA ([BENCHMARKS.md](BENCHMARKS.md)) |
| Hardware cursor (sections 5.4, 5.5, 9.4) | Working as far as the host trace shows; on-screen appearance not checked. Plain moves skip the IOCTL (5.5): 21 µs a move under WHPX, from 557 µs |
| Reset and power (section 5.7) | Full-screen text and back works, as do the reset at shutdown, hibernate and resume, and the bugcheck screen. **Standby (S3) is refused by the driver**, because waking from it ends in a bugcheck |
| Mode change at run time | Not exercised |
| Host resize, `DrvEscape`, `viogpusvc.exe` (section 5.6) | Working: the guest follows an SDL window through standard and arbitrary sizes |
| DirectDraw and video-memory sharing (sections 7, 9.5) | Working windowed, including `dxdiag`'s windowed tests (run before the heap existed). `dxdiag`'s full-screen test cannot run: it needs 16-bit colour, which is out of scope |
| Off-screen heap, `DdBlt`, transfer source (12.3 to 12.5) | Working in `ddtest`, which checks the copy and colour-key results pixel by pixel. Not yet tried with real applications, a mode change, or a layered window over a blit |
| YUY2, UYVY and YV12 surfaces, converting blit (12.5) | Working in `ddtest yuv`, which checks 1:1, shrunk and stretched conversions pixel by pixel. Not yet tried with a real video player. YV12 to YV12 blits are refused by DirectDraw itself |
| SSE2 key and conversion routines (12.12) | Working in `ddtest simd`, which checks them against the scalar routines pixel by pixel. Off by default under QEMU's TCG, where they make the YUV conversion slower; on elsewhere. On a WHPX guest they convert 1.6 to 2.7× faster than the scalar routines |
| Overlay (12.6) | Working in `ddtest overlay`, which checks the composite region pixel by pixel after each change for YUY2, UYVY and YV12, and a host screenshot showed the video through the key. Not yet tried with a real video player, a mode change or a full-screen text switch while shown |
| Page flipping, overlay flipping chains, timing calls (12.7) | Working in `ddtest flip`, which checks after every flip of a primary chain in exclusive mode that the host reads the front buffer, and after every flip of a YUY2, UYVY or YV12 overlay chain the composite region pixel by pixel; a host screenshot showed a flipped-to back buffer. Not yet tried with a real full-screen game or player, or with Alt+Tab out of exclusive mode |
| `DrvResetPDEV` | Not needed; see section 9.1 |

## 2. Components

| Component | Binary | Runs in | Responsibilities |
|---|---|---|---|
| Miniport | `viogpu.sys` (on `videoprt.sys`) | Kernel, system space | PCI and virtio transport, virtqueues, interrupts, mode list, framebuffer allocation, command submission |
| Display driver | `viogpud.dll` | Kernel, win32k session space | GDI surface, drawing hooks, dirty-rectangle accumulation, pointer shape conversion |
| Resize helper | `viogpusvc.exe` | User mode, in the user's session (started from the `Run` key, not a service) | Calls `ChangeDisplaySettingsEx` when the host window size changes |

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

- **Interrupts:** INTx only (XP has no MSI-X). The line may be shared: `HwInterrupt` reads ISR status, returns `FALSE` if it is zero or has any bit set beyond the two defined ones, otherwise queues a DPC (once `HwInitialize` has run; see 5.1, step 10). The second test matters after standby: until the PCI driver restores the card's memory decoding the read returns `0xFF`, and treating that as a status claimed interrupts belonging to other devices on the line and crashed the guest. Bit 0 means a queue has used buffers; bit 1 means a config change.
- **Virtqueues:** split rings only. Queue 0 is `controlq`, queue 1 is `cursorq`.
- **Features to accept:** `VIRTIO_F_VERSION_1` (bit 32) and `VIRTIO_GPU_F_EDID` (bit 1). Do not accept `VIRTIO_GPU_F_VIRGL`, indirect descriptors or event-index; none are needed and each adds code.
- **Transport code:** written directly against videoprt (`VideoPortGetBusData`, `VideoPortGetAccessRanges`, `VideoPortGetDeviceBase`); the `VirtIO` library from `kvm-guest-drivers-windows` is not used. The one import outside videoprt is `MmGetPhysicalAddress` from `ntoskrnl.exe`, since videoprt has no call that returns a physical address for RAM.
- **Observed layout (QEMU 11.1):** BAR0 is the 8 MB VGA framebuffer, BAR2 (64-bit, 16 KB) holds all four virtio structures (common at `0x1000`, ISR at `0x1800`, device at `0x2000`, notify at `0x3000`), and BAR4 is 4 KB. Device features read `0x00000101:0x30000002`.
- **Queue size:** the driver shrinks each queue to at most 64 entries so that a ring fits in one page.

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

**Descriptor layout:** on `controlq`, one device-readable descriptor for the request (two for `ATTACH_BACKING`, whose entry array is separate), then one device-writable descriptor for the response. Descriptors are assigned statically per request type (synchronous command, each of four flush pairs, cursor transfer), so the head index in a used-ring entry says which request completed and fences are unnecessary.

On `cursorq` the driver sends a single device-readable descriptor with no response buffer, despite the response column above. **Confirmed** in QEMU's `virtio_gpu_handle_cursor`: it reads exactly 56 bytes (`sizeof(struct virtio_gpu_update_cursor)`) from the device-readable part, for `MOVE_CURSOR` as well as `UPDATE_CURSOR`, never touches a device-writable descriptor, and completes the element with a used length of 0. A shorter buffer is dropped without any error reaching the guest.

## 5. Command sequences

### 5.1 Device bring-up (`HwFindAdapter`)

All of this runs in `HwFindAdapter`: videoprt can ask for the monitor child and its EDID before the first open, which is when `HwInitialize` runs.

1. Map the BARs named by the virtio capabilities.
2. Write status `0` (reset), then `ACKNOWLEDGE` (1), then `DRIVER` (2).
3. Read device features (select 0 and 1); write the accepted subset (section 3).
4. Set `FEATURES_OK` (8); read status back and fail if the bit did not stick.
5. For queues 0 and 1: select, read size, allocate ring memory, write descriptor, driver and device area addresses, set enable.
6. Set `DRIVER_OK` (4).
7. `GET_DISPLAY_INFO`; if EDID was negotiated, `GET_EDID` for scanout 0.
8. Build the mode list: the host's preferred size first, then a fixed table of common sizes, all 32bpp.
9. Allocate the framebuffer once, sized for the largest mode offered (section 7). In the implementation this happens before step 2, together with the ring and command buffers.
10. Read ISR status, to lower INTx. Step 7's commands are polled, but each completion still raised the line, and videoprt connects the interrupt as soon as `HwFindAdapter` returns. With the line raised, XP under KVM's in-kernel IOAPIC stopped with `0xD1` (address 0, IRQL 2, execute) during boot, most likely because the ISR queued a DPC before videoprt was ready for one. It never did on WHPX, nor with `kernel-irqchip=split`, where the IOAPIC is in QEMU and the raised line went undelivered until later. As a second guard, `HwInterrupt` queues its DPC only once `HwInitialize` has run; before that it just clears the interrupt.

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
8. If the cursor resource does not exist yet (first mode set after a device start), create it (5.4). If a shape was set before a reset, transfer it again.

These run synchronously: submit, kick, and poll the used ring with short stalls. Mode sets are rare, and `HwStartIO` is serialized by videoprt. The poll loop holds the spin lock, so it drains the used ring itself and completes any asynchronous request that shares the queue.

If the device is in reset when a mode set arrives (after text mode or a power transition), the mode set first replays 5.1 steps 2 to 6.

### 5.3 Frame flush (steady state)

For a dirty rectangle `r` in a framebuffer with `stride = width × 4`:

1. `TRANSFER_TO_HOST_2D` with rect `r`, `offset = r.y × stride + r.x × 4`, resource 1.
2. `RESOURCE_FLUSH` with rect `r`, resource 1.

Both go on `controlq` in that order with one kick. They are asynchronous; completion is handled in the DPC. Policy is in section 8.

### 5.4 Cursor shape (`DrvSetPointerShape`)

Setup on `controlq`, once per device start, done at mode set: `RESOURCE_CREATE_2D` (id 2, format 1, 64×64), then `RESOURCE_ATTACH_BACKING` to a 16 KB contiguous buffer owned by the miniport.

Per shape change:

1. Convert the shape into the 64×64 BGRA buffer (section 9).
2. `TRANSFER_TO_HOST_2D` (full 64×64, resource 2) on `controlq`.
3. After that transfer's response arrives, `UPDATE_CURSOR` on `cursorq` with resource 2, the hot spot and the current position.

If a new shape arrives while a transfer is in flight, the buffer is marked dirty and transferred again on completion. The position sent to the device is the image's top-left corner, the hot spot's screen position minus the hot spot.

The two queues are not ordered relative to each other, so step 3 must wait for step 2 to complete. The host takes a snapshot of the pixels at `UPDATE_CURSOR`, so reusing resource 2 for every shape is fine. **Confirmed** in QEMU's `update_cursor`: it copies the resource's host image into its own 64×64 cursor at that moment. Three more facts from the same code: the resource must be exactly 64×64, or the copy is skipped silently and the old shape stays; `resource_id` is passed on as the visible flag for both commands, so 0 hides the cursor and `MOVE_CURSOR` must carry the real id to keep it shown; and an out-of-range `scanout_id` is ignored silently. The driver already does all three.

### 5.5 Cursor move and hide (`DrvMovePointer`)

- Move: `MOVE_CURSOR` on `cursorq` with resource 2 and the new position. If a move is already in flight, keep only the latest position and send it on completion.
- Hide (`x == -1`): `UPDATE_CURSOR` with resource_id 0.
- One command is on `cursorq` at a time. A visibility or shape change waiting behind it becomes one `UPDATE_CURSOR`; a position change alone becomes one `MOVE_CURSOR`.

With `-device usb-tablet` the host pointer is absolute and the host draws the shape at its own position, so move latency is not guest-visible. Send the moves anyway for relative-mouse configurations.

**No interrupts on `cursorq`.** The ring is created with `VRING_AVAIL_F_NO_INTERRUPT`. A command is known to be complete once the used index has passed it, which the next sender checks with a memory read. Only when a command has to wait behind one still in flight does the sender clear the flag, look again (the device may have finished before it saw the flag), and leave the command to the DPC that the interrupt brings. Each completion used to cost an interrupt, an ISR read that exits to QEMU, and a DPC.

**Moves without the IOCTL.** A plain move does not go through the miniport. While the miniport keeps a gate open in the shared block (`VIOGPU_CURSOR_SHARED` in `inc/viogpu_ioctl.h`), `DrvMovePointer` puts the `MOVE_CURSOR` on `cursorq` itself and writes the notify register, whose system-space mapping the miniport publishes there. It uses descriptor 0 and the command buffer the miniport set up when it created the queue, and a command template with the current hot spot.

- **The gate** is one 64-bit word, changed only by compare-exchange: OPEN, BUSY, WANT and PENDING bits, and the hot spot's latest position as two signed 16-bit halves.
- **OPEN** is set by the miniport when it gives the queue back and a plain move is all that can happen next: the device running, a mode set, the pointer shown, its shape on the host, no transfer in flight and nothing of its own waiting. Shapes, show and hide still go through the IOCTLs, and the IOCTLs are the fallback whenever the gate is closed.
- **BUSY** is the cursor queue's lock. The display driver takes it only while the gate is OPEN; the miniport takes it, under its spin lock, before it touches the queue. Whoever holds it writes the position.
- **WANT**: the miniport's DPC can run while the display driver holds BUSY. It then sets WANT and leaves, rather than wait, and the display driver, seeing WANT when it gives the queue back, calls `IOCTL_VIOGPU_MOVE_CURSOR`, which lets the miniport do what it came for.
- **PENDING**: if the last command is still in flight, the display driver asks for an interrupt and leaves the move. The DPC that follows sends the latest position. A later move that finds the queue free sends its own position and clears PENDING.

Only `DrvMovePointer` sends this way, and GDI does not run it alongside the mode sets and resets that close the gate, so a reset never pulls the queue from under it. `IOCTL_VIOGPU_FLUSH_CONTROL` turns the path off and on for measurements.

**Measured** with `ddtest pointer` (WHPX, free build, 3 December 2026), guest time per call:

| Call | Before | No interrupts | And no IOCTL |
|---|---|---|---|
| `SetCursorPos` (`DrvMovePointer`) | 557 µs | 289 µs | 21 µs (12 µs at a 1 ms tick) |
| `SetCursor` between two shapes (`DrvSetPointerShape`) | 864–916 µs | 651–736 µs | unchanged |
| either, pointer hidden (GDI leaves the driver out) | under 1 µs | | |
| an escape that reaches the miniport, for comparison | 208 µs | | |

- **Before:** every call became its own cursor command in QEMU's trace, each costing the IOCTL, a notify, an interrupt and a DPC.
- **Coalescing:** at 21 µs a move outruns the host, so most moves find the last one in flight and are left PENDING. In one run 4,000 moves became 545 commands, and the trace ended every burst at its last position.
- **Checked:** in checked builds, with QEMU's main loop held up by PNG screendumps, every burst's last position also arrived. That covered moves left to the DPC (about 1,500 per run), full-screen fills between moves, and moves alternating with shape changes. The debug log showed no rejected command or timeout. One path never ran: a command of the miniport's own waiting behind a move of the display driver's, because a shape's transfer always took longer than the move ahead of it.
- **Shape changes** still cost an IOCTL and the control-queue round trip for the 16 KB transfer.

### 5.6 Host resize

1. Config interrupt (ISR bit 1). The interrupt handler only sets a flag; a device start sets it too, since the size may have changed while the device was down.
2. The helper polls every 500 ms: `ExtEscape` with a private code reaches `DrvEscape`, which sends `IOCTL_VIOGPU_GET_PREFERRED_MODE`.
3. If the flag is set, that IOCTL reads `events_read`, writes `VIRTIO_GPU_EVENT_DISPLAY` (bit 0) to `events_clear` if it was set, and runs `GET_DISPLAY_INFO` synchronously. The size is clamped to 640×480 through 1920×1200. If it differs from the stored one, it is stored, added to the mode list and a change counter goes up.
4. When the counter changes, the helper calls `ChangeDisplaySettingsEx` without saving to the registry. That arrives back as sequence 5.2.

Deferring the work to the poll keeps `GET_DISPLAY_INFO` out of the DPC, at the cost of up to one poll interval of delay.

- **Mode list:** sizes that are not standard modes go in the slots after the standard ones. With 24 modes in total, the oldest host-chosen slot is reused when the list is full, never the current mode.
- **Mode cache:** the system caches the driver's mode list, and `ChangeDisplaySettingsEx` refused a size added since the cache was built. Before each change the helper calls `EnumDisplaySettings` with mode number `0xFFFFFF` and then 0, which makes the system ask the driver again.
- **User's choice is kept:** the helper ignores the size that was preferred when it started and reacts only to changes, so a resolution picked in Display Properties stays until the host window is resized.
- **Observed** with `-display sdl`: thirteen window resizes, including one too large and one too small, were each followed by the guest within the poll interval. `-display gtk` is untested.

### 5.7 Reset, text mode and power

- **`HwResetHw` (bugcheck, shutdown) and `IOCTL_VIDEO_RESET_DEVICE` (full-screen text):** write status `0`. A virtio reset returns `virtio-vga` to VGA mode: confirmed for full-screen text, where a console switched with Alt+Enter shows VGA text and switching back restores the desktop and the cursor. The bugcheck path is confirmed too: a crash forced with right Ctrl + Scroll Lock (`CrashOnCtrlScroll`) shows XP's blue screen in VGA mode. No allocation, no waiting, no interrupts in `HwResetHw`.
- **`DrvAssertMode(TRUE)` after a reset:** the display driver only asks for the mode again. The miniport replays 5.1 steps 2–6, then 5.2, then the cursor setup and the last shape, which it still holds in the cursor buffer.
- **`HwSetPowerState`:** treat every state except on and hibernate as a reset. Nothing is done on D0; the next mode set replays the sequence.
  - **Hibernate (S4): works.** The guest writes its image, powers off, and on the next boot resumes to the logon screen with the session intact; the mode and cursor are replayed.
  - **Standby (S3): refused.** `HwGetPowerState` returns `ERROR_INVALID_FUNCTION` for every adapter state except on, hibernate and shutdown. XP still lists S3 as available, but a standby request is vetoed with a "System Standby Failed" dialog naming the driver, and the guest keeps running. Hibernate and shutdown are unaffected. The reason is that waking does not work: if the driver allows standby, XP enters it (it never does with the stock VGA or Cirrus drivers), but waking fails. With the interrupt fix in section 3 the guest resumes and runs for a while, then makes a video BIOS call (`int 10h`, `AX=0012h`, the HAL's display reset) that faults inside the VGA BIOS, and stops with a bugcheck that cannot be displayed. The miniport is not asked to power up before that point. Not yet known: what triggers the display reset, and why the BIOS call fails after an S3 wake when the same call works for a forced bugcheck. A kernel debugger is the next step; to reproduce, make `HwGetPowerState` return `NO_ERROR` again.

## 6. Miniport interface

### 6.1 Callbacks

`HwFindAdapter`, `HwInitialize` (only allows `HwInterrupt` to queue its DPC; see 5.1), `HwStartIO`, `HwInterrupt`, `HwResetHw`, `HwSetPowerState`, `HwGetPowerState`, `HwGetVideoChildDescriptor` (one monitor child at index 1, returning the EDID from `GET_EDID` when available).

### 6.2 Standard IOCTLs

| IOCTL | Action |
|---|---|
| `IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES`, `IOCTL_VIDEO_QUERY_AVAIL_MODES` | Return the mode list from 5.1 |
| `IOCTL_VIDEO_SET_CURRENT_MODE` | Sequence 5.2 |
| `IOCTL_VIDEO_QUERY_CURRENT_MODE` | Current `VIDEO_MODE_INFORMATION` |
| `IOCTL_VIDEO_MAP_VIDEO_MEMORY`, `IOCTL_VIDEO_UNMAP_VIDEO_MEMORY` | Return the framebuffer's kernel address (section 7) |
| `IOCTL_VIDEO_RESET_DEVICE` | Sequence 5.7 |
| `IOCTL_VIDEO_GET_CHILD_STATE` | The monitor child is always active |
| `IOCTL_VIDEO_SHARE_VIDEO_MEMORY`, `IOCTL_VIDEO_UNSHARE_VIDEO_MEMORY` | Map the framebuffer into the calling process for DirectDraw, and unmap it (section 7) |

### 6.3 Private IOCTLs

Defined with `CTL_CODE(FILE_DEVICE_VIDEO, 0x800 + n, METHOD_BUFFERED, FILE_ANY_ACCESS)` in `inc/viogpu_ioctl.h`, which both drivers include.

| n | IOCTL | Input | Action |
|---|---|---|---|
| 0 | `IOCTL_VIOGPU_FLUSH` | `RECTL` | Sequence 5.3, subject to the policy in section 8 |
| 1 | `IOCTL_VIOGPU_GET_CURSOR_BUFFER` | none | Returns the kernel address of the 64×64 buffer |
| 2 | `IOCTL_VIOGPU_SET_CURSOR` | position, visible flag, hot spot; pixels already in the shared cursor buffer | Sequence 5.4 |
| 3 | `IOCTL_VIOGPU_MOVE_CURSOR` | position, visible flag | Sequence 5.5. Plain moves skip it while the shared gate is open |
| 4 | `IOCTL_VIOGPU_GET_PREFERRED_MODE` | none | Sequence 5.6 step 3; returns the preferred size and a change counter |
| 5 | `IOCTL_VIOGPU_FLUSH_CONTROL` | hold-off in ms (or keep), a note for the debug log, burst cap in ms (or keep), shared slots on or off (or keep), moves without the IOCTL on or off (or keep) | Sets the flush hold-off, its burst cap, whether the shared slots are used and whether the display driver sends moves itself (5.5), and returns the flush counters (section 8), the cursor counters, the transfer source (12.4) and whether tuning is allowed (below). Any change is refused unless tuning is allowed. Also reachable from user mode as `VIOGPU_ESCAPE_FLUSH_CONTROL`, which `ddtest flip` uses to check where the host reads after each flip |
| 6 | `IOCTL_VIOGPU_SET_SOURCE` | byte offset into video memory | Sets the transfer source and queues a full-screen flush (12.4). Refused unless the offset is a multiple of 4 and a whole screen fits after it. Reachable from user mode as `VIOGPU_ESCAPE_SET_SOURCE` in checked builds of the display driver only, for `ddtest source` |
| 7 | `IOCTL_VIOGPU_GET_VIDEO_MEMORY` | none | Returns the video-memory layout (12.3): total size, primary region, heap and composite offsets and sizes; heap and composite are 0 if only the primary region could be allocated. Reachable from user mode as `VIOGPU_ESCAPE_GET_VIDEO_MEMORY`, which `ddtest overlay` uses to find the composite region in its mapping |
| 8 | `IOCTL_VIOGPU_GET_FLUSH_SHARED` | none | Returns the kernel address of the shared block: the flush slots (section 8, step 7) and the cursor gate (5.5) |
| 9 | `IOCTL_VIOGPU_PROBE` | an operation and a count of up to 100,000 | Repeats the operation inside `HwStartIO` and stamps the time stamp counter on the way in and out, for `ddtest ioctl`. Refused unless tuning is allowed. Reachable from user mode as `VIOGPU_ESCAPE_PROBE` |

**Tuning switch.** Any process on the desktop can send these escapes with `ExtEscape` on a screen DC. Measurements need the controls in free builds, but a normal install shouldn't let any program slow the display down. A free build therefore refuses any change through `IOCTL_VIOGPU_FLUSH_CONTROL`, any change through the display driver's `VIOGPU_ESCAPE_SIMD_CONTROL` (12.12), and `IOCTL_VIOGPU_PROBE`, unless this value is set:

```
reg add HKLM\SYSTEM\CurrentControlSet\Services\viogpu\Parameters /v AllowTuning /t REG_DWORD /d 1 /f
```

- **When it's read:** the miniport reads it once, in `HwFindAdapter`, so the value takes effect after a reboot.
- **What still works without it:** reading the settings and counters.
- **Checked builds:** these always allow tuning.
- **Where it lives:** in the service key, because its path is the same on every install. `VideoPortGetRegistryParameters` reads the device's own key instead, and that key's name holds a GUID chosen at install time.
- **Setting it in the test guest:** `Enable-DriverTuning` in `scripts\testlib.ps1` sets it, and `scripts\bench-setup.ps1` calls it for the bench disk.

## 7. Framebuffer memory

The miniport allocates video memory once at start: the framebuffer, sized for the largest mode (1920×1200×4 is about 9.2 MB), followed by DirectDraw's heap and the overlay composite region (12.3), about 41.6 MB in all. The whole block is mapped in system space, which is valid in every process and session context, so the display driver uses the kernel virtual address directly.

- It asks for the whole block with `MmAllocatePagesForMdl` and maps it with `MmMapLockedPagesSpecifyCache` for kernel mode. If either fails it falls back to the framebuffer alone, contiguous or from nonpaged pool, and DirectDraw gets no heap. Either way the entry list is built page by page, merging adjacent physical pages. QEMU caps `nr_entries` at 16384; the entry array (10,644 entries at worst) lives in the contiguous ring-and-buffer block.
- **Observed:** the full block allocates and maps at boot in the XP SP3 test guest with 1 GB, as 832 physical runs. (For the fallback: `VideoPortAllocateContiguousMemory` fails for the 9.2 MB framebuffer even at boot, and the pool allocation has come back as a single physical run every time.)
- Changing mode re-creates the host resource (5.2) but reuses the same memory, and attaches all of it as backing.
- DirectDraw needs video memory mapped into the calling process. videoprt does not offer that for RAM, so the miniport imports from `ntoskrnl.exe`: it keeps one MDL for the block (the one `MmAllocatePagesForMdl` returned, or one built with `IoAllocateMdl` and `MmBuildMdlForNonPagedPool` for the fallback) and maps it per request with `MmMapLockedPagesSpecifyCache` for user mode, inside `__try` because that call raises an exception on failure. `HwStartIO` runs on the caller's thread, so the mapping lands in the current process; a request naming any other process is refused.
- These IOCTLs are buffered, so the input and output structures occupy the same memory. The handler copies the input fields before writing any output.

**Confirmed:** win32k accepts a surface whose bits live in system space outside session space. Both `framebuf.dll` and `viogpud.dll` draw into this framebuffer.

## 8. Flush policy

Goals: the first update after idle goes out immediately; bursts are coalesced; the last update is never stranded.

State in the miniport: `pending` (a list of up to four rectangles), `inFlight` (flush pairs on the queue) and `holdOff` (a timer is running).

1. The display driver accumulates a bounding rectangle in its `PDEV` during each hooked call.
2. At the end of every hooked call it sends that rectangle with `IOCTL_VIOGPU_FLUSH` and clears it. While the miniport is busy anyway (a batch in flight or the hold-off running) it leaves the rectangle in a shared slot instead (step 7). The display driver does no throttling and keeps nothing between calls.
3. In the miniport, a flush request is added to `pending`. If nothing is in flight and the hold-off is not running, the miniport submits the whole list as one batch: sequence 5.3 once per rectangle, one kick.
4. Submitting a batch starts the hold-off: a one-shot kernel timer (`KeSetTimer`, imported from `ntoskrnl.exe`) set for 1 ms. It fires at the guest's next clock tick, so a batch goes out at most once per tick, about 64 a second in the test guest.
5. The completion DPC and the timer DPC each submit `pending` if it is non-empty and the other condition has cleared too.
6. **The hold-off grows during a burst.** If the timer fires with requests waiting, the window that follows the next batch is twice the last, up to 8 ms (`VIOGPU_FLUSH_BURST_MAX_MS`). A window that catches nothing ends the burst, and the next batch gets 1 ms again. This only matters when the guest's clock ticks faster than 8 ms (an application has called `timeBeginPeriod`); at the default tick every window lasts one tick either way.
7. **Shared slots save the IOCTL while the miniport is busy.** After submitting a batch, the miniport arms four 64-bit slots in memory the display driver can see; the display driver writes its rectangle into one of them instead of calling `EngDeviceIoControl`. The completion DPC, the timer DPC and every flush request collect the slots into `pending` before deciding whether to submit. Once the miniport is idle with nothing pending it disarms the slots, and the next rectangle goes by IOCTL again, so the first update after idle still goes out at once.

All of this runs under one spin lock, using preallocated request and response buffers. Nothing in this path allocates or waits. After idle the first update still goes out at once; only updates that follow it within a tick are held, and the timer sends the last of them.

**Pending list.** A new rectangle is merged into the listed one whose union with it wastes the fewest pixels (pixels in the union that neither covers), if that is at most 4,096 or the list is full; otherwise it takes a new entry. Distant small updates therefore stay separate instead of growing into one screen-sized transfer.

**Shared slots (step 7).** `VIOGPU_FLUSH_SHARED` sits at offset 512 of the miniport's nonpaged flush buffer; the display driver gets its kernel address once per surface with `IOCTL_VIOGPU_GET_FLUSH_SHARED`, as it does the cursor buffer. Each slot is one 64-bit word: bit 63 is *armed*, and bits 0–59 hold left, top, right and bottom in 15 bits each, all zero for an empty slot. Both sides change a slot only with `_InterlockedCompareExchange64` (`cmpxchg8b`, an intrinsic, so neither driver gains an import), which lets the display driver write without the miniport's spin lock:

- **Display driver** (under GDI's device lock, so one writer on its side): reads the four slots and, among the armed ones, merges into the slot whose union wastes the fewest pixels, or takes an empty armed slot if that waste is over 4,096 pixels, the same rule as `pending`. If the compare-exchange fails, the miniport changed the slot meanwhile, and it looks again, up to 8 times. With no slot armed, or coordinates over 32,767, it sends the IOCTL.
- **Miniport** (under its spin lock): arms by exchanging every slot to *armed and empty*; collects by the same exchange, keeping what it took out, clipping it to the mode and adding it to `pending`; disarms by compare-exchanging each slot from *armed and empty* to 0, and if any slot holds a rectangle by then, it collects again and repeats the idle check instead. So no rectangle is left in a slot nobody will read. A reset, a poll timeout and a mode set clear the slots along with `pending`.

**Stress test.** `scripts\stress.ps1` runs `ddtest stress` and checks the result from the host. It runs 24 rounds in a topmost window that only the test draws in. Each round has 2 s of random fills and screen-to-screen copies, with random pauses of up to 2 ms or 20 ms so that calls land on every side of arming and disarming. Some rounds turn the slots off and on halfway; in others a mode set (1024×768 and 800×600 in turn) follows the drawing at once, while batches are still pending. Odd rounds run at 1 ms ticks. Each round ends in a grid of 16×16 cells, each its own `PatBlt` in a colour set by the round, drawn in a scattered order with the same pauses. The script compares every pixel of QEMU's screendump against that grid; a wrong cell would be a rectangle never sent to the host.

Run headless under WHPX on 3 December 2026, with the free build and again with the checked build, every pixel of all 24 grids matched. 98–99.5% of the requests in each round went through the slots, and 66–76% in the rounds that turned them off for a while. The checked build logged no command the host rejected. Each mode set also reset the device (`DrvAssertMode` off), so the reset path cleared the slots 8 times in each run. Not covered: a full-screen DOS box, hibernation, and the timing of a local SDL or GTK window, whose presents make batches slower.

**Measured** with `ddtest bench` under QEMU TCG at 1920×1080, hold-off off and on, two passes each (both shown):

| Workload | Off | On | Batches off → on |
|---|---|---|---|
| 20,000 small `TextOut` calls | 29.7 s, 29.1 s | 16.4 s, 16.3 s | 20,053 → 1,051 |
| 600 blits of 320×240 from memory | 1.42 s, 1.59 s | 0.97 s, 1.00 s | 603 → 63 |
| 600 full-screen DirectDraw locks (with a balloon up, section 9.5) | 9.6 s, 9.2 s | 6.6 s, 6.4 s | 4,219 → 424 |

The blit row is also the cost: an application drawing faster than the tick rate has most of its frames merged before the host sees them.

**Measured again on a hardware-virtualized guest**: QEMU 11.1's `qemu-system-x86_64` with `-accel whpx` (Hyper-V's hypervisor through the Windows Hypervisor Platform) on a physical Intel Xeon E5-1620 v3 under Windows 10 22H2, the same guest disk, free build, 1920×1080, default guest tick, two passes each:

| Workload | Off | On | Gain | Batches off → on |
|---|---|---|---|---|
| 20,000 small `TextOut` calls | 13.5 s, 12.1 s | 4.27 s, 4.25 s | 3.0× | 20,028 → 274 |
| 600 blits of 320×240 from memory | 0.52 s, 0.47 s | 0.25 s, 0.25 s | 2.0× | 601 → 17 |
| 600 full-screen DirectDraw locks | 1.42 s, 1.48 s | 0.20 s, 0.16 s | 8× | 603 → 14, 11 |

- **The hold-off gains more on hardware than under TCG** (3.0× against 1.8× on text). The guest's own drawing got several times faster, but each round trip to the host did not shrink in proportion, so sending fewer of them matters more.
- **The cost is the same kind:** 600 blits reached the host as 17 batches.
- **Precision.** `ddtest` times with `GetTickCount`, which steps by 15.6 ms; the blit and lock rows last 10 to 95 steps, so their figures carry up to about 10%. Whether a balloon was up during the lock row, as it was under TCG, was not checked.

**GDI call cost and latency.** On the physical host above, [BENCHMARKS.md](BENCHMARKS.md) measured each hooked GDI call at about 0.23 ms in the guest at the default tick (gfxbench's text workload), in line with `ddtest bench`'s text row here (about 0.21 ms with the hold-off, 0.64 ms without). With the guest clock at 1 ms ticks and a local QEMU window, a dialog-sized repaint spent about 1 ms a call under SDL and 0.4 ms under GTK, about twice as long to reach the window as with QXL or std VGA under SDL. **Cause, measured:** a 1 ms hold-off at 1 ms ticks let about 30 batches out per repaint, and each stalled the guest about 1.25 ms, because QEMU's SDL window presents every `RESOURCE_FLUSH` on its main thread holding the lock that every WHPX exit needs; extra rectangles in a batch cost almost nothing. The growing hold-off (step 6) brings the repaint to about 8 batches, 58 ms in the guest and 80 ms to the window under SDL, with single changes unchanged ([BENCHMARKS.md](BENCHMARKS.md#the-flush-hold-off-and-the-repaint)). **The rest was the IOCTL.** `ddtest calls` timed a 1×1 screen `PatBlt` at about 190 µs with the flush sent by IOCTL, and the same with an escape that reaches the miniport and flushes nothing, against about 1 µs for an escape the display driver answers itself; where the time goes between `EngDeviceIoControl` and the miniport is not measured. With the shared slots (step 7) the `PatBlt` costs about 1 µs, and the repaint takes 5 ms in the guest and 22 ms to an SDL window, 30 ms to GTK ([BENCHMARKS.md](BENCHMARKS.md#the-per-call-ioctl-and-the-shared-slots)). On the VMware host the same repaint cost about 5 ms a call; not measured since.
**Tuning and limits.** `VIOGPU_FLUSH_HOLDOFF_MS` in the miniport sets the first window after idle and `VIOGPU_FLUSH_BURST_MAX_MS` the most it grows to; a hold-off of 0 turns it off, and a cap at or below the hold-off keeps it fixed. `IOCTL_VIOGPU_FLUSH_CONTROL` (section 6.3) changes both at run time, turns the shared slots off or on (they are on by default) and returns the counters, with the requests that came through the slots counted separately; any process can reach it through `ExtEscape`, which is acceptable for measuring but should be reviewed before release. A device reset leaves a running timer alone: it fires, finds nothing pending and clears its flag. The timer is never cancelled, on the assumption that the miniport is not unloaded while the system runs.

**Rejected: display-side throttle plus GDI's sync timer.** An earlier version of this section had the display driver hold back rectangles drawn within 8 ms of its last flush and rely on `DrvSynchronizeSurface` with `DSS_TIMER_EVENT` (`GCAPS2_SYNCTIMER`) to send them. Measured in the XP SP3 test guest under QEMU TCG, that timer fired 64 times in 4,781 ms, about 75 ms apart, so a held-back rectangle could wait that long. Two details from that experiment, in case the sync path is ever wanted again: GDI only calls `DrvSynchronizeSurface` if `HOOK_SYNCHRONIZE` is among the surface's hook flags, and it also calls it with `fl` 0 before touching the surface directly.

**Before the hold-off, merging was rare.** Under QEMU TCG the host answers a flush before the guest's next drawing call arrives. With only the in-flight rule, scrolling a console for 45 seconds produced about 19,000 requests and the same number of submissions, and `ddtest burst` (3,000 full-screen lock and unlock cycles) produced one merged request in about 20,700. With the hold-off the merge path runs on nearly every batch.

## 9. Display driver

### 9.1 Driver entry points

| Function | Notes |
|---|---|
| `DrvEnableDriver`, `DrvDisableDriver` | Returns the function table |
| `DrvEnablePDEV`, `DrvCompletePDEV`, `DrvDisablePDEV` | Fills `GDIINFO` and `DEVINFO`: `BMF_32BPP`, `GCAPS_OPAQUERECT`, `GCAPS2_ALPHACURSOR` |
| `DrvGetModes` | From the miniport's mode list |
| `DrvEnableSurface`, `DrvDisableSurface` | Sets the mode, obtains the framebuffer address, creates and associates the surface (9.2) |
| `DrvAssertMode` | `FALSE`: reset device. `TRUE`: replay mode and cursor |
| `DrvResetPDEV` | Not implemented, and not needed: the PDEV holds nothing worth carrying across a mode change. **Confirmed:** after a host resize GDI calls `DrvSetPointerShape` on the new PDEV by itself, and the cursor moves again |
| `DrvSetPointerShape`, `DrvMovePointer` | Section 9.4 |
| `DrvEscape` | `VIOGPU_ESCAPE_GET_PREFERRED_MODE` for the resize helper, and `QUERYESCSUPPORT` for it |
| `DrvGetDirectDrawInfo`, `DrvEnableDirectDraw`, `DrvDisableDirectDraw` | Section 9.5 |

`DrvSetPalette` and `DrvDitherColor` are not needed at 32bpp.

### 9.2 Surface

Create a device-managed surface with `EngCreateDeviceSurface`, then call `EngModifySurface` with the framebuffer's `pvScan0` and `lDelta` and the hook flags below. GDI can then draw on the surface directly, and each hook can pass the same `SURFOBJ` straight to the matching `Eng*` call. The older alternative, used by some drivers, is a device surface plus a separate locked engine bitmap over the same bits.

**Confirmed** in the guest, with one trap: after `EngModifySurface` the primary surface's `SURFOBJ` reports `iType` `STYPE_BITMAP`, not `STYPE_DEVICE`. The destination check in 9.3 therefore compares `dhsurf` with the PDEV (engine bitmaps have a null `dhsurf`) and ignores `iType`. `EngModifySurface` is called with `flSurface` 0, since the bits are system memory.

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
| `HOOK_STROKEPATH` | `DrvStrokePath` | `EngStrokePath` | Path bounds |
| `HOOK_FILLPATH` | `DrvFillPath` | `EngFillPath` | Path bounds |
| `HOOK_STROKEANDFILLPATH` | `DrvStrokeAndFillPath` | `EngStrokeAndFillPath` | Path bounds |
| `HOOK_ALPHABLEND` | `DrvAlphaBlend` | `EngAlphaBlend` | `prclDest` |
| `HOOK_TRANSPARENTBLT` | `DrvTransparentBlt` | `EngTransparentBlt` | `prclDst` |
| `HOOK_GRADIENTFILL` | `DrvGradientFill` | `EngGradientFill` | `prclExtents` |

Rules for bounds:

- **Destination check:** `DrvCopyBits` and the blits are also called with the screen as the source only. Those calls must not dirty anything. See 9.2 for how the primary is recognised.
- **Clip bounds:** use `pco->rclBounds` when `pco` is non-null and `iDComplexity` is not `DC_TRIVIAL`; otherwise fall back to the whole screen.
- **Path bounds:** `PATHOBJ_vGetBounds`, rounded outwards from 28.4 fixed point, plus two pixels on each side when a cosmetic (one-pixel) pen is involved. A geometric pen falls back to clip bounds: its width is in world units and a mitred corner can reach far past the path. **Confirmed** with `ddtest paths`, which draws thin, dotted, wide and mitred shapes and then forces a full-screen flush; host screenshots before and after the flush matched everywhere the shapes were.
- **Intersect** every rectangle with `pco->rclBounds` when a clip is present.
- **Normalize:** the stretch calls can pass rectangles with `left > right` or `top > bottom`.

### 9.4 Pointer

`DrvSetPointerShape` either accepts the shape for the hardware cursor (`SPS_ACCEPT_NOEXCLUDE`) or returns `SPS_DECLINE`, in which case GDI draws a software cursor through the hooks above.

| Input | Handling |
|---|---|
| Larger than 64×64 | Decline |
| `SPS_ALPHA` (32bpp with alpha) | Convert from premultiplied to straight alpha into the BGRA buffer. GDI documents these pointers as premultiplied; QEMU passes cursor pixels unchanged to its front ends, and SDL and GTK take straight alpha |
| Colour (`psoColor` plus AND mask) | Translate through `pxlo` to 32bpp; alpha 0 where the AND bit is 1, else 255 |
| Monochrome (`psoMask` only, AND rows then XOR rows) | AND 0, XOR 0: opaque black. AND 0, XOR 1: opaque white. AND 1, XOR 0: transparent |
| Monochrome with any AND 1, XOR 1 pixel (invert) | Not expressible in ARGB, so approximated: an inverting pixel becomes opaque black and the transparent pixels around it (all eight neighbours) opaque white. The shape is drawn one pixel down and right to make room for the outline, and the hot spot moves with it. Declined only if the shape is larger than 62×62 |

Clear the unused part of the 64×64 buffer to transparent on every shape change.

`GCAPS_ASYNCMOVE` lets GDI call `DrvMovePointer` without waiting for drawing to finish. The move path now touches only the cursor queue and its gate (5.5), but the gate relies on GDI not running `DrvMovePointer` alongside mode sets and resets, which `GCAPS_ASYNCMOVE` would have to be checked against. It is not enabled yet.

**Observed:** XP's default arrow arrives first as a monochrome shape and then as a 32bpp alpha shape with a drop shadow (hot spot 13,13); both are accepted. The I-beam uses inversion; it goes out as a black beam with a white outline (hot spot 11,11 after the one-pixel shift), and the host trace shows the update and the moves that follow. How it looks in a QEMU window has not been checked. Colour shapes are translated from 1, 4, 8, 16, 24 or 32 bpp.

### 9.5 DirectDraw

The driver reports one linear off-screen heap, three FourCC formats for surfaces in it (YUY2, UYVY, YV12), the blits it does itself, one overlay (12.6), flipping of primary and overlay chains, and faked vertical-blank timing (12.7); DirectDraw emulates everything else. Without a heap (the miniport's fallback in section 7) it reports no capabilities at all, as before section 12 began.

Surfaces are told apart by their video-memory offset (`fpVidMem`), not by their DirectDraw structures: a flip exchanges memory between the surfaces of a chain, and on XP the surface passed to `DdFlip` as the current one is whichever holds the shown memory, with capability bits that change from flip to flip (12.7). "Shown" below means the primary, the surface holding the memory a flipped primary chain shows, or the surface holding the memory the overlay shows. Callbacks:

| Callback | Purpose |
|---|---|
| `DdMapMemory` | Maps all of video memory into the application's process with `IOCTL_VIDEO_SHARE_VIDEO_MEMORY`, and unmaps it. The primary is at offset 0 of the mapping (`vmiData.fpPrimary` 0, `pvPrimary` the kernel address); a heap surface's `fpVidMem` is its offset from the same start |
| `DdLock` | Refuses a write lock with `DDERR_WASSTILLDRAWING` while the memory was just flipped away from and the flip's blank has not come (12.7); DirectDraw retries if the caller waits. For a write lock on the shown primary, merges the locked rectangle (or the whole screen) into a per-PDEV lock rectangle; a write lock on the shown overlay's surface sets a flag. Otherwise returns not-handled so DirectDraw computes the pointer, except for a partial lock of a YUV surface: a FourCC format has no bit count for DirectDraw to step across the rectangle's left edge with, so the driver adds 2 bytes a pixel (packed) or 1 (YV12's Y plane) itself. Other off-screen locks record nothing |
| `DdUnlock` | Sends the lock rectangle to the miniport as in section 8; for the shown overlay's surface, flushes the overlay's rectangle, which composites the new frame (12.6). Returns not-handled |
| `DdCanCreateSurface` | Allows video memory for the primary's format (primary flipping chains included), for plain off-screen YUY2, UYVY and YV12 surfaces (YV12 with an even height), and for overlay surfaces and overlay flipping chains in those formats; refuses it for anything else, including overlays in RGB and off-screen YUV flipping chains, so `DdBlt` and the overlay only ever see formats they read. The heap also excludes texture, Z-buffer, 3D-device and execute-buffer surfaces, and overlay surfaces when the overlay is unavailable |
| `DdCreateSurface` | For the YUV formats only, sets the pitch and the size in bytes (`DDHAL_PLEASEALLOC_BLOCKSIZE`) and leaves the heap to place the block, since DirectDraw cannot size a FourCC surface. Packed: pitch is the width rounded up to a pixel pair, times 2. YV12: pitch is the width rounded up to 8; the V plane and then the U plane follow the Y plane, each half the height at half the pitch, which is where applications look for them. Everything else is left to DirectDraw |
| `DdBlt` | Colour fill; `SRCCOPY` 1:1 (overlap-safe within one surface) or stretched with nearest-neighbour sampling; source colour key, 1:1 or stretched. YUV to the primary's format, 1:1 or stretched (12.5). 1:1 copies between two surfaces of one YUV format, starting on a pixel pair (and an even row for YV12; DirectDraw has not been seen to pass a YV12 to YV12 blit on, 12.11). Keys, fills and stretches involving YUV are refused. Checks every rectangle and surface against video memory before touching it. A destination just flipped away from is refused as in `DdLock`. A blit to the shown primary ends with one flush, and so does a blit into the shown overlay's surface, of the overlay's rectangle |
| `DdGetBltStatus` | Always done: blits finish before `DdBlt` returns |
| `DdFlip` | Points the host at the new front buffer of a primary chain, or the overlay at the new front buffer of an overlay chain (12.7). Nothing is copied. Refuses with `DDERR_WASSTILLDRAWING` while the chain's last vertical-sync flip waits for its blank |
| `DdGetFlipStatus` | `DDERR_WASSTILLDRAWING` while the chain's last flip waits for its blank, else done |
| `DdWaitForVerticalBlank`, `DdGetScanLine` | Answer from the faked 60 Hz display (12.7); waiting spins on the performance counter |
| `DdGetDriverInfo` | Supplies the NT callbacks `DdSetExclusiveMode` and `DdFlipToGDISurface` (12.7); every other query gets `DDERR_CURRENTLYNOTAVAIL` |
| `DdUpdateOverlay` | Shows, changes or hides the one overlay (12.6). Refuses a second overlay (`DDERR_OUTOFCAPS`), RGB sources, source keys, alpha and mirroring |
| `DdSetOverlayPosition` | Moves the shown overlay; flushes where it was and where it is |
| `DdDestroySurface` | Hides the overlay if the memory it shows is going away, and shows GDI's buffer again if a flipped primary chain's shown memory is; then returns not-handled so DirectDraw frees the memory |

Capabilities reported with the heap: `DDCAPS_BLT`, `BLTCOLORFILL`, `BLTSTRETCH`, `COLORKEY`, `BLTFOURCC`, `READSCANLINE`; `DDCAPS2_WIDESURFACES`, `FLIPINTERVAL`, `FLIPNOVSYNC`; `DDCKEYCAPS_SRCBLT`; stretch and shrink in both directions; the `SRCCOPY` ROP only; FourCC codes YUY2, UYVY, YV12; `DDSCAPS_FLIP`. When the composite region holds the current mode (12.3), also `DDCAPS_OVERLAY`, `OVERLAYFOURCC`, `OVERLAYSTRETCH`; `DDCKEYCAPS_DESTOVERLAY` and `DESTOVERLAYONEACTIVE`; overlay stretch and shrink in both directions, with stretch factors from 0.001 to 32; one visible overlay; and `DDSCAPS_OVERLAY`. Blits involving system memory are left to DirectDraw.

Where the system has enabled SSE2, the 1:1 colour-key blit and the 1:1 YUV conversion (alone or as the first half of a stretch) run SSE2 routines for blits of 256 pixels or more, inside `EngSaveFloatingPointState` and `EngRestoreFloatingPointState` (12.12). Their output is identical to the scalar routines'. Under QEMU's TCG, recognised from `CPUID` leaf `0x40000000`, they start off, because there they are slower. A display-driver escape, `VIOGPU_ESCAPE_SIMD_CONTROL`, switches them off or on and sets the threshold for measurements, and reports whether the driver saw TCG.

**Observed** while bringing `DdBlt` up: `bltFX.dwROP` arrives as the ROP index alone, `0x00CC0000` for `SRCCOPY`'s `0x00CC0020`. `DdBlt` ignores `IsClipped` on the strength of the DDK's statement that on Windows 2000 and later it is always false and DirectDraw calls once per clip rectangle; no clipped blit has been tried.

The lock tracking is what makes this correct: an application writing through the mapping bypasses the drawing hooks, so without it nothing would be flushed.

**Flushes per lock.** The driver sends one flush per lock and unlock of the primary. More can appear in the counters, and they are GDI's: around every primary lock it removes layered windows (sprites) from the screen and redraws them afterwards, through the drawing hooks. With XP's "Your computer might be at risk" balloon up, each `ddtest burst` cycle made seven flushes (the balloon's body and two shadow strips, removed and redrawn, plus the driver's own) and the run took 47.9 s; with the balloon closed it made one and took 6.3 s. DirectDraw also calls `DdLock` and `DdUnlock` twice per application lock; the second unlock finds nothing recorded and sends nothing.

**Observed:** `tools/ddtest` locks a 320×200 area of the primary, fills it with stripes and unlocks; the stripes appear in the host's scanout, and repeated runs map and unmap cleanly.

## 10. Locking and context

| Path | Context | Rule |
|---|---|---|
| `HwStartIO` | Passive, serialized by videoprt | May poll for completion on bring-up and mode-set commands only |
| `HwInterrupt` | Device IRQL | Read ISR status, queue DPC, nothing else |
| DPC | Dispatch | Drain used rings, complete requests, submit `pending` flush and latest cursor state |
| `HwResetHw` | Any, possibly bugcheck | Register write and status read-back, no lock |

One spin lock covers both virtqueues, the request buffers and the flush and cursor state; the cursor transfer on `controlq` drives `cursorq`, so separate locks would have to nest. `controlq` carries at most one flush batch (up to four pairs), one cursor transfer and one synchronous command at a time, each with its own fixed descriptors and buffers.

The shared flush slots (section 8) are the one piece of flush state the display driver writes directly. It cannot take the spin lock, so every change to a slot on either side is a single 64-bit compare-exchange; the miniport still changes them only under its lock.

`cursorq` is the exception to the single lock: the display driver sends plain moves on it (5.5). Its ring, command buffer and in-flight state belong to whoever holds the gate's BUSY bit. The miniport takes BUSY only while holding the spin lock and never waits for it: finding it taken, it marks the gate WANT and leaves the work to the IOCTL the display driver then sends. So the lock and BUSY never wait on each other.

## 11. Open questions

1. ~~`GCAPS2_SYNCTIMER` period on XP SP3 (section 8).~~ Answered: about 75 ms in the test guest, so the sync timer is not used.
2. ~~Whether a system-space framebuffer is acceptable to win32k, and the correct surface-creation pattern (sections 7 and 9.2).~~ Answered: yes, with the `iType` caveat in 9.2.
3. ~~Whether a virtio reset reliably returns `virtio-vga` to VGA mode, including for full-screen DOS sessions (section 5.7).~~ Answered: yes, for full-screen text and for the bugcheck screen.
4. ~~Cursor alpha premultiplication and whether `UPDATE_CURSOR` snapshots the resource (sections 5.4 and 9.4).~~ Answered. `UPDATE_CURSOR` snapshots the resource. For alpha: neither QEMU's device code nor its front ends (`ui/sdl2.c`, `ui/gtk.c`, VNC, SPICE, D-Bus) convert cursor pixels or mention premultiplication; they hand the words to the display library. XP supplies premultiplied pixels (documented for `DrvSetPointerShape`), and SDL surfaces and GdkPixbuf use straight alpha, so the display driver converts. Two caveats: the straight-alpha reading of SDL and GdkPixbuf is from general knowledge of those libraries, not from a page that states it, and the result has not been compared on screen, since XP's stock cursors only have partly transparent pixels in their black shadows, which look the same either way. GTK also reads the bytes as RGBA where SDL reads BGRA, a QEMU inconsistency that no guest can fix.
5. ~~BAR layout of `virtio-vga` and whether any videoprt access-range claim conflicts with the VGA resources that `vga.sys` or `vgapnp.sys` already hold.~~ Answered: layout in section 3; claiming the PCI resources with `VgaCompatible` 0 in the INF coexists with the VGA side, and XP falls back to VGA if the miniport fails to start.
6. ~~Which older `kvm-guest-drivers-windows` tag has the modern-transport `VirtIO` library still building with WDK 7.1.~~ Moot: the transport was written directly (section 3).

## 12. DirectDraw acceleration

All six steps of 12.9 are implemented: the measurement tool (12.11), video memory, the heap, the transfer source, `DdBlt`, YUY2, UYVY and YV12 surfaces with the converting blit, SSE2 versions of the key and conversion routines (12.12), off under QEMU's TCG, the overlay (12.6), and flipping with the timing calls (12.7). This section began as the plan for going beyond the stub in 9.5, aimed at video playback and animation as well as office use; what was built, and how it differs from the plan, is recorded with each part. 12.10 lists what is still to be verified.

### 12.1 Constraint

virtio-gpu in 2D mode can copy guest memory into a host resource and present it, and nothing else: no host-side blit, scaling, overlay plane or vertical blank, and as far as is known no YUV resource formats (**Verify**: the format list is in QEMU's `virtio-gpu-pixman.h`, not yet read). Every DirectDraw operation the driver claims is therefore software running in the guest. The gains come from three places: applications pick their fast paths when the capabilities are present, the driver can convert and scale video in one pass straight into the memory the host copies from, and a flip or an overlay can be shown by changing where the host copies from instead of copying in the guest.

### 12.2 Features

| Feature | Plan | Value for video and animation |
|---|---|---|
| Off-screen video-memory heap | Yes; everything below needs it | None alone; some applications refuse to run without it |
| `DdBlt`: copy, colour fill, stretch, source colour key | Yes | Small; DirectDraw's emulation already blits at about memory-copy speed |
| FourCC surfaces (YUY2, UYVY, YV12) with a converting, stretching `DdBlt` | Yes | High: replaces conversion to RGB in the application followed by `EngStretchBlt` |
| Overlay with destination colour key | Yes, after the FourCC blit | High: the older Video Renderer and most players of the period prefer it |
| Page flipping | Yes | Medium: mostly full-screen exclusive applications, many of which also want 16bpp (out of scope) |
| Vertical blank, scan line and flip status | Faked from the clock | Low: satisfies renderers that pace on them |
| DXVA decoding, Direct3D, colour controls, video ports | No | The host offers nothing to build them on |

### 12.3 Video memory

One block of guest memory backs resource 1 and is mapped into DirectDraw applications as a whole:

| Region | Size | Use |
|---|---|---|
| Primary | 9.2 MB (1920×1200×4) | The GDI framebuffer, at offset 0 as now |
| Heap | 24 MB (tunable) | Off-screen, FourCC and back-buffer surfaces, handed to DirectDraw as one linear `VIDEOMEMORY` heap |
| Composite | 9.2 MB | What the host copies from while an overlay is shown (12.6) |

- **Allocation.** About 42 MB of nonpaged memory is too much for pool, and the contiguous request already fails at 9.2 MB (section 7), so it is `MmAllocatePagesForMdl` plus a system-space mapping. **Confirmed:** both calls work from the miniport, and XP SP3 with 1 GB supplies the pages at boot (section 7). The entry list is built with `MmGetPhysicalAddress` on the mapping, as before; only the MDL's byte count is read from the MDL itself.
- **Backing entries.** 41.6 MB is at most 10,644 single-page entries, under QEMU's limit of 16,384. The entry array in the DMA block grows to match (42 pages).
- **Pitch.** Any surface that is ever shown (a back buffer, the composite) must have the resource's stride, `width × 4`, because the host steps through its source at that stride (12.8). **Confirmed:** DirectDraw gives a 1920×1080 surface in the linear heap a pitch of 7,680, and narrower surfaces `width × 4` too (`ddtest frames` and `ddtest source`), so `DdCreateSurface` is not needed for RGB surfaces.
- **Heap position.** The heap starts at 9,216,000 bytes (`0x8CA000`), right after the primary region; the first surface allocated in it lands there.
- **Mode changes.** Surfaces are lost on a mode change as usual; the regions do not move.

### 12.4 Transfer source

The one new mechanism in the miniport: a source offset, set by a private IOCTL, added to the offset of every `TRANSFER_TO_HOST_2D` for resource 1. It is 0 normally, the composite region's offset while an overlay is shown, and a back buffer's offset while a flipped surface is visible. The rectangle and the destination in the host resource do not change; only where the pixels are read from does.

Setting it queues a flush of the affected area (the whole screen for a flip). It is reset to 0 at mode set, at device reset and when DirectDraw is disabled.

**Confirmed** on QEMU 11.1 with `ddtest source` (checked build): with the source set to a 1920×1080 heap surface filled with colour bars, a host screenshot showed the bars; set back to 0, it showed the desktop again.

### 12.5 Surfaces, locks and blits

- **Callbacks added:** `DdCanCreateSurface`, `DdCreateSurface` (to set the pitch and size of FourCC surfaces and let the heap place them), `DdBlt`, `DdFlip`, `DdUpdateOverlay`, `DdSetOverlayPosition`, `DdDestroySurface`, `DdWaitForVerticalBlank`, `DdGetScanLine`, `DdGetBltStatus`, `DdGetFlipStatus`, and `DdGetDriverInfo` for the NT callbacks (`DdSetExclusiveMode`, `DdFlipToGDISurface`). Planned but not needed: `DdSetColorKey` (DirectDraw records keys itself, and the driver reads them from the surfaces) and `DdFreeDriverMemory` (the driver keeps nothing in the heap to give back).
- **Locks.** A lock on an off-screen surface flushes nothing. A lock on whatever is visible (the primary, or a flipped-to back buffer) is tracked and flushed at unlock as in 9.5. An unlock of a visible overlay surface redraws the overlay (12.6).
- **`DdBlt`.** Handles colour fill, same-format copy, stretch, source colour key, and FourCC to RGB with stretch. Only the capability bits for cases that are implemented are set, since a claimed capability cannot be handed back to the emulation layer. A blit whose destination is visible ends with one flush of the destination rectangle.
- **FourCC conversion.** BT.601 integer arithmetic, nearest-neighbour or bilinear scaling, written directly into the destination. A scalar version first, then an SSE2 version of the 1:1 row (step 4 of 12.9, 12.12).
  - **Implemented:** the scalar version with nearest-neighbour scaling only. Studio range, 8 fraction bits: `R = (298(Y−16) + 409(V−128) + 128) >> 8`, `G` and `B` likewise with −100, −208 and 516, each clamped through a table. The terms are multiplied rather than looked up: under TCG each guest memory access costs far more than a multiply. Source positions are stepped in 16.16 fixed point from the surface's edge, so a destination pixel takes the chroma of its source pixel's pair, and YV12 takes chroma from row `y / 2`.
  - **One conversion per source pixel used.** A source pixel converts to the same colour wherever it lands, so: a destination row that samples the same source row as the row above is copied from it; when stretching horizontally, the source span is converted 1:1 into a buffer (allocated per blit) and the destination row sampled from that; a 1:1 row converts a pixel pair per step with one chroma calculation. Only shrinking converts at the destination's sampled positions, which is already fewer conversions. Each loop is inlined once for the packed layouts and once for YV12. The RGB stretch copies repeated rows the same way, except with a colour key, where the rows differ.

### 12.6 Overlay

One overlay, destination colour key only.

1. `DdUpdateOverlay` (show) records the source surface, source and destination rectangles and key colour, fills the composite region from the primary, and sets the transfer source to the composite.
2. While it is shown, every flush from the display driver first copies its dirty rectangle from the primary to the composite. Inside the overlay's destination rectangle, pixels equal to the key colour are replaced with converted, scaled video.
3. A new video frame (an unlock or flip of the overlay surface) redoes step 2 for the destination rectangle and flushes it.
4. Hide sets the transfer source back to 0 and flushes the rectangle.

The GDI framebuffer is never written, so nothing has to be restored when the overlay moves or hides. The cost while an overlay is shown is one extra guest copy of each dirty rectangle, plus the conversion once per frame.

**Implemented** (step 5 of 12.9) as follows:

- **Where.** In the display driver, not the miniport. Every flush passes through `vFlush`, under GDI's device lock, which every DirectDraw callback holds too; when an overlay is shown it rebuilds the flush's rectangle in the composite region before sending it. The miniport is unchanged: it already had the transfer source (12.4) and reports the composite region's offset (6.3).
- **Compositing a rectangle.** The parts outside the overlay's destination rectangle are copied from the primary (up to four bands). Inside it the video is converted and scaled over the whole visible part, and the keyed 1:1 copy from `DdBlt` then puts back every primary pixel that is not the key (the X byte is ignored, as for source keys). Both steps are the existing routines, with their SSE2 versions under the same rules (12.12). Converting a piece of the rectangle samples exactly as the whole would: the conversion takes a clip rectangle and starts its 16.16 steps that far in, so a dirty rectangle over the video and a new frame give the same pixels.
- **Frames.** A write lock on the overlay's surface, or a blit into it, ends with a flush of the overlay's rectangle. DirectDraw's second lock and unlock (9.5) finds nothing recorded.
- **Show, change, hide.** Showing composites the whole screen and then sets the transfer source to the composite region, which queues a full-screen flush. Changing the rectangles or moving the overlay flushes the old and the new rectangle. Hiding sets the source back to 0. Only the source and destination rectangles and the key are kept; the destination may reach off the screen (to ±32,768) and is clipped when composited. The key comes from `DDOVER_KEYDESTOVERRIDE` or from the primary's destination overlay key (`DDOVER_KEYDEST`); without either, video covers the whole rectangle. Only the low value of a key range is used.
- **Lifetime.** `DdDestroySurface` hides an overlay whose surface goes away while shown. `DrvDisableDirectDraw` and `DrvDisableSurface` forget it. After `DrvAssertMode(TRUE)` the mode set has pointed the host at the primary; the repaint that follows rebuilds the composite region, and the driver points the host back at it.
- **Flipping chains** (step 6, 12.7). The shown overlay is known by the video-memory offset of the buffer it shows, not by its surface structure, so a flip only has to move that offset to the new front buffer and flush the overlay's rectangle. The composite region is built from whichever primary buffer is shown, so an overlay over a flipped primary chain works the same way.
- **Not done.** Source-keyed, alpha-blended and mirrored overlays are refused; none of their capabilities are reported. Overlays in RGB are refused at creation.

**Confirmed** with `ddtest overlay` on QEMU 11.1 TCG at 1920×1080, checked and free builds. For each of YUY2, UYVY and YV12 it paints a stage on the primary through a lock (mostly the key colour, with 24-pixel blocks of other colours and a one-pixel diagonal), shows a 720×480 overlay surface on it and, after every step, compares the composite region with what it should hold over the whole stage plus a 16-pixel margin (836,224 pixels), reading it through its own mapping of video memory at the offset `VIOGPU_ESCAPE_GET_VIDEO_MEMORY` reports. The steps: shown 1:1 from (1,1); stretched to 1080×720; shrunk to 500×333; moved with `SetOverlayPosition`; a new frame through a lock; GDI filling a block over the video and then painting it with the key again; no key; the key set on the primary (`DDOVER_KEYDEST`). Every check found 0 wrong pixels in both builds. The last format's surface is released while still shown, and the next overlay could be shown, so nothing was left behind; the free build has no log, so whether DirectDraw hid it first or `DdDestroySurface` did was not seen. A host screenshot taken while the stretched overlay was up showed the video where the stage was the key colour, the blocks and diagonal over it, and the key colour around it; after the hide the desktop was back. Heap surfaces were created and freed throughout without running out, so returning not-handled from `DdDestroySurface` leaves freeing to DirectDraw as intended.

### 12.7 Flip and timing

- **Flip.** `DdFlip` sets the transfer source to the new front buffer's offset, which queues a full-screen flush. Nothing is copied in the guest and `SET_SCANOUT` is not involved. `DdFlipToGDISurface` and the end of exclusive mode set it back to 0.
- **Drawing while flipped.** GDI does not draw to the screen in exclusive mode. If a hooked call arrives anyway, its flush re-sends that rectangle of the visible buffer, which is harmless.
- **Flush hold-off.** Flips and overlay frames go through the same hold-off as every other flush (section 8), so presentation is capped at the clock-tick rate, about 64 a second. That is above normal video frame rates.
- **Timing calls.** `DdWaitForVerticalBlank`, `DdGetScanLine` and `DdGetFlipStatus` are answered from the system time as if the display refreshed 60 times a second. There is no tearing to avoid; these exist so that callers which pace on them keep working.

**Implemented** (step 6 of 12.9) as planned, with these details:

- **Which buffer is shown.** The PDEV keeps the video-memory offset of the primary buffer the host shows (0, GDI's, unless a primary chain is flipped) and of the buffer the overlay shows. Every check of whether a surface is shown compares offsets (9.5). **Observed** in the checked build's log: the surface XP passes to `DdFlip` as the current one is whichever holds the memory being shown, and its capability bits change from flip to flip (`0xC238` with `DDSCAPS_FRONTBUFFER` on the first flip of a chain, `0x1000421C` with `DDSCAPS_BACKBUFFER` on the next), though they always included `DDSCAPS_PRIMARYSURFACE` for the primary chain and `DDSCAPS_OVERLAY` for an overlay chain. In the application, the front surface's lock follows the memory as documented.
- **Primary chains.** A flip whose current surface is the primary, or holds the shown memory, checks that the target is in the primary's format with the screen's size and stride, then shows it: with no overlay, by setting the transfer source; with an overlay shown, by rebuilding the composite region from the new front buffer, since the source already points there. Back buffers come from the heap, so at 1920×1080 there is room for two (triple buffering).
- **Overlay chains.** A flip whose current surface holds the shown overlay's memory moves the overlay to the target and flushes the overlay's rectangle (12.6). A chain that is not shown (a hidden overlay, an off-screen chain) has nothing to change, and the flip only succeeds so that DirectDraw exchanges the memory.
- **Pacing.** The faked display has frames of 1/60 s of the performance counter (or the mode's refresh rate, which is 60), each with the screen's lines and then a blank of a further 1/24 of them, so 1,080 lines in 1,125, as in a 1080p signal. A flip without `DDFLIP_NOVSYNC` counts as done at the start of the next blank after it was asked for, or the nth with `DDFLIP_INTERVALn`. Until then `DdFlip` refuses another flip of the same chain, `DdGetFlipStatus` reports it pending, and `DdLock` (write locks only) and `DdBlt` refuse the memory just left, all with `DDERR_WASSTILLDRAWING`, which DirectDraw retries when the caller waits. This holds a flipping application to the refresh rate, as hardware would. The due time is taken when the flip starts, not after the driver's own work: under TCG, compositing an overlay frame takes longer than a frame, and counting from its end cost a whole extra frame per flip (overlay flips with vertical sync ran at 30 a second, against 43 after the change).
- **Waiting.** `DdWaitForVerticalBlank` spins on the performance counter (with `pause`), as drivers for real hardware spin on a status register, for at most two frames. A display driver has no sleep finer than the clock tick, which is about as long as a frame. `DDWAITVB_BLOCKBEGINEVENT` is refused.
- **`FlipToGDISurface`. Observed:** on XP, DirectDraw does not flip the chain back to GDI's buffer. It calls `DdFlipToGDISurface` with `dwToGDI` TRUE and leaves the front surface on its own memory; and the application's next `Flip` does not reach `DdFlip` at all: DirectDraw calls `DdFlipToGDISurface` with FALSE and returns, the front surface still on the same memory. So the driver shows GDI's buffer on TRUE, remembers which buffer it hid, and shows that again on FALSE; the flip after that reaches `DdFlip` as usual. The first version showed GDI's buffer and ignored FALSE, and `ddtest flip` caught the host left on GDI's buffer while the application had flipped.
- **Back to GDI.** Leaving exclusive mode (`DdSetExclusiveMode`), destroying the surface whose memory is shown, `DrvDisableDirectDraw`, `DrvAssertMode(FALSE)` and `DrvDisableSurface` all show GDI's buffer again or forget the flip. The last two need no command: the mode set that follows points the host at offset 0.
- **Not done.** Stereo flips, and `DDFLIP_EVEN` and `DDFLIP_ODD` (no `DDCAPS2_CANFLIPODDEVEN` is reported, so DirectDraw does not pass them). Flips are not paced by the host: the "done" time is the faked blank, not the completion of the transfer that shows the frame, so if the host took longer than a frame to copy a full-screen buffer, an application writing the buffer it just left could tear the frame on its way out. Under TCG at 1920×1080 the host keeps up with 60 flips a second (one submit per flip in 12.11).

**Confirmed** with `ddtest flip` on QEMU 11.1 TCG at 1920×1080, checked and free builds (12.11 has the rates). The primary chain part takes the screen in exclusive mode with a chain of three, fills each buffer with its own colour and flips six times; after each flip the transfer source (read back through `VIOGPU_ESCAPE_FLUSH_CONTROL`) equalled the front surface's offset in the application's mapping, and the front held the colour of the buffer that should have come forward. Right after a flip made at the end of a blank, the flip status was pending and a lock and a colour fill of the buffer just left were refused; 40 ms later the flip was done. A host screenshot taken with colour bars flipped to the front (at offset `0x10B3000`) showed the bars. `FlipToGDISurface` put the host on offset 0; the next flip put it back on the hidden buffer, and the flips after that followed the front buffer again. The chain released while a heap buffer was shown, and exclusive mode left, the host was on offset 0. For each of YUY2, UYVY and YV12 an overlay chain of three, each buffer holding the pattern at another phase, was shown stretched to 1080×720 with a key, flipped four times and then once more with a new frame drawn into the back buffer; every composite check found 0 of 836,224 pixels wrong in both builds. `ddtest overlay` and `ddtest frames` still found 0 wrong pixels with the step 6 driver.

### 12.8 Host behaviour this relies on

**Confirmed** by reading QEMU's `hw/display/virtio-gpu.c` on its master branch on 2026-12-02 (not the 11.1 tag that is installed), and since tried on 11.1 with a nonzero offset and 41.6 MB of backing (12.4):

- `TRANSFER_TO_HOST_2D` uses the guest's `offset` directly as a byte offset into the backing, and takes successive rows at the host image's stride. A full-width transfer is one copy of `stride × height` bytes from that offset.
- The offset is not checked against the image size or the backing size; only the rectangle is checked against the resource's width and height. An offset beyond the first `width × height × 4` bytes is read like any other.
- `RESOURCE_ATTACH_BACKING` does not compare the backing's size with the resource's, so more memory than the image needs can be attached. The entry limit is 16,384.
- `RESOURCE_FLUSH` copies nothing; it tells the console which rectangle changed, during the command.

Not confirmed: what happens if a transfer runs past the end of the backing (the copy's return value is ignored in that file; the plan never does this), and that a later QEMU will not add an offset check. If one appears, flip falls back to one resource per buffer with `SET_SCANOUT`, and the overlay to compositing in a region that starts at offset 0.

### 12.9 Order of work

1. ~~Add playback and blit frame-rate workloads, so each step below has a before and after.~~ Done as `ddtest frames`; baseline in 12.11.
2. ~~Video memory block, heap, transfer source, lock tracking for off-screen surfaces, plain `DdBlt`.~~ Done; results in 12.11.
3. ~~FourCC surfaces and the converting blit.~~ Done: YUY2, UYVY and YV12, with the conversion reworked twice for speed and the display driver's free build moved to `/Oxt`; results in 12.11.
4. ~~SIMD (MMX or SSE2) versions of the routines that gain from them, starting by confirming why the keyed blit lost to DirectDraw's emulation in step 2 (12.12). Before the overlay, so that its compositing loop is written against the fast key and conversion routines.~~ Done: SSE2 key and 1:1 conversion, checked exact; under TCG they lose on the conversion, so they start off there, and on a WHPX guest they win (12.12).
5. ~~Overlay.~~ Done: one YUV overlay with or without a destination key, composited in the display driver's flush path (12.6); results in 12.11. Overlay flipping chains moved to step 6.
6. ~~Flip and the timing calls, including flipping chains of overlay surfaces.~~ Done: primary and overlay chains flip by offset, vertical-sync flips are paced by a faked 60 Hz blank, and `FlipToGDISurface` follows what XP actually calls (12.7); results in 12.11.

### 12.10 To verify

1. Which capability bits VMR-7 and the older Video Renderer need before they choose off-screen FourCC surfaces or an overlay over drawing through GDI. Test with real players in the guest.
2. ~~The floating-point and processor-feature items in 12.12. (The allocation and pitch items in 12.3 are confirmed.)~~ Confirmed (12.12).
3. ~~Whether scalar conversion is fast enough at DVD and 720p sizes.~~ Yes, on a WHPX guest: about 775 fps 1:1 and 550 fps to 1080×720 for YUY2 at 720×480, and SSE2 is 1.6 to 2.7× faster again (12.12).
4. ~~That the transfer-source trick works on QEMU 11.1 in practice.~~ Confirmed (12.4).
5. ~~Whether video through a YUY2 or YV12 surface converted by the driver beats the application converting to RGB itself on a hardware-virtualized guest.~~ Likely yes: on a WHPX guest the YUY2 path ran about 24% ahead (607.9 against 491.4 fps), where under TCG it is about 20% behind. One run of each; YV12 was not timed this way (12.11).
6. Flipping with a real full-screen DirectDraw game or player, and Alt+Tab out of and back into one. `ddtest flip` covers the calls one application makes in order; it does not cover a mode change into exclusive mode, losing surfaces on Alt+Tab, or restoring them.
7. Whether an application that writes the buffer it just flipped away from, as soon as the faked blank allows, can tear a frame the host has not finished reading (12.7). Under TCG at 1920×1080 the host keeps up with 60 flips a second; on a slower host, or at a larger mode, it may not.

### 12.11 Measurements

`ddtest frames` draws into fixed areas of the primary as fast as it can, at the current flush hold-off, and reports frames per second, the miniport's flush counters and where DirectDraw put each surface:

| Workload | Each frame |
|---|---|
| copy | Lock a 320×240 off-screen RGB surface, redraw it (flat colour and a moving bar), `Blt` it 1:1 to the primary |
| stretch | The same, stretched to 640×480 |
| key | `Blt` of a fixed 320×240 surface with a source colour key; half its columns are the key |
| fill | Colour-fill `Blt` of 320×240 |
| video | Copy one of eight synthetic 720×480 YUY2 frames into a YUY2 video-memory surface, or, if the driver offers none, convert it to RGB in the application (BT.601, scalar) into an RGB surface; then `Blt` it stretched to 1080×720 |

The application's frame rate is not what the host shows: with the hold-off, presentation is capped at one batch per clock tick, and the submit count bounds what the host saw.

**Baseline** (the stub of 9.5: no heaps, no FourCC, every surface in system memory and every blit emulated), QEMU 11.1 TCG, 1920×1080, hold-off 1 ms, balloon closed, two runs:

| Workload | Frames | ms | fps | Requests | Submits |
|---|---|---|---|---|---|
| copy | 600 | 2,078 / 2,063 | 289 / 291 | 604 | 132 / 131 |
| stretch | 600 | 5,078 / 4,719 | 118 / 127 | 609 | 316 / 303 |
| key | 600 | 938 / 891 | 640 / 673 | 602 / 601 | 61 / 58 |
| fill | 600 | 859 / 828 | 698 / 725 | 603 / 602 | 57 / 54 |
| video (converted by the application) | 200 | 8,672 / 8,281 | 23.1 / 24.1 | 217 / 215 | 217 / 215 |

Every emulated blit to the primary produced one flush request, so the screen updates whether the emulation writes through a lock (9.5) or through GDI; which of the two it uses was not checked. Copy costs about three times key because it redraws its 320×240 source every frame. Video submits one batch per frame because each frame takes longer than a tick.

The tool also reads back the primary after the copy and key workloads and counts pixels that differ from what the blit should have left (for key, the key-coloured pixels must keep what was there before). It does so before printing, because the console window can overlap the blit area.

**After step 2** (heap and `DdBlt`; every surface now in video memory, pitch `width × 4`), free build, otherwise as above, two runs; copy and key checks found 0 wrong pixels in both:

| Workload | ms | fps | Submits | Against the baseline |
|---|---|---|---|---|
| copy | 1,172 / 1,156 | 512 / 519 | 75 | 1.8× |
| stretch | 3,375 / 3,266 | 178 / 184 | 209 / 207 | 1.5× |
| key | 1,234 / 1,234 | 486 / 486 | 80 | 0.74× |
| fill | 718 / 672 | 836 / 893 | 47 / 44 | 1.2× |
| video (converted by the application into a video-memory surface) | 3,813 / 3,844 | 52.4 / 52.0 | 207 | 2.2× |

- **Build matters.** WDK checked builds are compiled without optimisation, and the blit loops now run in the display driver: with the checked build, key ran at 359 fps and fill at 526. The baseline was measured with checked drivers, but its blits ran in DirectDraw's own emulation in user mode, so the driver build should matter little there; it was not re-measured with a free build.
- **Key is slower than DirectDraw's emulation**, even with a dedicated 1:1 loop (it was 340 fps through the stretch loop). The emulation was presumed to use MMX; in fact, for this workload, it blits from a run-length encoding of the source that it caches (12.12). Whether to keep claiming `DDCAPS_COLORKEY` is open: without it, DirectDraw would do keyed blits itself through locks, as in the baseline. Decide after the SIMD step (12.12). With the compiler settings below, key ran at 582 to 686 fps over three boots, level with the emulation.

**Compiler settings.** The WDK 7.1 compiler (`cl` 15.00.30729.207) builds `fre` with `/Oxs /Oy-`, which optimises for size and keeps the frame pointer, and `chk` with `/Od /Oi`, not optimised. Since step 3 the display driver's free build uses `/Oxt` (favour speed), set with `MSC_OPTIMIZATION` in `display\sources`, and omits the frame pointer in `ddraw.c` with `#pragma optimize("y", on)`. A pragma is needed because the WDK's `i386mk.inc` appends `/Oy-` after `MSC_OPTIMIZATION`. The compiler's assembly listing confirms that `DdBlt`, into which all the blit loops are inlined, then uses EBP as an ordinary register. Measured with step 3's code before the conversion change below, free builds, one run each, hold-off 1 ms:

| Workload | `/Oxs /Oy-` fps | `/Oxt`, no frame pointer, fps | Gain |
|---|---|---|---|
| copy | 441 | 526 | 1.19× |
| stretch | 175 | 263 | 1.51× |
| key | 505 | 686 | 1.36× |
| fill | 753 | 938 | 1.25× |
| video (YUY2 surface, converted by the driver) | 27.7 | 30.7 | 1.11× |
| `ddtest yuv`, YUY2 / UYVY / YV12 to 1080×720 | 28.0 / 27.1 / 28.9 | 31.6 / 30.6 / 32.4 | 1.12× |

Runs on separate boots differ by up to about 15%: the same `/Oxt` build's key ran at 686, 673 and 582 fps on three boots (the third with the conversion change below, which does not touch the key loop), and the `/Oxs` copy and fill rows are below step 2's. So the stretch gain is clear, the key gain likely, and the rest within the noise. The other settings were left alone: link-time code generation would add little because the hot loops are in one file, and `/arch:SSE2` only changes floating-point code with this compiler, which kernel code must not use without saving the floating-point state.

**After step 3** (YUY2, UYVY and YV12 surfaces and the converting blit; 12.5, 9.5). Correctness first: `ddtest yuv` creates a 720×480 surface of each format in video memory, fills it with a pattern that covers the whole 0..255 range of each component (so the conversion has to clamp), and checks every pixel of three blits to the primary against the same integer conversion done in the application: 1:1 from the odd corner (1,1), the whole frame shrunk to 500×333, and a 320×240 part stretched to 560×420. It also checks that a partial lock lands at the right offset and copies each surface to a second one of its format before showing it. In checked and free builds, every pixel matched for all three formats, partial locks were right, and the YUY2 and UYVY copies were right. The YV12 to YV12 copy failed with `DDERR_UNSUPPORTED` without reaching the driver (its refusal path logs, and nothing was logged), so DirectDraw apparently does not pass blits between planar surfaces to the driver.

Speed, free build with `/Oxt`, hold-off 1 ms, in the order the conversion was reworked (one run each):

| Conversion | `ddtest yuv` to 1080×720, YUY2 / UYVY / YV12 fps | `frames` video fps |
|---|---|---|
| Per destination pixel, tables | 31.6 / 30.6 / 32.4 | 30.7 |
| One conversion per source pixel used (12.5) | 45.3 / 42.6 / 48.1 | 44.7 |
| The same, multiplies instead of tables, 1:1 rows by pairs | 62.1 / 58.1 / 53.7 | 57.1 |
| For comparison: the application converts to RGB, the driver stretches (`ddtest frames app`, same build and boot) | | 70.3 |

Rest of `frames` on the last build, two passes (`frames` and `frames app`): copy 541 / 548, stretch 291 / 291, key 582 / 591, fill 915 / 913 fps, all copy and key checks 0 wrong. Stretch is up from 263 because the RGB stretch now copies repeated rows too.

- **Under TCG, the YUY2 path is still about 20% behind the application converting itself.** The per-pair conversion loops compile to much the same code in the driver and in `ddtest` (both spill four or five values to the stack). The difference is in the data flow: with a YUY2 surface the frame is first copied into the surface (691 KB), then converted into the span buffer and sampled from it; the application instead converts straight into an RGB surface, which the driver's stretch samples. A real decoder writes its output into whichever surface it is given, so that copy is part of the comparison, not an artefact of the tool. Which path wins on a hardware-virtualized guest, where memory accesses are cheap and the application's conversion competes with the driver's, is 12.10 item 5.
- **Each rework was a large step under TCG** because it removed guest memory accesses, which TCG makes expensive (every access goes through its software TLB). The same changes should matter less on hardware.
- **Video** gains most, from the converted frame going into video memory and the stretch running in the driver instead of the emulation.

**After step 4** (SSE2 key and conversion, on from 256 pixels, measured before they were made to start off under TCG; 12.12), free build, one boot, hold-off 1 ms. `frames`: copy 548, stretch 315, key 767, fill 938, video 50.5 fps; copy and key checks 0 wrong. `yuv` to 1080×720, YUY2 / UYVY / YV12: 55.1 / 54.7 / 52.8 fps, against 62.1 / 58.1 / 53.7 with the scalar conversion; every check 0 wrong and the YV12 copy refused as before. Video fell from 57.1 (scalar, an earlier boot). Key is up from 582 to 686, but across boots; the same-boot comparison in 12.12 is the one to go by.

**After step 5** (the overlay, 12.6), free build, one boot, hold-off 1 ms, SSE2 off (TCG). `ddtest overlay` copies 200 YUY2 frames (720×480) into a shown overlay surface, stretched to 1080×720 with a key, and then the same frames into an off-screen YUY2 surface, each followed by a blit to the same rectangle:

| Path | ms | fps | Submits |
|---|---|---|---|
| Overlay: lock, copy, unlock | 4,922 | 40.6 | 209 |
| Off-screen surface and `DdBlt` | 3,437 | 58.1 | 207 |

- **The overlay costs more per frame under TCG**, by about 30%. Both convert the same pixels; the overlay then compares all 777,600 pixels of its rectangle with the key and copies the primary's back where they differ. Converting only where the primary holds the key, in one pass, would remove the second pass and skip converting covered pixels; not done. The overlay's value is that players of the period use it, not speed.
- **`ddtest yuv`** in the same boot, after the conversion gained its clip rectangle: every check 0 wrong, 60.9 / 46.0 / 61.5 fps for YUY2 / UYVY / YV12 to 1080×720, against 62.1 / 58.1 / 53.7 on an earlier boot. The change adds work per call, not per pixel; UYVY's drop is larger than the usual spread between boots and was not looked into.
- In the checked build the same overlay and blit loops ran at 21.0 and 25.5 fps.

**After step 6** (flipping and the timing calls, 12.7), free build, one boot, hold-off 1 ms, SSE2 off (TCG). `ddtest flip` times flips of the primary chain of three (nothing drawn between them) and of a YUY2 overlay chain of three shown stretched to 1080×720 with a key, and the timing calls:

| Measurement | Result |
|---|---|
| Primary chain, vertical sync, 120 flips | 60.9 flips/s, 120 submits |
| Primary chain, `DDFLIP_NOVSYNC`, 300 flips | 914.6 flips/s, 21 submits |
| Primary chain, `DDFLIP_INTERVAL2`, 60 flips | 30.4 flips/s |
| Overlay chain, vertical sync | 43.1 flips/s |
| Overlay chain, `DDFLIP_NOVSYNC` | 35.4 flips/s (43.9 on an earlier boot) |
| 60 × `WaitForVerticalBlank(DDWAITVB_BLOCKEND)` | 1,031 ms (17.2 ms each) |
| 2,000 × `GetScanLine` | 41 in the blank (2%), highest line 1,079 |

- **Vertical-sync flips run at the faked refresh rate**, and each reached the host as its own batch. Without vertical sync, flips are limited only by the call's own cost; the flush hold-off then merges them, so the host showed 21 of the 300 (one per clock tick, as in section 8).
- **Overlay flips are bound by compositing**, which takes longer than a frame under TCG (about 23 ms for 1080×720), so vertical sync costs them nothing. The no-sync figure below the sync one is spread between boots: the same two ran at 43.9 and 30.1 on an earlier boot, before the due time was moved to the start of the flip (12.7).
- **The blank is short**: a twenty-fifth of a frame, about 0.67 ms. Under TCG, by the time `GetVerticalBlankStatus` returns after a wait for the blank's start, it is sometimes already over. Scan-line reads landed in the blank half as often as its share of the frame; consecutive reads under TCG are not spread evenly over the frame, and this was not looked into further.
- **Other workloads unchanged.** In the same boot, `ddtest overlay`: 40.8 fps overlay, 58.9 blit, 0 wrong. `ddtest frames`: copy 533, stretch 280, key 662, fill 960, video 60.3 fps, copy and key checks 0 wrong; all within the spread between boots of step 5's figures.
- In the checked build, overlay chains flipped at 18 to 20 a second.

**On a hardware-virtualized guest** (QEMU 11.1 with WHPX; host as in section 8), free build, one boot, hold-off 1 ms, SSE2 on (`ddtest simd` in the same boot reported them on). `ddtest frames`, then `ddtest frames app`:

| Workload | fps, `frames` / `frames app` | Submits | TCG, after step 6 | Gain over TCG |
|---|---|---|---|---|
| copy | 3,209 / 2,740 | 13 / 15 | 533 | 5 to 6× |
| stretch | 1,829 / 1,917 | 22 / 21 | 280 | 6.5 to 7× |
| key | 1,923 / 2,264 | 21 / 18 | 662 | 3 to 3.4× |
| fill | 3,209 / 2,956 | 13 / 14 | 960 | 3.1 to 3.3× |
| video: YUY2 surface, converted by the driver | 607.9 | 22 | 60.3 | 10× |
| video: converted by the application (`frames app`) | 491.4 | 27 | 70.3 (step 3) | 7× |

Copy and key checks found 0 wrong pixels in both runs.

- **On this guest the driver's conversion beats the application's**, by about 24% (607.9 against 491.4 fps), the reverse of TCG, where it was about 20% behind. This answers 12.10 item 5, with a caveat: one run of each, lasting 329 and 407 ms, and the other rows differ by up to 18% between the two runs. The order is likely, the size of the gap is not.
- **Every workload runs faster than the host can be shown it.** The hold-off merged 600 frames into 13 to 22 batches, so what the user sees is set by the tick rate, not by the driver.
- Not measured on this guest: `ddtest overlay`, `ddtest flip` and `ddtest yuv`'s timings.

### 12.12 SIMD routines (step 4 of 12.9)

Everything `DdBlt` does runs on the guest CPU (12.1), and before this step it was plain C, one pixel at a time. Step 2 found one case where that loses: the 1:1 keyed blit ran at 486 fps, against 640 to 673 for DirectDraw's own emulation in user mode (12.11). Compiler settings closed most of that gap: built with `/Oxt` and without frame pointers, the same C loop ran at 582 to 686 fps over three boots (12.11), level with the emulation.

**The cause, confirmed** by disassembling the guest's `ddraw.dll` (XP SP3, with its public symbols). The emulation's blits go through a dispatch table (`JunctionBlt`); on a processor with MMX, entries of the 32-bit table are replaced from `gjunc_MMX32`, which includes an MMX keyed blit. But `ddtest frames`' key workload does not reach that loop. When the source surface carries its own source colour key (`DDRAWISURF_HASCKEYSRCBLT`, set by `SetColorKey`) and the whole surface is blitted, the emulation keeps a run-length encoding of the surface's opaque and transparent runs (`RebuildRLE_32`), rebuilt only when the surface changes, and blits by copying the opaque runs (`mmxDecodeRLE32`). The key workload's source never changes and half its columns are the key, so the emulation skips the comparison entirely and copies half the pixels. Caching, more than MMX, is its edge. A blit whose key comes from `DDBLTFX`, or of part of a surface, uses the MMX compare loop instead.

So a SIMD `vCopyKey` cannot beat the emulation on that workload by much: it still compares every pixel. The driver could keep a cache like the emulation's; see the colour-key run cache below. Not done.

**Candidates.** SIMD is worth it only where one instruction can work on several pixels without a gather:

| Routine | Before | SIMD version | Done |
|---|---|---|---|
| `vCopyKey` (1:1 source key) | Compare and store per pixel | 4 pixels a step with SSE2: mask off the X byte, compare with the key (`pcmpeqd`), `pmovmskb`; all opaque stores the source, all key stores nothing, mixed blends source and destination with and, and-not, or | `vCopyKeySse2` |
| `vConvertYuv`, 1:1 | A pixel pair per step, multiplies, a clamp table | 8 pixels a step with SSE2: widen Y, U and V to 16 bits, multiply-add the BT.601 coefficients (`pmaddwd`) to 32 bits, shift, pack to 16 bits and then to bytes with saturation, which is the clamp | `vYuvRow1Sse2`, for YUY2, UYVY and YV12 |
| `vConvertYuv`, stretched | Converts the source span 1:1 into a buffer, samples it, and copies repeated rows (12.5) | The 1:1 span conversion becomes the SIMD loop above; the sampling stays scalar | Yes, when the destination is at least as wide as the source. Shrinking stays scalar |
| `vStretch` with or without key | Nearest-neighbour gather | None: sampling is a gather, and SSE2 has no gather instruction | Not planned |
| `vFill`, `vCopy` | Plain stores; `memcpy` from `libcntpr` | 16-byte stores | Not done: low value, and the TCG results below argue against more of it |
| Overlay composite (12.6) | Converts the video into the composite region, then puts the primary's non-key pixels back with the keyed copy | The SSE2 conversion and `vCopyKeySse2`, unchanged | Yes, through the routines above |

**Rules for the SIMD code:**

- **Processor features.** Use a SIMD path only if the processor has it and the system has enabled it. `CPUID` (MMX is EDX bit 23, SSE2 EDX bit 26) shows the first but not the second: SSE also needs the system to have set CR4.OSFXSR. A display driver can import only from `win32k.sys`, so `ExIsProcessorFeaturePresent` is not available. The kernel's own feature flags are in the shared user data page, readable from kernel mode at `0xFFDF0000` on x86 (`ProcessorFeatures[PF_XMMI64_INSTRUCTIONS_AVAILABLE]`, index 10, at offset `0x274`) and reflect what the system enabled. Checked once, at `DrvEnableDriver`. **Confirmed** from XP SP3's kernel: the flag is set only when the processor has both FXSR and SSE2, which is also when the kernel uses `FXSAVE` and enables OSFXSR, and the page is mapped at that address in every process, so reading it from a display driver is safe. In the test guest the checked build logs `CPUID.1 EDX 0781abfd (SSE2 1, FXSR 1), CR4 00000698 (OSFXSR 1)` and the flag set.
- **Register state.** Kernel code must not touch the x87, MMX or XMM registers without saving them. Each SIMD blit is wrapped in `EngSaveFloatingPointState` and `EngRestoreFloatingPointState`; the buffer size is asked for once (36 bytes on XP SP3) and the buffer kept in the PDEV. **Confirmed** from XP SP3's `win32k.sys` and kernel: the Eng calls wrap `KeSaveFloatingPointState`. At passive level, where `DdBlt` runs, that saves only the x87 control word and MXCSR and resets the unit, because the calling thread's x87, MMX and XMM registers are volatile across the system call; if another thread's state is still in the unit, the kernel saves all of it (with `FXSAVE`) into that thread's area first. So XMM registers are covered. The restore must come in the same thread at the same IRQL (bugcheck `0xE7` otherwise), which holds since both are in one `DdBlt`. **Cost:** under TCG, an 8×8 keyed blit took about 0.8 ms either way, and forcing the SSE2 path on it cost 5 to 16 µs a blit more, the save and restore included. The threshold is set at 256 pixels, below which blits stay scalar; it was not tuned further, since under TCG the save is lost in the cost of the blit.
- **Alignment.** Video-memory surfaces are aligned to 4 bytes only (`dwOffscreenAlign`). Loads are unaligned (`movdqu`). `vCopyKeySse2` runs the scalar loop over the first pixels of a row until the destination is 16-byte aligned, so that its stores are aligned; the conversion only aligns its start to a pixel pair and stores unaligned.
- **Same results.** The SIMD conversion uses the integers the scalar code uses (12.5), so its output is identical and `ddtest yuv` and `ddtest frames` can still demand exact pixels. If a faster approximation (16-bit `pmulhw` products, for example) turns out to be worth it, give the checks a tolerance instead of dropping them.
- **Scalar stays.** It is the path for processors without SSE2, for small rectangles, and the reference the SIMD versions are checked against.
- **Compiler.** WDK 7.1 ships `mmintrin.h`, `xmmintrin.h` and `emmintrin.h`, so use intrinsics, not inline assembly (except for `CPUID` if needed). Checked builds are not optimised, which hurts intrinsic code most, so judge speed on free builds only, as in 12.11.

**Measuring.** Boots differ by up to about 15% (12.11), more than some of the effects here, so `ddtest simd` compares the two paths in one boot, switching them through `VIOGPU_ESCAPE_SIMD_CONTROL` (9.5). It first checks the SSE2 routines with the threshold at 0 and then the scalar ones, pixel by pixel against what the application computes: keyed blits of a sprite (an opaque block in a key border) and of a source whose key pixels are scattered and carry a nonzero X byte, whole and from an odd corner to an odd destination, plus a 3×10 blit; and for each YUV format, 1:1 from (1,1), an 11×4 blit from an odd pixel, a shrink and a stretch. Then it times each workload twice, scalar and SSE2 alternately; `ddtest simd N` multiplies the timed frame counts by N. The application's own conversion and the stock `frames` and `yuv` runs are as in 12.11.

**Correctness.** Every check found 0 wrong pixels, in checked and free builds, on both paths; `ddtest frames` and `ddtest yuv` also found none with SSE2 on.

**Results**, free build, QEMU 11.1 TCG, one boot, ms for the frames (scalar / SSE2, two passes):

| Workload | Frames | Pass 1 | Pass 2 | SSE2 fps | SSE2 against scalar |
|---|---|---|---|---|---|
| key, sprite 320×240 | 600 | 906 / 875 | 890 / 782 | 724 | 1.08× |
| key, scattered 320×240 | 600 | 922 / 1,032 | 906 / 875 | 629 | 0.95× |
| key 8×8, SSE2 forced | 6,000 | 4,937 / 4,969 | 4,781 / 4,875 | 1,219 | 0.98× |
| key 24×24, SSE2 forced | 6,000 | 5,016 / 5,125 | 4,890 / 5,204 | 1,161 | 0.95× |
| YUY2 1:1, 720×480 | 100 | 875 / 1,281 | 891 / 1,250 | 79 | 0.69× |
| YUY2 to 1080×720 | 100 | 1,453 / 1,875 | 1,469 / 1,813 | 54 | 0.79× |
| YV12 1:1, 720×480 | 100 | 890 / 1,344 | 875 / 1,359 | 73 | 0.65× |
| YV12 to 1080×720 | 100 | 1,391 / 1,937 | 1,360 / 1,937 | 51 | 0.71× |

- **Under TCG, SSE2 loses on the conversion**, by about 30%, and roughly breaks even on the key. The likely reason: TCG emulates many SSE2 instructions, multiply-adds and packs among them, through calls to helper functions (from general knowledge of QEMU, not checked in its source), while the scalar loop's integer multiplies and adds become a few host instructions each. On the sprite the SSE2 key gains a little, because most four-pixel steps are all opaque or all key and skip the blend.
- **The small blits** show that the save and restore cost little next to everything else a `Blt` costs under TCG (about 0.8 ms each).
- **Not measured on hardware** at the time. On real SSE2 hardware the conversion was expected to gain severalfold (8 pixels per handful of instructions against one pair per few dozen), but TCG could not confirm it. The results below do.

**Results on a hardware-virtualized guest**: QEMU 11.1 with WHPX (host as in section 8), free build, one boot, `ddtest simd 20`. The default frame counts suit TCG; here they finish in a few `GetTickCount` steps (15.6 ms), so `ddtest simd` takes a repeat count that multiplies them. ms for the frames (scalar / SSE2, two passes):

| Workload | Frames | Pass 1 | Pass 2 | SSE2 fps | SSE2 against scalar | Under TCG |
|---|---|---|---|---|---|---|
| key, sprite 320×240 | 12,000 | 3,281 / 3,000 | 3,250 / 2,781 | 4,151 | 1.12× | 1.08× |
| key, scattered 320×240 | 12,000 | 3,297 / 2,860 | 3,266 / 2,890 | 4,173 | 1.14× | 0.95× |
| key 8×8, SSE2 forced | 120,000 | 22,359 / 22,782 | 22,453 / 23,094 | 5,231 | 0.97× | 0.98× |
| key 24×24, SSE2 forced | 120,000 | 23,172 / 23,312 | 24,172 / 25,047 | 4,962 | 0.97× | 0.95× |
| YUY2 1:1, 720×480 | 2,000 | 2,532 / 1,000 | 2,625 / 937 | 2,065 | 2.66× | 0.69× |
| YUY2 to 1080×720 | 2,000 | 3,547 / 2,187 | 3,750 / 2,125 | 927 | 1.69× | 0.79× |
| YV12 1:1, 720×480 | 2,000 | 2,547 / 1,188 | 3,172 / 1,328 | 1,589 | 2.27× | 0.65× |
| YV12 to 1080×720 | 2,000 | 3,609 / 2,296 | 4,437 / 2,859 | 775 | 1.56× | 0.71× |

Every check found 0 wrong pixels on both paths. A run with the default counts in the same boot gave the same picture with coarser figures (2.57×, 1.39×, 1.88× and 1.43× for the four conversion rows).

- **On hardware SSE2 wins the conversion**, by 2.3 to 2.7× at 1:1 and 1.6 to 1.7× stretched; the stretch keeps its scalar sampling (table above). The key gains about 13%.
- **The save and restore cost about 4 µs a blit** (the forced 8×8 and 24×24 rows, against a `Blt` of about 0.19 ms), so a tiny blit loses about 3% to it. The 256-pixel threshold keeps those scalar; it was not tuned.
- **Scalar alone is fast enough** for video (12.10 item 3): about 775 fps for YUY2 at 720×480 1:1 and 550 fps to 1080×720.
- The YV12 rows' second pass is slower on both paths; the host is a desktop that was not kept idle, which is also why the comparison stays within one boot.

**Decided: off under TCG, on elsewhere.** `DrvEnableDriver` reads `CPUID` leaf `0x40000000`; QEMU's TCG answers `TCGTCGTCGTCG` there, and a processor without a hypervisor answers with another leaf's data or zeros, which never match. Under TCG the routines start off, and the escape can still turn them on, which is how `ddtest simd` measures them; it reports `off (TCG)` and puts the setting back afterwards. On any other system, including KVM and other hypervisors, they start on from 256 pixels. **Confirmed** on a WHPX guest (above): the checked build logs `simd: not TCG` and `CPUID.1 EDX 078bfbfd (SSE2 1, FXSR 1), CR4 000006f8 (OSFXSR 1)`, the routines start on, and they win. **Checked** in the checked build under TCG: the log says the routines start off, `ddtest simd` reports `off (TCG)`, its checks with SSE2 forced on and with the scalar routines all found 0 wrong pixels, and the setting went back to off. The free build has the same detection (only the logging is checked-only) and was not rerun.

**`DDCAPS_COLORKEY`.** The decision from 12.11 is now easier: the driver's key is level with or ahead of the emulation in `frames` (767 fps with SSE2 on, 582 to 686 scalar, against 640 to 673 for the emulation), and the emulation's only real advantage, its run-length cache, applies to whole-surface blits of unchanging sources. The recommendation is to keep claiming it; not yet decided.

**Colour-key run cache (possible follow-up, not done).** The driver could do what the emulation does: keep, for a keyed source surface, a list of its opaque runs per row, and blit by copying just those runs, with no comparison. What it would take:

- **Contents.** Per row, the start and length of each run of pixels that do not match the key (the X byte masked off). Built at the first 1:1 keyed blit from the surface, for the whole surface and the key in use, from `EngAllocMem` memory, and found through a field of the surface the driver may use (`dwReserved1` of `DD_SURFACE_GLOBAL`). The key is stored with it, and a blit with another key rebuilds it.
- **Use.** A 1:1 keyed blit from a cached surface clips the runs to the source rectangle and copies each with `memcpy`. Unlike the emulation's cache, this would serve partial blits too (sprite sheets, for example).
- **Invalidation**, the hard part, since a stale cache draws wrong pixels. The driver must drop the cache whenever the surface may have changed: on any `DdLock` of it (applications write through the mapping, so a lock is the only sign, and any lock that is not read-only has to count), on any `DdBlt` into it, and when it is destroyed or lost, which needs `DdDestroySurface`, since a new surface may later occupy the same memory. Two paths are unknown and would have to be checked before relying on the cache: GDI drawing through `GetDC` on a video-memory surface (whether DirectDraw locks it through the driver first), and whether anything else, such as a mode change, rewrites the heap without one of these callbacks.
- **Limits.** A surface whose key pixels are scattered has nearly as many runs as pixels, and the cache would cost more than comparing; stop building when a row exceeds some number of runs and keep the compare loop for that surface. The cache's memory, up to a run per two pixels, wants a cap too.
- **Gain.** Under TCG, on `frames`' key workload, it would skip the comparison and half the pixel copies, as the emulation does, so it should pass it. On hardware the SSE2 compare is already cheap, so the gain is smaller and limited to sprites with large opaque areas. It does not help the overlay (12.6), whose key is in the primary, which changes constantly.
- **Tests.** `ddtest` would have to change a cached source between blits by each path (a lock, a blit into it, `GetDC`, a new key) and demand exact pixels after each.

## 13. References

- Virtio 1.2 specification, section 4.1 (PCI transport) and section 5.7 (GPU device).
- Linux `include/uapi/linux/virtio_gpu.h` for constants and structs; `drivers/gpu/drm/virtio/` for a working guest.
- QEMU `hw/display/virtio-gpu.c` and `hw/display/virtio-vga.c` for host behaviour.
- WDK 7.1.0 display samples (`framebuf`, `mirror`) and the XPDM reference pages for the `Drv*` and `Eng*` calls.
- Open-source XPDM drivers with the same structure: the SPICE QXL driver and VirtualBox's `VBoxDisp` and miniport.
