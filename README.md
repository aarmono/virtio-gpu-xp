# virtio-gpu display driver for Windows XP

An XPDM display driver that runs a 32-bit Windows XP guest on QEMU's `virtio-vga` device. XP draws with GDI's software routines into a RAM framebuffer; the driver tracks what changed and pushes it to the host over virtio-gpu.

It is a hobby-grade driver that has only been run in one test guest. It is unsigned, and nobody has reviewed it for security.

## What works

- Desktop at 32bpp in any size from 640×480 to 1920×1200.
- Dirty-rectangle updates, sent asynchronously and batched at most once per guest clock tick.
- Hardware cursor for monochrome, colour and alpha shapes. Cursors that invert the screen (the text I-beam) are drawn black with a white outline instead.
- Host-driven resize: resize the QEMU window and the guest desktop follows.
- DirectDraw with direct access to the primary surface, a 24 MB off-screen heap in guest memory, and colour fill, copy, stretch and source-colour-key blits done by the driver. YUY2, UYVY and YV12 video surfaces, converted to RGB and scaled by the driver when blitted. One overlay from such a surface, with or without a destination colour key, composited by the driver into a separate copy of the screen that the host shows instead of the desktop while the overlay is up. Page flipping, including flipping chains of overlay surfaces, is planned (DESIGN.md section 12).
- Full-screen text consoles, hibernate and resume, and the bugcheck screen.

Not supported: 3D, 8bpp and 16bpp modes, more than one monitor, XP x64.

[DESIGN.md](DESIGN.md) has the design, a status table in section 1.1, and notes on what testing showed.

## Components

| Path | Builds | What it is |
|---|---|---|
| `miniport\` | `viogpu.sys` | Video miniport: virtio transport, queues, modes, flush, cursor |
| `display\` | `viogpud.dll` | GDI display driver: surface, drawing hooks, pointer, DirectDraw |
| `tools\viogpusvc\` | `viogpusvc.exe` | Resize helper, started at logon |
| `tools\drvinst\` | `drvinst.exe` | Installs the driver in the guest without the hardware wizard; `drvinst <inf> <hardware id>` installs another display driver |
| `tools\gfxbench\` | `gfxbench.exe` | Display benchmark any XP display driver can run: throughput, and `gfxbench latency` for time to the QEMU window. Used by `scripts\bench.ps1` and `scripts\latency.ps1`; see [BENCHMARKS.md](BENCHMARKS.md) |
| `tools\ddtest\` | `ddtest.exe` | DirectDraw test: draws a striped block through a locked primary surface; `ddtest burst` hammers lock and unlock; `ddtest paths` draws GDI lines and shapes to check their dirty rectangles; `ddtest bench` times three workloads with the flush hold-off off and on; `ddtest frames` times DirectDraw blits and video playback and checks the blits' pixels (`ddtest frames app` makes the application convert the video even when the driver offers YUY2 surfaces); `ddtest yuv` checks the driver's YUY2, UYVY and YV12 conversion pixel by pixel and times it; `ddtest simd [repeat]` checks the driver's SSE2 key and conversion routines against its scalar ones and times both in one boot (pass a repeat of 10 or more under hardware virtualization, where the default counts finish too quickly to time); `ddtest overlay` shows YUY2, UYVY and YV12 overlays, checks the composited screen pixel by pixel after each change, and times frames through an overlay (use 1920×1080); `ddtest source` shows a video-memory surface by moving the transfer source (checked display driver only) |
| `inc\` | | Private IOCTLs shared by the drivers and the helper |
| `scripts\` | | Guest management and test helpers: PowerShell for a Windows host, and Python ports of the test library and benchmark scripts for a Linux host |

## Requirements

- **Windows Driver Kit 7.1.0** (7600.16385.1), the last kit that targets XP. `build.cmd` and `scripts\vm.ps1` look for it at `D:\WinDDK\7600.16385.1`, then `C:\WinDDK\7600.16385.1`; set `WDKROOT` if yours is elsewhere.
- **QEMU for Windows.** Developed against 11.1.0 at `C:\Program Files\qemu`.
- **Or a Linux host with KVM** for running the guest, the tests and the benchmarks (`scripts/*.py`; see [BENCHMARKS.md](BENCHMARKS.md#on-a-linux-host)). Building still needs Windows.
- **Hardware virtualization**, which the scripts use by default: VT-x or AMD-V on in the firmware, and the Windows Hypervisor Platform feature turned on. They run `qemu-system-x86_64`, the only Windows build of QEMU with WHPX, on the same 32-bit guest disk. Pass `-Accel tcg` to `vm.ps1` or `Start-TestVm` for pure emulation where WHPX is missing.
- **A Windows XP SP3 32-bit install ISO** and licence.
- The repository path must not contain spaces; the WDK's `build` tool does not cope with them.

## Build

```
build.cmd chk
```

`chk` is the checked (debug) build and the default; `fre` is the free build. Output lands in `objchk_wxp_x86\i386\` or `objfre_wxp_x86\i386\` under each component.

GitHub Actions builds both on every push ([.github/workflows/build.yml](.github/workflows/build.yml)) and keeps each install package (`drvinst.exe`, `viogpu.inf` and the files it installs) as a download on the run's page. The runner has no WDK, so [scripts/install-wdk.ps1](scripts/install-wdk.ps1) unpacks the needed parts from the WDK 7.1 ISO. It takes the ISO from Microsoft or, if that copy is gone, from one of two archived copies, and checks it against a pinned SHA-256 either way.

## Set up the guest

```powershell
.\scripts\vm.ps1 create
.\scripts\vm.ps1 install -Iso D:\path\to\xp-sp3.iso
```

`install` boots the ISO with standard VGA; go through XP setup as usual. When setup reboots, do not press a key at "Press any key to boot from CD".

Once XP is installed it is worth taking a snapshot to roll back to, with the VM shut down:

```
qemu-img snapshot -c clean-install vm\xp.qcow2
```

## Install the driver

```powershell
.\scripts\vm.ps1 run -Display virtio
```

This boots the guest on `virtio-vga` and puts the build output on a read-only USB stick. It runs under hardware virtualization; add `-Accel tcg` for pure emulation. In the guest:

1. Cancel the Found New Hardware wizard. Until you do, XP will not mount the USB stick.
2. Wait for drive `E:` to appear, then run `E:\drvinst.exe`.
3. Choose **Continue Anyway** at the unsigned-driver prompt.
4. Restart the guest.

To update an installed driver after a rebuild, start the guest again (the stick is refreshed at each start), run `E:\drvinst.exe` and restart the guest.

If the driver fails to start, XP falls back to its VGA driver, so the guest stays usable.

## Debugging

**Debug log.** Checked builds of both drivers write a log to I/O port `0xE9`, which QEMU saves to `vm\debug.log`. It shows device bring-up, mode sets, resets, flush counts and the first pointer shapes. No kernel debugger is needed. Lines start with `viogpu:` (miniport) or `viogpud:` (display driver).

**Kernel debugger.** Add `/debug /debugport=com1 /baudrate=115200` to the guest's `boot.ini`, then:

```powershell
.\scripts\vm.ps1 run -Display virtio -KernelDebug
.\scripts\vm.ps1 debug      # in a second terminal
```

With `-KernelDebug` QEMU does not start the guest until the debugger connects. This path was scripted but has not been used so far.

## Testing

`scripts\testlib.ps1` drives the guest without a person at the keyboard: it boots QEMU headless, types and moves the mouse through QEMU's monitor, takes screenshots of the virtio-gpu scanout, and collects the driver log and QEMU's cursor trace. Boots are throwaway by default, so tests do not change the guest disk.

```powershell
. .\scripts\testlib.ps1
Start-TestVm
Start-Sleep 120                         # XP needs about two minutes to reach the desktop
Update-Driver                           # install the current build and reboot
Invoke-GuestRun 'cmd /k e:\ddtest.exe'  # DirectDraw: a striped block should appear
Start-Sleep 10
Save-Screenshot 'ddtest'                # vm\test\ddtest.png
Get-DriverLog -Brief
Stop-TestVm
```

For host resize, use a real window:

```powershell
Start-TestVm -Display sdl
# ... wait for the desktop, Update-Driver ...
Resize-TestVmWindow 1300 760
Get-DriverLog -Brief | Select-Object -Last 5
```

To read `ddtest`'s log (`C:\ddtest.log` in the guest) on the host, start the guest with `-SerialFile "$PWD\vm\test\serial.bin"` and run, for example, `Invoke-GuestRun 'cmd /c e:\ddtest.exe simd 20 & type c:\ddtest.log > com1'`. Each `ddtest` mode waits a minute before it exits, so the log arrives about a minute after the test ends.

On a Linux host, `scripts/testlib.py` does the same with QEMU and KVM, from Python or as a command (`python3 scripts/testlib.py start`, `run`, `key`, `text`, `screenshot`, `log`, `stop`, `update-driver`). It has no window resize: GNOME on Wayland does not let one program resize another's window.

`Update-Driver` expects a guest that already has the driver; use `Install-Driver` for one still on stock VGA. The comment at the top of the script lists the helpers and their limits. The main one: screenshots do not include the hardware cursor, so cursor tests rely on `Get-CursorTrace`.

## Known gaps

- **No standby.** The driver refuses it: XP shows "System Standby Failed" and keeps running. Waking from standby ended in a bugcheck and the cause was not found. Hibernate works. See [DESIGN.md](DESIGN.md) section 5.7.
- DirectDraw applications that need 16-bit colour do not run, which includes `dxdiag`'s full-screen DirectDraw test and many older full-screen games. The driver offers 32bpp modes only; `dxdiag`'s windowed tests pass.
- **GDI calls are slow.** Each hooked call costs about 0.2 ms in the guest under WHPX on a physical host, and up to about 1 ms when an application has set 1 ms timer resolution. A dialog-sized repaint then reaches an SDL window in about 120 ms, against about 60 ms for QXL and std VGA. In an SDL window, single changes and full-screen updates arrive faster than with the other drivers; in GTK a single change arrives about one refresh later than with them. See [BENCHMARKS.md](BENCHMARKS.md).
- The outlined I-beam has been checked in the driver log and QEMU's cursor trace, not by eye in a QEMU window.
- Alpha cursors are converted from XP's premultiplied pixels to straight alpha for QEMU. The difference has not been checked on screen: XP's stock cursors look the same either way, so it would take a cursor with partly transparent coloured pixels.
- Seen once and not reproduced: after a resolution change the hardware cursor vanished until the next cursor-shape change. The guest was not hiding it, so QEMU's window is the suspect.

## Licence

No licence has been chosen yet.
