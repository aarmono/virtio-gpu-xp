# Comparing display drivers: this driver, QXL and std VGA

First measurements of this driver against the two other ways to run an XP guest under QEMU, taken on 2 December 2026. The driver is meant for local QEMU windows (SDL or GTK), so what matters most is how quickly and smoothly a change in the guest shows up in that window. Raw drawing throughput comes second.

**Read the numbers with the test machine in mind.** The host was itself a VMware virtual machine with a virtual display adapter, reached over Remote Desktop. RDP paces that desktop at about 30 frames a second, so every screen read took 20–35 ms. Only large differences are trustworthy here. [Running it again](#running-it-again) covers repeating this on real hardware.

## Summary

- **This driver's display path is competitive.** It sends each change to QEMU as soon as it happens. QEMU reads std VGA and QXL (without a SPICE client) only on its 30 ms display refresh. On SDL this driver got single keystrokes to the window fastest.
- **Every GDI call costs this driver about 5 ms inside the guest, and that is a real problem.** A dialog-sized repaint of about 110 calls takes about half a second before the host sees anything; std VGA and QXL repaint in 34–60 ms. On GTK, where the other two show changes sooner, even a single keystroke is slower on this driver (44 ms median, against 30 for QXL and 26 for std VGA).
- In the throughput run the same calls cost about 0.8 ms each, still about 3× QXL and 170× std VGA. The latency run differs in two ways: the guest's clock ticks every 1 ms (`timeBeginPeriod(1)`, as XP media players and games commonly set), and a real window draws every update. The likely suspect is the flush path ([display/draw.c](display/draw.c), DESIGN.md section 8): every hooked call sends `IOCTL_VIOGPU_FLUSH`, and with a 1 ms tick the hold-off releases a batch to the host every millisecond. Not confirmed.
- **DirectDraw:** only this driver accelerates it. QXL's XP driver reports no DirectDraw hardware at all (everything runs in DirectDraw's software emulation), and locking the primary surface fails on both QXL and std VGA.

## What was compared

| Device | QEMU option | Guest driver |
|---|---|---|
| virtio-vga | `-device virtio-vga` | this driver, free build |
| qxl-vga | `-device qxl-vga` | Red Hat QXL 5.1.0.10018, `qxl_xp_x86.zip` from spice-space.org `download/windows/qxl/qxl-0.1-21/` (the last release with an XP build; Authenticode-signed by Red Hat) |
| std VGA | `-vga std` | the 32bpp driver already on the test image; its adapter name is blank, so which driver it is is not recorded |

VBEMP (the generic VESA driver, `vbempk\VBE30\XP2003\PNP` from a VBEMPNT collection) was tried on std VGA and left the screen black. QEMU's VBE registers showed 800×600 at 4 bpp, a planar mode that XP's `framebuf.dll` cannot draw. Its VBE 2.0 build did the same.

All runs: QEMU 11.1.0, `qemu-system-x86_64` with WHPX, `-cpu qemu64,-svm`, 1 GB, XP SP3 at 1024×768×32. Each device has its own driver on one guest disk, `vm\xp-bench.qcow2`, and every run is a throwaway (`-snapshot`) boot.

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

## Results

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

1. Find where this driver's ~5 ms per GDI call goes. Compare the miniport's flush counters (`IOCTL_VIOGPU_FLUSH_CONTROL`) in the latency run with and without `timeBeginPeriod(1)`, and try the hold-off at 0 and at a few milliseconds.
2. Repeat the latency runs on the real machine to resolve the single-change rows, where the differences here are within the screen-read interval.
3. For a finer view than screen reads give, timestamp in QEMU's own display code (its `-trace` events for the UI) instead of reading the screen.
