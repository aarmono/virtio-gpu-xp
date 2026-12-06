# Comparing display drivers: this driver, QXL and std VGA

Measurements of this driver against the two other ways to run an XP guest under QEMU, taken on 2, 3 and 5 December 2026. The driver is meant for local QEMU windows (SDL or GTK), so what matters most is how quickly and smoothly a change in the guest shows up in that window. Raw drawing throughput comes second.

The same benchmarks ran on two hosts:

- **Physical host** (the main results): Xeon E5-1620 v3, Windows 10 Pro 22H2, Radeon RX 580 driving a local 1920×1080 60 Hz display at 100% scaling. The probe read the screen every 16.7 ms, one refresh.
- **Linux host** (5 December, with KVM): Ryzen 7 6800H, Ubuntu 24.04 with GNOME 46 on Wayland, QEMU 8.2.2. See [Results on the Linux host](#results-on-the-linux-host).
- **VMware host** (the first run): a VMware virtual machine with a virtual display adapter, reached over Remote Desktop. RDP paced that desktop at about 30 frames a second, so every screen read took 18–35 ms, and WHPX ran nested inside VMware. Its std VGA and QXL numbers are far higher than on bare metal; see [std VGA and QXL under WHPX on bare metal](#std-vga-and-qxl-under-whpx-on-bare-metal).

## Summary

On the physical host:

- **This driver is fastest at everything in an SDL window**: a keystroke in 15 ms median, a scroll or full-screen redraw in 19–21 ms and a dialog-sized repaint in 27 ms, against 26–150 ms for QXL and std VGA. It is the only device that shows a 60 frame-a-second animation at close to 60 frames a second in SDL; QEMU reads std VGA and QXL (without a SPICE client) only on its 30 ms display refresh, so they top out near 33.
- **On GTK it is fastest at the repaint, full-screen redraws and the animation's latency, but slower for a keystroke** (25 ms, against 19 for QXL and std VGA), and level with QXL on a scroll. Its own SDL figures show the guest is not the cause. The extra time is in how QEMU's GTK window presents virtio-gpu: GTK paints a change at its next frame, about one refresh after SDL would ([details](#gtk-against-sdl)).
- **A dialog-sized repaint used to be slow because of the trips to the host and the miniport, not GDI.** In the first run on this host, the repaint of about 110 calls took 108 ms in the guest and 118 ms to reach an SDL window, against about 60 ms for QXL and std VGA. Two fixes followed (DESIGN.md section 8):
  - **Fewer batches.** With the guest's clock at 1 ms ticks, the flush hold-off let a batch go to the host every millisecond, and under SDL each stalled the guest about 1.25 ms while QEMU presented the window. A hold-off that grows during a burst brought the repaint to 80 ms ([details](#the-flush-hold-off-and-the-repaint)).
  - **No IOCTL per call.** Each call's `EngDeviceIoControl` to the miniport cost about 190 µs. The display driver now leaves its rectangle in shared memory while a batch is pending. The repaint now takes 3–6 ms in the guest and reaches the window in 22–27 ms under SDL and 26–30 ms under GTK, ahead of QXL and std VGA, with single changes unchanged ([details](#the-per-call-ioctl-and-the-shared-slots)).
- **Throughput: this driver now leads every workload**, at 6–140× QXL and 28–280× std VGA. The shared slots made the small-call workloads (text, fill, lines) 50–100× faster than before ([table](#throughput-frames-per-second-in-the-guest-operations-per-second-in-brackets-where-a-frame-is-several-calls)).
- **std VGA and QXL are slow whenever they draw much into video memory**: a full-screen update takes std VGA 120 ms in the guest. Under WHPX on bare metal the guest's video memory behaves as if uncached; this driver never draws into video memory and is unaffected. See [below](#std-vga-and-qxl-under-whpx-on-bare-metal).
- **QEMU's interrupt controller setting matters for this driver.** On a Windows 10 host QEMU emulates the guest's local APIC itself, and every IOCTL then costs five exits to it (176 µs). With `-machine kernel-irqchip=on`, Hyper-V emulates the APIC instead. The IOCTL then takes 28 µs, this driver's drawing time in the guest drops to a fifth, and changes reach an SDL window 1.5–6 ms sooner, at about 30% of small-call GDI throughput ([details](#where-the-ioctls-time-goes)).
- **On the Linux host (KVM) this driver leads every trial in QEMU's window directly**, with a keystroke in 1.5 ms and a full-screen redraw in 3.1 ms under SDL. In what GNOME shows, it leads the keystroke and full-screen trials but loses its repaint and scroll lead under GTK, because those reach the window in two parts ([details](#results-on-the-linux-host)).
- **DirectDraw:** only this driver accelerates it. QXL's XP driver reports no DirectDraw hardware at all (everything runs in DirectDraw's software emulation), and locking the primary surface fails on both QXL and std VGA.

## What was compared

| Device | QEMU option | Guest driver |
|---|---|---|
| virtio-vga | `-device virtio-vga` | this driver, free build |
| qxl-vga | `-device qxl-vga` | Red Hat QXL 5.1.0.10018, `qxl_xp_x86.zip` from spice-space.org `download/windows/qxl/qxl-0.1-21/` (the last release with an XP build; Authenticode-signed by Red Hat) |
| std VGA | `-vga std` | the 32bpp driver already on the test image; its adapter name is blank, so which driver it is is not recorded |

VBEMP (the generic VESA driver, `vbempk\VBE30\XP2003\PNP` from a VBEMPNT collection) was tried on std VGA and left the screen black. QEMU's VBE registers showed 800×600 at 4 bpp, a planar mode that XP's `framebuf.dll` cannot draw. Its VBE 2.0 build did the same.

All runs, on both hosts: QEMU 11.1.0, `qemu-system-x86_64` with WHPX, `-cpu qemu64,-svm`, 1 GB, XP SP3 at 1024×768×32. Each device has its own driver on one guest disk, `vm\xp-bench.qcow2` (the same file on both hosts), and every run is a throwaway (`-snapshot`) boot.

## Method

[tools/gfxbench](tools/gfxbench/gfxbench.c) runs in the guest and uses only GDI and DirectDraw, never this driver's private escapes, so any display driver can run it. Each frame ends by drawing a marker: a 128×8 strip of black and white cells near the top left of the screen that encodes the workload and a frame number, with a check byte so that a strip read half-drawn is rejected. Results go to COM1.

### Latency in a local window

`gfxbench latency` runs trials from a quiet screen, 60–160 ms apart:

| Trial | What it draws |
|---|---|
| key | one character (one `TextOut`; from the Linux port on, drawn in memory next to the marker and put on screen with one `BitBlt`, see below) |
| repaint | 40 strings, 20 fills and 50 lines: about 110 GDI calls, like a dialog repainting |
| scroll | an 800×600 area moved up one line, then one new line of text |
| full | the whole screen from an application buffer (`SetDIBitsToDevice`) |
| anim | a 320×240 animation paced at 60 frames a second, 200 frames |

Before each trial the guest writes `S id n` to COM1. QEMU passes that over a TCP serial port to [scripts/latency.cs](scripts/latency.cs) on the host, which timestamps it on arrival. A second thread of that program copies the marker's pixels out of the QEMU window on screen in a tight loop and timestamps the first time it sees marker `n`. The difference is the latency. It includes the guest's drawing, the driver, QEMU, the SDL or GTK window, and the host compositor. The guest also reports how long it spent drawing each trial (the "guest" column).

**The marker shares the change's GDI call where the change is one call** (key, full and anim; gfxbench since the Linux port). Before, every trial drew its marker as a call of its own after the change. This driver sends the first update after idle at once and holds anything drawn right after it until the hold-off ends (DESIGN.md section 8), so the change and the marker reached QEMU as two batches about 1.4 ms apart, and the host timed the marker. That added the hold-off to this driver's figures, and in a window that presents each batch as its own frame (GTK, or SDL through Xwayland) the marker appeared a frame after the change. QXL and std VGA were unaffected: QEMU picks up their whole screen on its refresh. Repaint and scroll are several calls anyway, and their marker still follows the last one, which is when the change is complete. Inside the call the marker is the last thing written. std VGA's driver copies into the video memory QEMU shows, top row first, so a marker in a full-screen call's top rows showed 60 ms before the rest of the screen. So full and anim put their marker in the screen's bottom-right corner, and the anim's 320×240 frame moved there too. Before each trial type gfxbench writes `SPOT dx dy` to COM1, and the probes then read the marker that far from where they found it. Key's character sits left of the marker, in rows that end with the marker's. The Windows tables above were taken before this change.

GTK zooms virtio-gpu's screen to fit its window by default (QEMU does that for devices that take the host's size hints), so the GTK runs use `zoom-to-fit=off` to show every device 1:1.

### Throughput

`gfxbench [width height] [seconds] [passes]` runs ten workloads flat out, each for 5 seconds, three passes; the tables give medians. A VNC client on the host ([scripts/vncmarker.cs](scripts/vncmarker.cs)) counted how many of the frames drawn reached QEMU's display. That count turned out to say little: QEMU's VNC server sends at most one update per 30 ms, so every device showed about 30 frames a second.

## Results on the physical host

### Latency (milliseconds, median / 90th percentile, 40 trials each)

| Trial | this driver, SDL | QXL, SDL | std VGA, SDL | this driver, GTK | QXL, GTK | std VGA, GTK |
|---|---|---|---|---|---|---|
| key | **15.0** / 19 | 26.2 / 41 | 27.9 / 41 | 25.0 / 33 | **18.9** / 31 | 19.4 / 24 |
| repaint | **27.1** / 46 | 60.1 / 98 | 63.4 / 75 | **25.8** / 33 | 49.3 / 62 | 35.8 / 44 |
| scroll | **20.9** / 27 | 25.6 / 40 | 112 / 129 | 27.8 / 34 | **24.7** / 34 | 71.4 / 81 |
| full | **18.9** / 26 | 85.1 / 106 | 150 / 174 | **29.5** / 38 | 71.3 / 101 | 107 / 119 |
| anim, median latency | **10.6** | 18.5 | 36.6 | **15.4** | 28.4 | 26.9 |
| anim, frames shown per second | **58.8** | 33.2 | 31.7 | 55.5 | 56.1 | **59.7** |

Time the guest spent drawing, median milliseconds (SDL run / GTK run):

| Trial | this driver | QXL | std VGA |
|---|---|---|---|
| key | 3.9 / 1.5 | 0.3 / 0.2 | 0.2 / 0.2 |
| repaint | 5.8 / 2.9 | 38 / 22 | 30 / 19 |
| scroll | 5.8 / 4.5 | 1.3 / 1.2 | 81 / 56 |
| full | 7.4 / 6.7 | 51 / 41 | 123 / 87 |
| anim, per frame | 2.9 / 1.2 | 4.2 / 3.2 | 8.6 / 8.8 |

Every key, repaint, scroll and full trial was seen in the window. The screen was read every 16.7 ms in every run, so differences below about 10 ms are noise. The host compositor adds up to one refresh to every device alike. These tables are from the current driver: a flush hold-off of 1 ms growing to 8 ms during a burst, and the shared slots on. Raw results: `vm\bench\current-latency\` (not in the repository).

The first run on this host, with the driver before both fixes (a fixed 1 ms hold-off and an IOCTL per call), had this driver's repaint at 118 / 150 ms under SDL and 61.6 / 69 under GTK, with 108 and 41 ms in the guest; the next two sections show how each fix got from there to here. Its other figures for this driver were within about 5 ms of the table above, except the GTK key at 30.4. QXL and std VGA ran the same drivers in both runs and agreed within about 10 ms, except std VGA's scroll (97.7 then, 112 now, under SDL; 83.3 then, 71.4 now, under GTK) and its GTK repaint (53.2 then, 35.8 now): run-to-run variation of that size is possible for any device. Raw results of that run: `vm\bench\real-latency\`.

### The flush hold-off and the repaint

The latency mode calls `timeBeginPeriod(1)`, so the guest's clock ticks every millisecond and the miniport's 1 ms hold-off (DESIGN.md section 8) let a batch of flushes go to the host about once a millisecond. Two things make each batch expensive:

- **QEMU shows every flush at once under SDL.** Its SDL 2D code (`ui/sdl2-2d.c`) uploads the rectangle and calls `SDL_RenderPresent` inside the update callback, on QEMU's main thread with the global lock held. GTK only queues a redraw (`gtk_widget_queue_draw_area`) and paints later. std VGA and QXL are only read on QEMU's 30 ms display refresh, so their drawing never causes a present.
- **Under WHPX, every guest exit needs that lock.** The guest's timer interrupts, its reads of the ACPI timer (`QueryPerformanceCounter`), the completion interrupt and the next notification all wait while the main thread presents.

`gfxbench latency` now reports the miniport's flush counters per trial, and takes the hold-off (and its burst cap, below) as arguments; `scripts\latency.ps1 -HoldOff ... -BurstMax ...` sweeps them. With a fixed hold-off under SDL (repaint trial, medians; batches and rectangles per repaint):

| Hold-off | Batches | Rectangles | Guest ms | To the window, ms | key, to the window | anim, frames shown per second |
|---:|---:|---:|---:|---:|---:|---:|
| 0 (off) | 111 | 111 | 186 | 194 | 15.1 | 59.7 |
| 1 ms | 30.5 | 57.6 | 84.5 | 99.6 | 14.6 | 60.0 |
| 8 ms | 4.8 | 13.5 | 51.5 | 71.3 | 26.1 | 50.6 |
| 16 ms | 3.2 | 8.9 | 45.8 | 74.3 | 38.6 | 33.0 |

- **The cost is per batch.** Fitted to these four runs, each batch costs about 1.25 ms of guest time and each extra rectangle in a batch almost nothing, on top of about 45 ms of drawing. std VGA and QXL spend 30–34 ms in the guest on the same repaint.
- **A fixed longer hold-off is no answer.** It holds back the end of every small change: the key, scroll and full trials reach the window 10–25 ms later at 8 ms and 16 ms, and the animation loses frames.

So the hold-off now grows during a burst: 1 ms after the first batch, then twice the last window while requests keep arriving, up to a cap, and back to 1 ms once a window catches nothing. Same driver build, cap 1 ms (the old fixed behaviour) against 8 ms (the default) and 16 ms:

| | SDL, cap 1 | SDL, cap 8 | SDL, cap 16 | GTK, cap 1 | GTK, cap 8 | GTK, cap 16 |
|---|---:|---:|---:|---:|---:|---:|
| repaint, to the window | 121 | **80.1** | 78.7 | 65.4 | **59.1** | 71.4 |
| repaint, guest | 114 | **57.8** | 52.5 | 41.4 | **31.4** | 36.4 |
| repaint, batches | 37.3 | 8.4 | 7.7 | 16.4 | 5.9 | 6.9 |
| key, to the window | 15.9 | 12.5 | 13.6 | 23.0 | 24.4 | 28.3 |
| scroll, to the window | 22.1 | 20.2 | 21.4 | 32.8 | 37.8 | 32.4 |
| full, to the window | 16.5 | 18.8 | 16.5 | 32.0 | 33.4 | 31.5 |
| anim, frames shown per second | 58.2 | 60.3 | 58.5 | 45.8 | 44.3 | 48.8 |

- **The repaint is a third faster to the window under SDL** and its guest time halves. Under GTK it improves by less, to within about 6 ms of QXL and std VGA (53–54 ms in the first run).
- **Single changes and the animation are unchanged** within the 16.7 ms screen-read interval: each of them sends two batches, and the second goes out after the first 1 ms window as before.
- **A 16 ms cap gains nothing more** under SDL and was slower under GTK, so 8 ms is the default.
- GTK's animation showed 44–49 frames a second in all three runs of this session, against 57 in the main run, including with the old behaviour; that is run-to-run variation in the GTK window, not the cap.

The SDL repaint was still about 20 ms behind QXL and std VGA, mostly in what looked like the guest's drawing (about 45 ms against 30–34); the next section finds it was the IOCTL. Raw results: `vm\bench\holdoff-sdl\` (fixed hold-off, driver before the change, now kept as `vm\xp-bench-holdoff1.qcow2`) and `vm\bench\burst\`.

### The per-call IOCTL and the shared slots

That remaining guest time turned out to be the display driver's call into the miniport, not the drawing. `ddtest calls` times 20,000 calls of each kind in the guest (microseconds a call, hold-off 1 ms, burst cap 8 ms):

| Call | Default tick | 1 ms tick |
|---|---:|---:|
| `ExtEscape` the display driver answers itself (`QUERYESCSUPPORT`) | 0.8 | 1.4 |
| `ExtEscape` passed on to the miniport with `EngDeviceIoControl` (flush control, read only) | 183 | 211 |
| 1×1 `PatBlt` into a memory bitmap (GDI only) | 0.3 | 0.2 |
| 1×1 `PatBlt` on the screen, flush by IOCTL | 193 | 214 |
| 1×1 `PatBlt` on the screen, flush into a shared slot | 1.0 | 1.3 |

- **GDI and the display driver cost about a microsecond a call; the IOCTL costs about 190.** It is the same with nothing to flush, so the time is in the path from `EngDeviceIoControl` through videoprt to the miniport and back, not in the flush. [Where the IOCTL's time goes](#where-the-ioctls-time-goes) below finds it is the IRP's completion: an APC that XP's APIC HAL requests with a self-IPI, which costs five exits to QEMU's user-space APIC.
- At 110 calls a repaint that is at least 21 ms of what the hold-off tables above counted as drawing. Skipping it saved more than that (51 ms of guest time under SDL, 29 under GTK, below), probably because an IOCTL also waits whenever QEMU's main thread is busy presenting an earlier batch; not measured.

So the display driver now skips the IOCTL while the miniport is busy anyway: once a batch is in flight or the hold-off is running, it leaves its rectangle in one of four slots in shared memory, and the miniport collects them when it next submits (DESIGN.md section 8, step 7). The first change after idle still goes by IOCTL, so it reaches the host at once. `gfxbench latency` and `latency.ps1 -Shared 0,1` turn the slots off and on. Medians in milliseconds; where two figures are given they are two runs of the same setting (the first slots-off SDL run lost the window and is left out):

| | SDL, slots off | SDL, slots on | GTK, slots off | GTK, slots on |
|---|---:|---:|---:|---:|
| repaint, to the window | 78.1 | **21.8**, 22.9 | 55.5, 58.9 | **30.0**, 30.2 |
| repaint, guest | 56.2 | **5.3**, 5.2 | 32.4, 31.6 | **3.0**, 3.2 |
| repaint, batches | 8.8 | 3.6, 3.0 | 6.0, 5.9 | 2.8, 3.0 |
| key, to the window | 15.2 | 15.1, 13.2 | 23.9, 24.2 | 29.0, 23.0 |
| scroll, to the window | 22.0 | 16.8, 16.9 | 25.1, 29.5 | 28.6, 24.4 |
| full, to the window | 17.3 | 18.0, 18.3 | 29.6, 30.4 | 30.3, 28.4 |
| anim, median latency | 8.8 | 15.9, 20.4 | 12.5, 7.7 | 27.0, 18.5 |
| anim, frames shown per second | 54.6 | 60.3, 48.8 | 59.7, 43.4 | 60.3, 60.0 |

- **The repaint now reaches an SDL window in 22 ms and a GTK window in 30 ms**, against 53–63 ms for QXL and std VGA in the main run. The guest spends about 5 ms on its 110 calls, and the batches drop to three.
- **Single changes are unchanged**, as expected: each sends its first rectangle by IOCTL before anything is in flight.
- **The animation figures vary from run to run with the slots on or off** (median latency 7.7–27 ms, 43–60 frames a second shown). Every frame sends two batches in both settings, so the slots do nothing there; the spread is the phase between the guest's 60 Hz pacing, the host's refresh and the screen reads.

Raw results: `vm\bench\shared\`, `vm\bench\shared-sdl2\` and `vm\bench\shared-gtk2\`. The driver before this change is kept as `vm\xp-bench-burst.qcow2`.

### Where the IOCTL's time goes

`ddtest ioctl` reads the time stamp counter at each step of an escape that reaches the miniport: in ddtest, in `DrvEscape`, at `HwStartIO`'s entry and exit, and after `EngDeviceIoControl` returns. It then times single operations in a loop inside `HwStartIO`. The guest runs XP's ACPI uniprocessor APIC HAL (`acpiapic_up`, halaacpi). Two settings were measured; times are medians in microseconds, from 2,000 calls:

- **QEMU's default.** On a Windows 10 host with machine `pc`, QEMU 11.1 keeps the local APIC in QEMU (`apic` in `info qom-tree`), and its kvmvapic option ROM patches the HAL's TPR accesses.
- **`-machine kernel-irqchip=on`.** Hyper-V emulates the APIC instead (`whpx-apic`).

| Step | Default | Hyper-V APIC |
|---|---:|---:|
| User mode to `DrvEscape` | 2.3 | 2.7 |
| `EngDeviceIoControl` to `HwStartIO` | 1.1 | 2.7 |
| In `HwStartIO` | 0.2 | 0.3 |
| **`HwStartIO` back to the display driver** | **170** | **21** |
| Display driver back to user mode | 1.9 | 1.6 |
| Whole call | 176 | 28 |
| *Single operations, each:* | | |
| `VideoPortGetCurrentIrql` (a TPR read in this HAL) | 0.00 | 0.28 |
| Spin lock taken and dropped (TPR writes) | 0.05 | 1.1 |
| `VideoPortQueryPerformanceCounter` (ACPI PM timer port) | 12.3 | 12.5 |
| MMIO read of a virtio register | 16.5 | 17.0 |
| Port read (VGA 0x3CC) | 12.3 | 12.0 |

The 1 ms tick changed nothing. `-trace memory_region_ops_*` over 20,000 calls shows the same five exits to QEMU for every call in the default setting, and none in the second:

1. An ICR read.
2. An ICR write of `0x4003D`: a self-IPI at vector 0x3D, the HAL's APC vector.
3. Another ICR read.
4. A write to kvmvapic's port 0x7E, the ROM's report that the IRQL fell below a pending interrupt.
5. An EOI write.

That is the IRP's completion. `EngDeviceIoControl` sends a threaded IRP, and `IoCompleteRequest` finishes it in a special kernel APC on the calling thread, which this HAL requests by sending an interrupt to its own processor.

- **The IRQL changes are not the cost.** kvmvapic's patching works under WHPX, so TPR accesses cost almost nothing in the default setting. They cost 0.3–1 µs with Hyper-V's APIC, which appears to intercept them rather than shadow the TPR in hardware.
- **An exit to QEMU costs 12–17 µs here.** In the default setting the five APIC exits and the interrupt they deliver take about 170 µs, so the APIC exits cost more than a plain register read.
- **`-machine kernel-irqchip=on` cuts the IOCTL from 176 to 28 µs** and a pointer move by IOCTL in proportion. QEMU's WHPX documentation says the Hyper-V interrupt controller is off by default on Windows 10 hosts. It booted, installed the driver and ran these tests in three boots here. QEMU warned once per boot, "Ignoring request for interrupt vector 0", which is probably the PIC's interrupts that the Hyper-V APIC cannot take. The benchmarks with it are in [the next section](#with-the-apic-in-hyper-v-kernel-irqchipon).
- **KVM should not show this** (not measured). KVM's APIC is in the kernel, so none of these accesses goes to QEMU.
  - On Intel, FlexPriority or APICv handles TPR accesses without an exit. APIC-register virtualization serves the ICR reads, and virtual-interrupt delivery handles the EOI. That leaves one APIC-write exit for the ICR write, handled in the kernel.
  - On AMD without AVIC, kvmvapic patches the TPR accesses. The ICR and EOI exits are handled in the kernel at a few microseconds each.

Raw results: `vm\bench\ioctl-probe\` (`ddtest ioctl` output and the device-access traces).

### With the APIC in Hyper-V (`kernel-irqchip=on`)

Every device was run again with QEMU's default APIC and with `-machine kernel-irqchip=on` (`latency.ps1` and `bench.ps1 -QemuArgs`). This driver is the current build, including the pointer moves without the IOCTL. Latency in milliseconds, median / 90th percentile, with the guest's own drawing time in brackets:

| Trial | SDL, default | SDL, Hyper-V APIC | GTK, default | GTK, Hyper-V APIC |
|---|---|---|---|---|
| key | 15.9 / 21 (3.1) | **14.4** / 20 (**0.3**) | 31.3 / 46 (1.5) | 30.1 / 39 (0.1) |
| repaint | 24.3 / 34 (4.0) | **18.0** / 25 (**2.2**) | 38.8 / 56 (2.8) | 36.4 / 50 (1.6) |
| scroll | 20.5 / 25 (4.9) | **17.9** / 23 (**0.6**) | 30.2 / 46 (4.1) | 34.1 / 46 (0.5) |
| full | 20.6 / 25 (6.0) | **19.1** / 23 (**1.1**) | 36.7 / 51 (6.2) | 36.2 / 49 (1.0) |
| anim, median latency (per-frame guest time) | 12.6 (3.1) | 15.0 (0.3) | 23.3 (1.0) | 19.8 (0.2) |
| anim, frames shown per second | 59.7 | 60.3 | 51.9 | 50.1 |

Throughput of this driver in frames per second in the guest, medians of three passes. QXL and std VGA are left out because they changed by less than 10% on every workload:

| Workload | Default | Hyper-V APIC | Change |
|---|---:|---:|---:|
| text | 7,771 | 5,459 | −30% |
| fill | 10,164 | 7,798 | −23% |
| lines | 7,645 | 5,119 | −33% |
| scroll | 6,070 | 5,987 | −1% |
| blit | 13,620 | 12,909 | −5% |
| fullscreen | 3,317 | 3,237 | −2% |
| readback | 21,723 | 20,375 | −6% |
| DirectDraw blit | 14,310 | 12,938 | −10% |
| DirectDraw stretch | 5,520 | 5,356 | −3% |
| DirectDraw primary lock | 2,263 | 2,290 | +1% |

- **The guest's drawing time drops to a fifth or less**: 0.3 ms instead of 3.1 for a keystroke under SDL, 1.1 instead of 6.0 for a full-screen redraw. This was the open question from the latency run, why a keystroke took this driver 3–4 ms in the guest against 0.2–0.3 for QXL and std VGA. It was not the drawing: it was the exits to QEMU's APIC. Not measured, but a likely reason they cost milliseconds and not microseconds: QEMU's user-space APIC needs QEMU's global lock, which the main thread holds while it presents a frame, so every interrupt the guest takes during a present waits for it.
- **The SDL window shows changes 1.5–6 ms sooner**, the repaint most (24.3 to 18.0 ms). The animation's median went from 12.6 to 15.0 ms at the same 60 frames a second. That is within the frame phase seen between runs before.
- **Under GTK the gain is lost in the noise.** This driver's GTK trials here were 2–13 ms slower than in the [main run](#latency-milliseconds-median--90th-percentile-40-trials-each) in both settings, so the APIC is not the cause. std VGA's GTK trials were 3–13 ms slower too, with a driver that has not changed. QXL's were within 2 ms, apart from its animation.
- **Small GDI calls lose about 30% of their throughput.** IRQL changes become Hyper-V intercepts (about 1 µs a spin lock, from 0.05), and each text, fill or line call pays a few of them in GDI and win32k. The large workloads barely change. This driver still leads every workload by the same wide margin.
- **QXL and std VGA**: within run-to-run variation of the [main run](#latency-milliseconds-median--90th-percentile-40-trials-each), apart from std VGA under GTK: 8–13 ms slower on the key, repaint, scroll and full trials (for example, a key in 27.4 ms against 19.4), the same slowdown as this driver's GTK runs above. Their guest times did not change, so their drawing does not wait on these APIC exits the way this driver's does.

For a local window, `-machine kernel-irqchip=on` is the better setting for this driver on a Windows host: everything a user sees gets faster, at the cost of GDI throughput the screen cannot show anyway. It has not been tested beyond these boots (hibernation, long sessions, other guests). The first attempt at this driver's SDL runs in both settings found no marker in the window. Captures of the window during the same workload showed it 1:1 and readable, and a second attempt worked in both settings, so the cause was probably something on the host's screen.

Raw results: `vm\bench\irqchip-throughput-default\`, `vm\bench\irqchip-throughput-on\`, `vm\bench\irqchip-latency-default\` (GTK), `vm\bench\irqchip-latency-default-sdl\`, `vm\bench\irqchip-latency-on\` (GTK, QXL and std VGA) and `vm\bench\irqchip-latency-on-sdl\`. The bench disk before the driver update is kept as `vm\xp-bench-shared.qcow2`.

### GTK against SDL

This driver's single changes reach a GTK window 7–16 ms later than an SDL window, while QXL and std VGA show no such gap. To find where, `latency.ps1` ran with QEMU's `virtio_gpu_cmd_res_flush` and `gd_update` trace events and `-msg timestamp=on`. The probe now writes its wall-clock start to its CSV, so each trial lines up with QEMU's trace. Medians in milliseconds, default APIC, one run of 40 trials each:

| Trial | Window | Start to last flush | Last flush to on screen | Total |
|---|---|---:|---:|---:|
| key | SDL | 4.8 | **10.6** | 15.3 |
| key | GTK | 2.9 | **20.3** | 23.1 |
| repaint | SDL | 9.2 | **11.6** | 23.3 |
| repaint | GTK | 6.0 | **28.4** | 35.5 |
| scroll | SDL | 8.9 | **10.5** | 19.8 |
| scroll | GTK | 6.0 | **19.3** | 24.9 |
| full | SDL | 7.1 | **12.4** | 19.7 |
| full | GTK | 7.0 | **24.2** | 31.5 |

The animation is left out: its frames come too close together to pair each one with its flush.

- **The gap is all after the flush.** The guest and the device take the same time in both windows. QEMU calls GTK's `gd_update` in the same microsecond as each `RESOURCE_FLUSH`, so QEMU adds nothing on the way either.
- **GTK takes about one refresh longer to show it.** From QEMU's source:
  - SDL's `sdl2_2d_update` copies the change into its texture and presents at once, with vsync off. The compositor shows it at the next refresh, about 11 ms here.
  - GTK's `gd_update` only queues a redraw, which GTK paints at its next frame-clock tick. The compositor shows that a refresh later still, about 20–28 ms here.
- **QXL and std VGA have no gap because nothing is pushed for them.** QEMU reads them on its refresh timer:
  - The timer runs every 30 ms under SDL; GTK sets it to the monitor's period (16 ms here, which the trace shows).
  - The faster reads under GTK make up for GTK's later paint. This driver pushes every flush, so it gains nothing from the timer, and only SDL shows its changes at once.
- **`-display gtk,gl=on` does not help**: 20–25 ms from the last flush, in the same run of trials.
- **The driver cannot close the gap.** The wait is in QEMU's GTK window after the flush has arrived. For the lowest latency with this driver, use SDL.

This session's GTK totals were close to the main run's apart from the repaint (35.5 against 25.8). The slower GTK runs [above](#with-the-apic-in-hyper-v-kernel-irqchipon) were in the same afternoon that the host's screen locked at least once. A locked screen cannot be read, so every trial comes back unseen; `latency.ps1` now refuses to start then.

Raw results: `vm\bench\gap-gtk\`, `vm\bench\gap-sdl\` and `vm\bench\gap-gl-gtk\` (each with QEMU's trace).

### Throughput (frames per second in the guest; operations per second in brackets where a frame is several calls)

Medians of three 5-second passes for every device. "This driver" is the current build, with the shared flush slots ([below](#the-per-call-ioctl-and-the-shared-slots)); the column before it is the build the latency tables above were taken with.

| Workload | this driver, before the slots | this driver | QXL | std VGA |
|---|---:|---:|---:|---:|
| text (40 `TextOut` a frame) | 109 (4,367) | **7,794 (311,769)** | 134 (5,338) | 181 (7,219) |
| fill (20 64×64 `PatBlt`) | 198 (3,959) | **9,936 (198,728)** | 148 (2,959) | 115 (2,305) |
| lines (50 one-pixel lines) | 78.8 (3,938) | **7,751 (387,543)** | 58.9 (2,948) | 275 (13,728) |
| scroll (800×600 screen-to-screen copy) | 965 | **6,110** | 946 | 22.1 |
| blit (320×240 from memory) | 2,018 | **13,238** | 388 | 124 |
| fullscreen (`SetDIBitsToDevice`, 1024×736) | 1,247 | **3,311** | 41.0 | 13.2 |
| readback (256×256 screen to memory) | 3,969 | **21,594** | 156 | 349 |
| DirectDraw blit, 320×240 | 2,111 | **13,855** | 390 (emulated) | 123 (emulated) |
| DirectDraw stretch to 640×480 | 1,566 | **5,409** | 378 (emulated) | 31.0 (emulated) |
| DirectDraw primary lock, full screen written | 1,382 | **2,279** | lock fails | lock fails |

Throughput runs at the default guest tick, so most of these frames are merged before the host sees them (DESIGN.md section 8); the guest figure is how fast an application can draw, not how many frames reach the window. Raw results: `vm\bench\real-throughput\` and `vm\bench\shared-throughput\`.

### std VGA and QXL under WHPX on bare metal

On the physical host, std VGA's throughput is 20–230× lower than on the VMware host, and QXL's up to 10× lower on the workloads that touch video memory most, while this driver runs 2–3.5× faster. These checks were made with std VGA, headless, frames per second in the guest. On the physical host each figure is one 2-second pass; the VMware row is its single 1-second pass.

| Run | text | scroll | fullscreen | readback |
|---|---:|---:|---:|---:|
| VMware host, WHPX | 5,500 | 4,086 | 3,004 | 9,659 |
| physical host, WHPX, VNC attached | 179 | 22.3 | 12.4 | 337 |
| physical host, WHPX, no display at all (`-display none`, no VNC) | 167 | 22.2 | 13.0 | 350 |
| physical host, WHPX, `-cpu qemu64,-svm,-mtrr` | 179 | 21.8 | 12.7 | 365 |
| physical host, TCG | 521 | 517 | 278 | 2,546 |

- **It is not the display.** With nothing reading the screen the numbers do not change. (QEMU's WHPX code has no dirty-page tracking and marks all of video memory dirty whenever the display is refreshed, but that costs host time, not guest time.)
- **It is not guest writes trapping to QEMU.** QEMU maps std VGA's video memory (`vga.vram`, at 0xfd000000) into the guest as RAM, and a trace of device writes while the guest drew showed no VGA accesses.
- **It is specific to the hypervisor.** The same guest on the same host runs 3–21× faster under TCG.
- **Reads are slow too.** Reading 256 KB back runs at about 90 MB/s, against 670 MB/s under TCG and 2.5 GB/s on the VMware host. That is the speed of uncached memory.

The likely cause: XP maps a display adapter's video memory as uncached device memory, as it does for any PCI memory range, and Hyper-V on bare metal honours that, so every access std VGA and QXL make to video memory is uncached. Nested inside VMware, the outer hypervisor's own mapping most likely overrode it. Hiding MTRRs from the guest changed nothing, which points at the page attributes rather than the MTRRs, though WHPX may not pass that CPU flag on. Not confirmed from inside the guest.

This driver draws into ordinary guest memory and never maps video memory, so it is unaffected. For XP under WHPX on a physical Windows machine, the physical-host tables are what a user sees. std VGA and QXL are just as slow under KVM on the AMD Linux host (std VGA: 13.9 fullscreen and 31.9 scroll frames a second; [Linux results](#results-on-the-linux-host)). KVM on AMD keeps the guest's memory type, so this fits the same explanation.

Raw results: `vm\bench\probe\`.

## Results on the Linux host

Taken on 5 December 2026 on an AMD Ryzen 7 6800H (Radeon 680M), Ubuntu 24.04, GNOME 46 on Wayland, driving a 1920×1080 60 Hz TV over HDMI at 100% scaling. QEMU 8.2.2 (Ubuntu's) with KVM, `-machine pc -cpu qemu64,-svm`, 1 GB, a copy of the Windows hosts' bench disk with this driver updated to the free build of commit fad1cf5 (from CI). The latency runs use gfxbench from commit f0b866b, whose key, full and anim trials draw their marker inside the change's own GDI call ([above](#latency-in-a-local-window)), so those three can't be compared directly with the Windows tables. Repaint, scroll and every throughput workload are unchanged. The scripts were the Python ports ([On a Linux host](#on-a-linux-host)). Raw results are in `vm/bench/linux-latency-2/`, `linux-latency-screencast-gtk-2/`, `linux-latency-screencast-sdl-2/` and `linux-throughput/` (not in the repository).

- **This driver leads every latency trial when QEMU's window is read directly**, by 3–30×: a keystroke reaches an SDL window in 1.5 ms and a full-screen redraw in 3.1 ms, against 16 and 41–94 ms for QXL and std VGA. It shows a 60 fps animation at 60 fps in both SDL and GTK.
- **In what GNOME shows (screencast), it leads keystrokes and full-screen redraws**: 15–16 ms under SDL, 2–8× faster than QXL and std VGA. Under GTK it takes 28–30 ms, a smaller lead (key 27.6 against 32–35 ms). Its repaint and scroll arrive as two batches (the first right away, the rest after the 1 ms hold-off), and the screencast records the second late (see the `screencast` note [below](#on-a-linux-host)). That puts its GTK repaint level with QXL and std VGA and its GTK scroll behind QXL's.
- **Throughput is 1.2–3× the Windows physical host's**, and 17–725× QXL's and std VGA's. The two hosts' CPUs differ, so this doesn't isolate KVM.
- **std VGA and QXL are as slow under KVM here as under WHPX**: std VGA spends 76–80 ms of guest time on a full-screen update and 62 ms on a scroll. That is what an uncached mapping of their video memory would give (see [std VGA and QXL under WHPX on bare metal](#std-vga-and-qxl-under-whpx-on-bare-metal)); KVM on AMD keeps the guest's memory type for that mapping.
- **The fixed driver runs with KVM's in-kernel interrupt controller.** Builds before fad1cf5 bugchecked with 0xD1 at boot under KVM unless QEMU ran with `-machine kernel-irqchip=split`.

### Latency, QEMU's window read directly (milliseconds, median / 90th percentile, 40 trials each)

Read through X11 about 1,500 times a second, with QEMU on Xwayland (`--capture window`). This leaves out the compositor, which adds up to one refresh (16.7 ms) to every device alike.

| Trial | this driver, SDL | QXL, SDL | std VGA, SDL | this driver, GTK | QXL, GTK | std VGA, GTK |
|---|---|---|---|---|---|---|
| key | **1.5** / 1.7 | 15.9 / 29 | 15.9 / 27 | **2.7** / 3.5 | 10.9 / 17 | 10.5 / 18 |
| repaint | **4.1** / 5.7 | 41.0 / 54 | 38.1 / 48 | **8.3** / 20 | 34.1 / 51 | 32.9 / 47 |
| scroll | **3.4** / 3.8 | 20.6 / 27 | 76.4 / 89 | **5.5** / 6.1 | 13.0 / 19 | 77.4 / 86 |
| full | **3.1** / 3.4 | 41.3 / 53 | 94.2 / 103 | **5.8** / 6.9 | 38.1 / 44 | 94.6 / 110 |
| anim, median latency | **1.3** | 12.7 | 16.0 | **3.6** | 11.8 | 12.1 |
| anim, frames shown per second | **60.3** | 33.5 | 33.2 | **60.3** | 59.4 | 33.8 |

Time the guest spent drawing, median milliseconds (SDL run / GTK run):

| Trial | this driver | QXL | std VGA |
|---|---|---|---|
| key | 0.4 / 1.2 | 0.2 / 0.2 | 0.3 / 0.4 |
| repaint | 0.8 / 2.1 | 27 / 18 | 18 / 20 |
| scroll | 1.2 / 1.9 | 0.7 / 0.8 | 62 / 62 |
| full | 1.6 / 2.4 | 21 / 21 | 76 / 80 |
| anim, per frame | 0.4 / 0.3 | 2.3 / 2.3 | 7.8 / 8.1 |

Every key, repaint, scroll and full trial was seen. This driver sent the key, full and anim changes to QEMU as one batch each, and the repaint and scroll as two (2.0–2.4 on average). QEMU updates std VGA's and QXL's window only on its 30 ms display refresh under SDL, so they show about 33 fps there. std VGA's GTK animation varied between runs as the animation moved: 57.6 fps with the old gfxbench (animation at 64,64), 47.0 with an intermediate build (at the top-left corner), and 33.8 with this one (bottom-right corner). This was not investigated.

### Latency as GNOME shows it (milliseconds, median / 90th percentile, 40 trials each)

Recorded through Mutter's ScreenCast (`--capture screencast`), with QEMU on native Wayland: GTK by default, SDL with `SDL_VIDEODRIVER=wayland`. The stream delivers frames one or two refreshes apart, so these numbers are coarse, and a change made in two parts reads about 30 ms late ([details](#on-a-linux-host)).

| Trial | this driver, SDL | QXL, SDL | std VGA, SDL | this driver, GTK | QXL, GTK | std VGA, GTK |
|---|---|---|---|---|---|---|
| key | **14.9** / 15 | 36.1 / 49 | 42.0 / 55 | **27.6** / 28 | 35.1 / 41 | 32.2 / 41 |
| repaint | **53.4** / 60 | 75.8 / 93 | 56.2 / 73 | **65.0** / 74 | 65.3 / 89 | 68.7 / 87 |
| scroll | **16.9** / 58 | 44.4 / 56 | 116 / 134 | 68.2 / 75 | **37.6** / 43 | 116 / 136 |
| full | **16.4** / 17 | 69.1 / 75 | 130 / 145 | **29.6** / 30 | 60.1 / 65 | 136 / 154 |
| anim, median latency | **28.6** | 41.4 | 48.7 | **41.1** | 44.6 | 60.6 |
| anim, frames shown per second | **43.4** | 33.5 | 32.3 | 42.2 | **43.7** | 40.1 |

The animation's latencies hardly vary within a run (this driver's GTK median 41.1, p90 41.3): the guest's 60 fps pacing locks to the stream's frame timing, so they shift from run to run by up to a refresh. A run with the old gfxbench had this driver's GTK key at 55.2 and full at 59.1: its separately drawn marker went to QEMU in a second batch and was recorded a frame late.

### Throughput on the Linux host (frames per second in the guest; operations per second in brackets where a frame is several calls)

Medians of three 5-second passes, headless, gfxbench from before the marker change (its throughput workloads are unchanged). Raw results: `vm/bench/linux-throughput/`.

| Workload | this driver | QXL | std VGA |
|---|---:|---:|---:|
| text (40 `TextOut` a frame) | **16,206 (648,243)** | 156 (6,253) | 204 (8,177) |
| fill (20 64×64 `PatBlt`) | **18,571 (371,424)** | 171 (3,427) | 123 (2,461) |
| lines (50 one-pixel lines) | **13,468 (673,417)** | 155 (7,728) | 357 (17,823) |
| scroll (800×600 screen-to-screen copy) | **16,461** | 951 | 31.9 |
| blit (320×240 from memory) | **30,274** | 443 | 133 |
| fullscreen (`SetDIBitsToDevice`, 1024×736) | **10,079** | 48.8 | 13.9 |
| readback (256×256 screen to memory) | **53,845** | 99.2 | 196 |
| DirectDraw blit, 320×240 | **34,160** | 441 (emulated) | 133 (emulated) |
| DirectDraw stretch to 640×480 | **8,966** | 436 (emulated) | 32.0 (emulated) |
| DirectDraw primary lock, full screen written | **2,626** | lock fails | lock fails |

## Results on the VMware host

These are the first run's numbers. Its screen reads were 18–35 ms apart, and its std VGA and QXL figures do not hold on bare metal ([above](#std-vga-and-qxl-under-whpx-on-bare-metal)).

### Latency (milliseconds, median / 90th percentile, 40 trials each)

| Trial | this driver, SDL | QXL, SDL | std VGA, SDL | this driver, GTK | QXL, GTK | std VGA, GTK |
|---|---|---|---|---|---|---|
| key | **37.8** / 52 | 48.9 / 63 | 51.3 / 67 | 43.7 / 55 | 30.3 / 40 | **25.6** / 51 |
| repaint | **537** / 777 | 60.3 / 137 | 45.8 / 65 | **551** / 744 | 41.9 / 62 | 33.7 / 50 |
| scroll | 36.8 / 62 | 51.9 / 75 | 52.2 / 79 | 41.8 / 61 | 36.2 / 46 | 35.5 / 97 |
| full | 43.2 / 56 | 67.2 / 139 | 46.3 / 69 | 42.5 / 57 | 53.4 / 138 | 28.0 / 68 |
| anim, median latency | 22.5 | 35.6 | 38.8 | 26.7 | 25.9 | 28.1 |
| anim, frames shown per second | 28.5 | 27.1 | 28.7 | 29.5 | 31.6 | 28.4 |

Time the guest spent drawing, median milliseconds:

| Trial | this driver | QXL | std VGA |
|---|---|---|---|
| key | 9.6–10.3 | 0.2 | 0.1 |
| repaint | 518–534 | 5.5–7.8 | 0.4 |
| scroll | 20.0–22.2 | 0.2 | 0.4 |
| full | 10.7–13.8 | 2.9–3.2 | 0.8–0.9 |
| anim, per frame | 10.0–10.4 | 0.4–0.5 | 0.2 |

Every trial was seen in the window except in the anim runs; how many of their 200 frames could be seen is bounded by the screen-read rate. The host read the screen every 18–35 ms, so differences below about 15 ms are noise, and the anim frame rates measure the capture more than the devices.

### Throughput (frames per second in the guest; operations per second in brackets where a frame is several calls)

| Workload | this driver | QXL | std VGA |
|---|---:|---:|---:|
| text (40 `TextOut` a frame) | 31.7 (1,269) | 97.6 (3,904) | 5,500 (220,017) |
| fill (20 64×64 `PatBlt`) | 57.9 (1,159) | 276 (5,527) | 6,363 (127,257) |
| lines (50 one-pixel lines) | 23.2 (1,160) | 74.0 (3,698) | 5,600 (279,986) |
| scroll (800×600 screen-to-screen copy) | 296 | 1,006 | 4,086 |
| blit (320×240 from memory) | 608 | 1,663 | 8,038 |
| fullscreen (`SetDIBitsToDevice`, 1024×736) | 518 | 415 | 3,004 |
| readback (256×256 screen to memory) | 1,182 | 597 | 9,659 |
| DirectDraw blit, 320×240 | 614 | 1,640 (emulated) | 6,969 (emulated) |
| DirectDraw stretch to 640×480 | 559 | 1,580 (emulated) | 1,322 (emulated) |
| DirectDraw primary lock, full screen written | 718 | lock fails | lock fails |

The throughput mode does not call `timeBeginPeriod`, so the guest's clock ticked at its default rate (about 64 a second) for every device; the latency mode sets 1 ms. The std VGA column is a single 1-second pass (the other two are medians of three 5-second passes), so treat it as approximate.

## Running it again

Everything below is in the repository except the guest disk, the XP ISO and the QXL download.

1. **Build** the free configuration: `build.cmd fre`.
2. **Make the bench disk.** Unpack `qxl_xp_x86.zip` and run

   ```powershell
   .\scripts\bench-setup.ps1 -QxlDir <folder with qxl.inf, qxl.cat, qxl.sys, qxldd.dll>
   ```

   It copies `vm\xp.qcow2` to `vm\xp-bench.qcow2`, installs the free build of this driver on virtio-vga and QXL on qxl-vga, and shuts the guest down cleanly after each (about ten minutes). std VGA keeps whatever driver `vm\xp.qcow2` already has, so check that it runs 32bpp first. Run it again with `-Force` after a driver change you want to measure.

   It also sets the driver's tuning switch (DESIGN.md 6.3). Without it, a free build refuses `-HoldOff`, `-BurstMax` and `-Shared`, and ddtest's bench, calls, stress, pointer, ioctl and simd modes. A bench disk made before the switch existed doesn't have it set. Run `-Force` again, or boot the disk with `-Persist` and call `Enable-DriverTuning` before installing the new build.
3. **Latency:**

   ```powershell
   .\scripts\latency.ps1                      # all three devices, SDL and GTK, 40 trials
   .\scripts\latency.ps1 -Vga virtio -Ui sdl  # one combination
   .\scripts\latency.ps1 -Vga virtio -Ui sdl -BurstMax 1,8  # this driver's flush hold-off, fixed and growing
   .\scripts\latency.ps1 -Vga virtio -Ui sdl -Shared 0,1    # this driver's shared flush slots, off and on
   ```

   About 3½ minutes per combination. QEMU's window is made topmost at (40, 40). The desktop must stay unlocked and visible for the whole run, because the probe reads the screen. Output: `vm\bench\latency-<time>\summary.md`, plus one CSV of raw events per run.
4. **Throughput:** `.\scripts\bench.ps1` (headless, about 5 minutes per device).
5. **Other QEMU settings:** both scripts take `-QemuArgs`, which is added to every boot. For example, `-QemuArgs '-machine kernel-irqchip=on'` puts the APIC in Hyper-V. `latency.ps1 -GtkOptions gl=on` adds options to `-display gtk`. With `-QemuArgs '-msg timestamp=on -trace virtio_gpu_cmd_res_flush'` QEMU's trace (`vm\test\trace.log`) can be lined up with the probe's CSV through its `# clock` line.

On a real machine, check before trusting small differences:

- **The screen-read interval.** Each summary ends with "captures N in M ms (X ms each)". On a local console with a real GPU it should be close to one refresh period or better. If it is much worse, the latencies are only as fine as that interval.
- **Display scaling at 100%.** At other settings the window no longer shows the guest pixel for pixel, and the probe cannot read the marker.
- **The host compositor adds up to one refresh period**, the same for every device. A higher-refresh monitor shrinks it.

### On a Linux host

`scripts/bench.py`, `latency.py`, `stress.py` and `bench-setup.py` are the same scripts for QEMU with KVM on Linux, with `scripts/testlib.py` in place of `testlib.ps1` (also a command for driving the guest by hand: `python3 scripts/testlib.py start|run|key|text|screenshot|log|stop`). They were ported on an Ubuntu 24.04 host (GNOME 46 on Wayland, QEMU 8.2.2) and need:

- Python 3.8 or later. PyGObject and GStreamer's `pipewiresrc` are needed only for `--capture screencast`, and PyGObject is used to keep GNOME from locking the screen during a latency run.
- QEMU with its SDL and GTK windows (`qemu-system-x86` and `qemu-system-gui` on Ubuntu), and read-write access to `/dev/kvm` (otherwise the scripts fall back to TCG).
- The guest's programs, which still build only on Windows. Pass the folder with the free build's files as `--bin` (or set `VIOGPU_BIN`). An unpacked `viogpu-xp-fre` artifact from GitHub Actions works: `gfxbench.exe` and `ddtest.exe` are in its `debug/` folder. Without `--bin` and without build output in the tree, the scripts use what is already on the stick (`vm/test/share`) and say how old it is.
- The guest disks from the Windows host, copied in binary mode. A copy that turns CRLF into LF ruins a qcow2 image and every `.exe`, `.sys` and `.dll`; `qemu-img check` then reports thousands of corruptions and the guest finds no boot disk.

```
python3 scripts/bench.py                                      # throughput, headless
python3 scripts/latency.py                                    # all three devices, SDL and GTK
python3 scripts/latency.py --vga virtio --ui sdl --shared 0,1
python3 scripts/stress.py
python3 scripts/bench-setup.py --qxl-dir vm/drivers/qxl-xp/x/xp/x86 --bin <free build>
```

The options are the PowerShell scripts' (`--vga virtio,qxl`, `--hold-off 1,8`, `--burst-max`, `--shared`, `--trials`, `--qemu-args`, `--gtk-options`, and so on). Output goes to the same folders in the same formats, so summaries compare directly. Each summary has one more line, naming the host, the accelerator and how the window was read.

What differs from the Windows runs:

- **KVM instead of WHPX.** KVM handles the guest's APIC in the kernel, which is what `-machine kernel-irqchip=on` did for WHPX. The IOCTL's exits to QEMU's APIC (see [Where the IOCTL's time goes](#where-the-ioctls-time-goes)) should not happen here.
- **How the window is read** (`latency.py --capture`). Windows has one way to read what is on screen. GNOME on Wayland has none that keeps up, so there are three:
  - `window`, the default under Wayland, reads QEMU's own window through X11, about 1,500 times a second. QEMU then runs on Xwayland (the script sets `SDL_VIDEODRIVER=x11` and `GDK_BACKEND=x11`; SDL uses X11 by default anyway). It sees a change as soon as QEMU hands it to the X server, so it leaves out the compositor, which the Windows numbers include. On a GTK window on this host, a screencast of the same window saw each change 14 ms later (median, 13–16 ms at p90), one refresh. Compare its numbers with each other, not with the Windows tables. The window can be covered while it runs.
  - `screen`, the default in an X11 session (such as "Ubuntu on Xorg"), reads the screen through X11 as the Windows probe did. It includes the compositor. Leave the screen alone while it runs: the window is asked to stay on top.
  - `screencast` records the monitor through Mutter's ScreenCast API. It shows what GNOME shows, with QEMU on its own default backends (GTK on native Wayland). GNOME 46 sends a frame only when the screen changes, and its rate limiter drops some of them: on this 60 Hz screen, frames came one or two refreshes apart, so a 60 fps animation showed at 40–45 fps at most. A change can show up a refresh or more late, and outliers of 50 ms or more occur. A change that reaches the window in two parts a millisecond or two apart (this driver's repaint and scroll, below) suffers most: GNOME shows the parts in consecutive frames, and the stream sends the first and often drops the second, so it records the complete change about 30 ms after GNOME showed it. The "captures" line of a screencast run counts only the frames GNOME sent, so it is not a frame rate.
- **Display scaling must be 100%**, as on Windows, and `--capture screencast` needs QEMU's window on the monitor it records (the primary, or `--monitor HDMI-1`).

### Next steps

1. ~~Find where this driver's per-call GDI cost goes in the latency run.~~ Done: it was the flush round trips, each stalling the guest while QEMU presents (see [above](#the-flush-hold-off-and-the-repaint)). The rest of the gap was the IOCTL per call, now skipped while a batch is pending (see [the shared slots](#the-per-call-ioctl-and-the-shared-slots)). The IOCTL's 190 µs is now [explained](#where-the-ioctls-time-goes): the IRP's completion APC, five exits to QEMU's APIC. Still open: how much of each batch's 1.25 ms is SDL's present and how much the round trip itself, and the repaint on the VMware host (about 5 ms a call there, not measured since).
2. ~~Run the full three-device latency comparison again with the current driver.~~ Done ([above](#latency-milliseconds-median--90th-percentile-40-trials-each)). ~~Still open from it: a keystroke takes 3.9 ms in the guest under SDL and 1.5 under GTK, against 0.2–0.3 for QXL and std VGA, for one `TextOut` and its two flushes.~~ That was the exits to QEMU's APIC: 0.3 ms with `kernel-irqchip=on` ([details](#with-the-apic-in-hyper-v-kernel-irqchipon)).
3. ~~Find what QEMU's GTK window adds for virtio-gpu: 7–11 ms on every single change against SDL. std VGA and QXL show no such gap.~~ Done: GTK paints a change about one refresh later than SDL, after the flush has reached QEMU's GTK code ([details](#gtk-against-sdl)).
4. Confirm the uncached-video-memory explanation for std VGA and QXL from inside the guest (time the same copy into video memory mapped cached and uncached). Under KVM on an AMD host they are as slow as under WHPX ([Linux results](#results-on-the-linux-host)); an Intel host, where KVM may override the guest's memory type, is untested.
5. For a finer view than screen reads give, timestamp in QEMU's own display code (its `-trace` events for the UI) instead of reading the screen.
6. Decide whether to recommend `-machine kernel-irqchip=on` for this driver in the README. First test it further: hibernation and resume, a long session, `-M q35,pic=off` (which QEMU's documentation suggests), and what the "interrupt vector 0" warning drops.
7. Measure the IOCTL under KVM, where the APIC exits should be handled in the kernel or not happen at all.
