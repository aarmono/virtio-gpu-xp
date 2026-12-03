# Comparing display drivers: this driver, QXL and std VGA

Measurements of this driver against the two other ways to run an XP guest under QEMU, taken on 2 December 2026. The driver is meant for local QEMU windows (SDL or GTK), so what matters most is how quickly and smoothly a change in the guest shows up in that window. Raw drawing throughput comes second.

The same benchmarks ran on two hosts:

- **Physical host** (the main results): Xeon E5-1620 v3, Windows 10 Pro 22H2, Radeon RX 580 driving a local 1920×1080 60 Hz display at 100% scaling. The probe read the screen every 16.7 ms, one refresh.
- **VMware host** (the first run): a VMware virtual machine with a virtual display adapter, reached over Remote Desktop. RDP paced that desktop at about 30 frames a second, so every screen read took 18–35 ms, and WHPX ran nested inside VMware. Its std VGA and QXL numbers are far higher than on bare metal; see [std VGA and QXL under WHPX on bare metal](#std-vga-and-qxl-under-whpx-on-bare-metal).

## Summary

On the physical host:

- **This driver is fastest at getting a single change to an SDL window**: a keystroke in 13 ms median, a scroll or full-screen redraw in 18 ms, against 24–150 ms for QXL and std VGA. It is the only device that shows a 60 frame-a-second animation at close to 60 frames a second in SDL; QEMU reads std VGA and QXL (without a SPICE client) only on its 30 ms display refresh, so they top out near 33.
- **On GTK it is slower than the others for single changes** (30 ms for a keystroke, against 19 for QXL and 27 for std VGA), though only by a refresh or so. Its own SDL figures show the guest is not the cause: the extra time is in how QEMU's GTK window presents virtio-gpu.
- **GDI calls still cost this driver about 1 ms each in the SDL latency run.** A dialog-sized repaint of about 110 calls spends 108 ms in the guest and reaches the window in 118 ms, against about 60 ms for QXL and std VGA. Under GTK the same repaint spends 41 ms in the guest (62 ms to the window, close to the others). On the VMware host it was about 5 ms a call. Why SDL and GTK runs differ in the guest is not known.
- **Throughput: this driver leads every workload but text and lines.** For copies, full-screen updates, readback and DirectDraw it runs 11–94× std VGA and 4–30× QXL, except the screen-to-screen scroll, where it is level with QXL.
- **std VGA and QXL are slow whenever they draw much into video memory**: a full-screen update takes std VGA 120 ms in the guest. Under WHPX on bare metal the guest's video memory behaves as if uncached; this driver never draws into video memory and is unaffected. See [below](#std-vga-and-qxl-under-whpx-on-bare-metal).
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
| key | one character (one `TextOut`) |
| repaint | 40 strings, 20 fills and 50 lines: about 110 GDI calls, like a dialog repainting |
| scroll | an 800×600 area moved up one line, then one new line of text |
| full | the whole screen from an application buffer (`SetDIBitsToDevice`) |
| anim | a 320×240 animation paced at 60 frames a second, 200 frames |

Before each trial the guest writes `S id n` to COM1. QEMU passes that over a TCP serial port to [scripts/latency.cs](scripts/latency.cs) on the host, which timestamps it on arrival. A second thread of that program copies the marker's pixels out of the QEMU window on screen in a tight loop and timestamps the first time it sees marker `n`. The difference is the latency. It includes the guest's drawing, the driver, QEMU, the SDL or GTK window, and the host compositor. The guest also reports how long it spent drawing each trial (the "guest" column).

GTK zooms virtio-gpu's screen to fit its window by default (QEMU does that for devices that take the host's size hints), so the GTK runs use `zoom-to-fit=off` to show every device 1:1.

### Throughput

`gfxbench [width height] [seconds] [passes]` runs ten workloads flat out, each for 5 seconds, three passes; the tables give medians. A VNC client on the host ([scripts/vncmarker.cs](scripts/vncmarker.cs)) counted how many of the frames drawn reached QEMU's display. That count turned out to say little: QEMU's VNC server sends at most one update per 30 ms, so every device showed about 30 frames a second.

## Results on the physical host

### Latency (milliseconds, median / 90th percentile, 40 trials each)

| Trial | this driver, SDL | QXL, SDL | std VGA, SDL | this driver, GTK | QXL, GTK | std VGA, GTK |
|---|---|---|---|---|---|---|
| key | **13.4** / 25 | 23.6 / 38 | 29.7 / 42 | 30.4 / 35 | **19.4** / 29 | 27.4 / 32 |
| repaint | 118 / 150 | **60.3** / 95 | 63.1 / 77 | 61.6 / 69 | 53.6 / 62 | **53.2** / 61 |
| scroll | **18.3** / 28 | 26.3 / 39 | 97.7 / 119 | 29.2 / 37 | **24.3** / 37 | 83.3 / 98 |
| full | **17.8** / 24 | 82.6 / 112 | 149 / 185 | **29.9** / 38 | 71.3 / 86 | 115 / 131 |
| anim, median latency | **15.0** | 21.1 | 35.5 | **15.1** | 34.6 | 30.3 |
| anim, frames shown per second | **58.8** | 33.5 | 31.3 | 57.0 | **58.8** | 56.7 |

Time the guest spent drawing, median milliseconds (SDL run / GTK run):

| Trial | this driver | QXL | std VGA |
|---|---|---|---|
| key | 4.3 / 2.5 | 0.3 / 0.2 | 0.2 / 0.2 |
| repaint | 108 / 41 | 34 / 22 | 30 / 26 |
| scroll | 7.5 / 5.3 | 1.3 / 1.2 | 65 / 55 |
| full | 7.1 / 6.1 | 52 / 40 | 120 / 88 |
| anim, per frame | 3.4 / 1.1 | 4.6 / 2.9 | 10.6 / 8.5 |

Every key, repaint, scroll and full trial was seen in the window. The screen was read every 16.7 ms in every run, so differences below about 10 ms are noise. The host compositor adds up to one refresh to every device alike. Raw results: `vm\bench\real-latency\` (not in the repository).

### Throughput (frames per second in the guest; operations per second in brackets where a frame is several calls)

Medians of three 5-second passes for every device.

| Workload | this driver | QXL | std VGA |
|---|---:|---:|---:|
| text (40 `TextOut` a frame) | 109 (4,367) | 134 (5,338) | **181 (7,219)** |
| fill (20 64×64 `PatBlt`) | **198 (3,959)** | 148 (2,959) | 115 (2,305) |
| lines (50 one-pixel lines) | 78.8 (3,938) | 58.9 (2,948) | **275 (13,728)** |
| scroll (800×600 screen-to-screen copy) | **965** | 946 | 22.1 |
| blit (320×240 from memory) | **2,018** | 388 | 124 |
| fullscreen (`SetDIBitsToDevice`, 1024×736) | **1,247** | 41.0 | 13.2 |
| readback (256×256 screen to memory) | **3,969** | 156 | 349 |
| DirectDraw blit, 320×240 | **2,111** | 390 (emulated) | 123 (emulated) |
| DirectDraw stretch to 640×480 | **1,566** | 378 (emulated) | 31.0 (emulated) |
| DirectDraw primary lock, full screen written | **1,382** | lock fails | lock fails |

Raw results: `vm\bench\real-throughput\`.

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

This driver draws into ordinary guest memory and never maps video memory, so it is unaffected. For XP under WHPX on a physical Windows machine, the physical-host tables are what a user sees. Under KVM on Linux, which normally ignores the guest's choice of memory type for this kind of memory, std VGA and QXL probably behave more like the VMware column; not measured.

Raw results: `vm\bench\probe\`.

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
3. **Latency:**

   ```powershell
   .\scripts\latency.ps1                      # all three devices, SDL and GTK, 40 trials
   .\scripts\latency.ps1 -Vga virtio -Ui sdl  # one combination
   ```

   About 3½ minutes per combination. QEMU's window is made topmost at (40, 40). The desktop must stay unlocked and visible for the whole run, because the probe reads the screen. Output: `vm\bench\latency-<time>\summary.md`, plus one CSV of raw events per run.
4. **Throughput:** `.\scripts\bench.ps1` (headless, about 5 minutes per device).

On a real machine, check before trusting small differences:

- **The screen-read interval.** Each summary ends with "captures N in M ms (X ms each)". On a local console with a real GPU it should be close to one refresh period or better. If it is much worse, the latencies are only as fine as that interval.
- **Display scaling at 100%.** At other settings the window no longer shows the guest pixel for pixel, and the probe cannot read the marker.
- **The host compositor adds up to one refresh period**, the same for every device. A higher-refresh monitor shrinks it.

### Next steps

1. Find where this driver's per-call GDI cost goes: about 1 ms a call in the SDL latency run on the physical host, 0.4 ms under GTK, and about 5 ms on the VMware host. Compare the miniport's flush counters (`IOCTL_VIOGPU_FLUSH_CONTROL`) in the latency run with and without `timeBeginPeriod(1)`, and try the hold-off at 0 and at a few milliseconds.
2. Find what QEMU's GTK window adds for virtio-gpu: 11–17 ms on every single change against SDL. std VGA and QXL show no such gap.
3. Confirm the uncached-video-memory explanation for std VGA and QXL from inside the guest (time the same copy into video memory mapped cached and uncached), or measure them under KVM.
4. For a finer view than screen reads give, timestamp in QEMU's own display code (its `-trace` events for the UI) instead of reading the screen.
