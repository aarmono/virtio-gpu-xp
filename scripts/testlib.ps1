<#
.SYNOPSIS
    Helpers for driving the XP test guest without touching it by hand.

.DESCRIPTION
    Dot-source this file, then call the functions:

        . .\scripts\testlib.ps1
        Start-TestVm                 # throwaway boot: guest writes are discarded
        Start-Sleep 120              # XP takes about two minutes to reach the desktop
        Update-Driver                # reinstall the freshly built driver and reboot
        Send-Text 'notepad'          # typed into whatever has focus
        Save-Screenshot 'desktop'    # vm\test\desktop.png, from the virtio-gpu scanout
        Get-DriverLog                # port 0xE9 output of the checked drivers
        Stop-TestVm

    The guest is the same disk image scripts\vm.ps1 uses. By default QEMU runs
    with -snapshot, so nothing a test does is kept; pass -Persist to keep it.

    QEMU is controlled through its monitor (keystrokes, screenshots) and QMP
    (absolute mouse position). With -Display sdl there is a real window, which
    Resize-TestVmWindow resizes to exercise host-driven resize.

    Output goes to vm\test\, which git ignores:
        debug.log   driver log (checked builds only)
        trace.log   QEMU's virtio_gpu_update_cursor trace; written with a delay
        qemu.err    QEMU's stderr
        *.png       screenshots

    Limits worth knowing:
      - Screenshots do not include the hardware cursor.
      - QEMU runs with WHPX (hardware virtualization) unless Start-TestVm
        gets -Accel tcg. Timings were tuned for TCG, so under WHPX they are
        generous, not exact.
      - Send-Text knows US-layout keys for the characters listed in its map.
#>

$script:TestRoot = Split-Path $PSScriptRoot -Parent
$script:TestDir = Join-Path $script:TestRoot 'vm\test'
$script:TestQemuDir = 'C:\Program Files\qemu'
$script:TestMonitorPort = 45454
$script:TestQmpPort = 45455
# Only the x86_64 build of QEMU has WHPX; the i386 name is matched too so an
# older guest started by a previous version of this file is still found.
$script:TestQemuNames = 'qemu-system-x86_64', 'qemu-system-i386'

function Get-TestQemuProcess {
    Get-Process $script:TestQemuNames -ErrorAction SilentlyContinue
}

function Send-Hmp {
    <# Send one or more commands to QEMU's human monitor; returns its output. #>
    param([Parameter(Mandatory)][string[]]$Commands, [int]$DelayMs = 120)

    try { $client = New-Object Net.Sockets.TcpClient('127.0.0.1', $script:TestMonitorPort) }
    catch { return 'CONNECT FAILED' }
    $stream = $client.GetStream()
    Start-Sleep -Milliseconds 300
    foreach ($command in $Commands) {
        $bytes = [Text.Encoding]::ASCII.GetBytes("$command`n")
        $stream.Write($bytes, 0, $bytes.Length)
        Start-Sleep -Milliseconds $DelayMs
    }
    Start-Sleep -Milliseconds 800
    $buffer = New-Object byte[] 65536
    $output = ''
    while ($stream.DataAvailable) {
        $read = $stream.Read($buffer, 0, $buffer.Length)
        $output += [Text.Encoding]::ASCII.GetString($buffer, 0, $read)
    }
    $client.Close()
    $output
}

function Start-TestVm {
    <#
        Boot the guest with virtio-vga, the build output on a read-only USB
        stick (drive E: in the guest), the debug log and the cursor trace.
    #>
    param(
        [ValidateSet('none', 'sdl', 'gtk')][string]$Display = 'none',
        [ValidateSet('chk', 'fre')][string]$Config = 'chk',
        [switch]$Persist,
        # Extra QEMU arguments. '-no-shutdown' keeps QEMU (and a throwaway
        # boot's disk overlay) alive when the guest powers off, which a
        # hibernate test needs: 'system_reset' then 'cont' boots it again.
        [string]$ExtraArgs = '',
        [ValidateSet('whpx', 'tcg')][string]$Accel = 'whpx',
        # The display device. qxl and std are for comparing other drivers
        # (scripts\bench.ps1); the cursor trace is only kept for virtio.
        [ValidateSet('virtio', 'qxl', 'std')][string]$Vga = 'virtio',
        # Another guest disk, such as vm\xp-bench.qcow2.
        [string]$Disk = (Join-Path $script:TestRoot 'vm\xp.qcow2'),
        # More files for the USB stick.
        [string[]]$ShareFiles = @(),
        # Write the guest's COM1 to this file.
        [string]$SerialFile,
        # Serve the screen over VNC on 127.0.0.1, display number N (port 5900+N).
        [int]$VncDisplay = -1,
        # Options for -display, such as 'zoom-to-fit=off' for gtk.
        [string]$DisplayOptions
    )

    $disk = $Disk
    if (-not (Test-Path $disk)) { throw "No guest disk at $disk. Create and install it with scripts\vm.ps1." }
    if (Get-TestQemuProcess) { throw 'QEMU is already running; Stop-TestVm first.' }

    $share = Join-Path $script:TestDir 'share'
    New-Item -ItemType Directory -Force $share | Out-Null
    foreach ($file in 'miniport\viogpu.inf',
                      "miniport\obj${Config}_wxp_x86\i386\viogpu.sys",
                      "display\obj${Config}_wxp_x86\i386\viogpud.dll",
                      "tools\drvinst\obj${Config}_wxp_x86\i386\drvinst.exe",
                      "tools\viogpusvc\obj${Config}_wxp_x86\i386\viogpusvc.exe",
                      "tools\ddtest\obj${Config}_wxp_x86\i386\ddtest.exe",
                      "tools\gfxbench\obj${Config}_wxp_x86\i386\gfxbench.exe") {
        $source = Join-Path $script:TestRoot $file
        if (-not (Test-Path $source)) { throw "$file is missing. Run build.cmd $Config first." }
        Copy-Item $source $share -Force
    }
    foreach ($source in $ShareFiles) {
        if (-not (Test-Path $source)) { throw "$source is missing." }
        Copy-Item $source $share -Force
    }
    Remove-Item (Join-Path $script:TestDir 'debug.log'), (Join-Path $script:TestDir 'trace.log') -ErrorAction SilentlyContinue

    $device = switch ($Vga) {
        'virtio' { '-vga none -device virtio-vga' }
        'qxl'    { '-vga none -device qxl-vga' }
        'std'    { '-vga std' }
    }
    $arguments = @(
        # qemu64 advertises AMD SVM, which WHPX on an Intel host cannot provide.
        "-machine pc -accel $Accel -cpu qemu64,-svm -m 1024",
        "-drive file=$disk,if=ide,index=0,media=disk",
        '-usb -device usb-tablet -nic user,model=rtl8139 -rtc base=localtime',
        $device,
        "-drive if=none,id=share,file=fat:$share,format=raw,readonly=on -device usb-storage,drive=share",
        "-debugcon file:$script:TestDir\debug.log",
        "-display $Display$(if ($DisplayOptions) { ",$DisplayOptions" })",
        "-monitor tcp:127.0.0.1:$script:TestMonitorPort,server,nowait",
        "-qmp tcp:127.0.0.1:$script:TestQmpPort,server,nowait"
    )
    if ($Vga -eq 'virtio') { $arguments += "-trace virtio_gpu_update_cursor -D $script:TestDir\trace.log" }
    if ($SerialFile) { $arguments += "-serial file:$SerialFile" }
    if ($VncDisplay -ge 0) { $arguments += "-vnc 127.0.0.1:$VncDisplay" }
    $arguments = $arguments -join ' '
    if (-not $Persist) { $arguments = "-snapshot $arguments" }
    if ($ExtraArgs) { $arguments = "$arguments $ExtraArgs" }

    $style = if ($Display -eq 'none') { 'Hidden' } else { 'Normal' }
    $process = Start-Process (Join-Path $script:TestQemuDir 'qemu-system-x86_64.exe') -ArgumentList $arguments `
        -PassThru -WindowStyle $style -RedirectStandardError (Join-Path $script:TestDir 'qemu.err')
    "QEMU started, pid $($process.Id)$(if (-not $Persist) { ' (guest writes are discarded)' })"
}

function Stop-TestVm {
    <# Kill QEMU. With the default -snapshot boot nothing is lost. #>
    Get-TestQemuProcess | Stop-Process -Force
    # QEMU can take a few seconds to go after the kill; wait so the next boot can start.
    $deadline = (Get-Date).AddSeconds(30)
    while ((Get-TestQemuProcess) -and (Get-Date) -lt $deadline) { Start-Sleep -Milliseconds 500 }
}

function Send-Key {
    <# Press keys by QEMU name, for example 'ret', 'esc', 'alt-c', 'meta_l-r' (Win+R). #>
    param([Parameter(Mandatory)][string[]]$Keys)

    Send-Hmp ($Keys | ForEach-Object { "sendkey $_" }) 400 | Out-Null
}

function Send-Text {
    <# Type a string into the guest. #>
    param([Parameter(Mandatory)][string]$Text)

    $map = @{
        ' ' = 'spc'; '\' = 'backslash'; ':' = 'shift-semicolon'; '.' = 'dot'; '-' = 'minus'
        '_' = 'shift-minus'; '/' = 'slash'; ',' = 'comma'; '=' = 'equal'
        '"' = 'shift-apostrophe'; '&' = 'shift-7'; '>' = 'shift-dot'
    }
    $commands = foreach ($character in $Text.ToCharArray()) {
        $key = [string]$character
        if ($map.ContainsKey($key)) { "sendkey $($map[$key])" }
        elseif ($key -cmatch '[A-Z]') { "sendkey shift-$($key.ToLower())" }
        else { "sendkey $key" }
    }
    Send-Hmp $commands | Out-Null
}

function Send-Mouse {
    <# Move the guest pointer to a pixel position; pass the guest's current resolution. #>
    param([Parameter(Mandatory)][int]$X, [Parameter(Mandatory)][int]$Y, [int]$ScreenWidth = 1280, [int]$ScreenHeight = 800)

    $client = New-Object Net.Sockets.TcpClient('127.0.0.1', $script:TestQmpPort)
    $stream = $client.GetStream()
    $writer = New-Object IO.StreamWriter($stream)
    $writer.AutoFlush = $true
    $writer.NewLine = "`n"
    Start-Sleep -Milliseconds 200
    $writer.WriteLine('{"execute":"qmp_capabilities"}')
    Start-Sleep -Milliseconds 150
    $absoluteX = [int]($X * 32767 / $ScreenWidth)
    $absoluteY = [int]($Y * 32767 / $ScreenHeight)
    $writer.WriteLine('{"execute":"input-send-event","arguments":{"events":[' +
        '{"type":"abs","data":{"axis":"x","value":' + $absoluteX + '}},' +
        '{"type":"abs","data":{"axis":"y","value":' + $absoluteY + '}}]}}')
    Start-Sleep -Milliseconds 300
    $buffer = New-Object byte[] 8192
    $reply = ''
    while ($stream.DataAvailable) {
        $read = $stream.Read($buffer, 0, $buffer.Length)
        $reply += [Text.Encoding]::ASCII.GetString($buffer, 0, $read)
    }
    $client.Close()
    if ($reply -match '"error"') { $reply }
}

function Save-Screenshot {
    <# Save the guest screen as vm\test\<Name>.png and return the path. #>
    param([Parameter(Mandatory)][string]$Name)

    $path = Join-Path $script:TestDir "$Name.png"
    Send-Hmp "screendump $($path -replace '\\', '/') -f png" | Out-Null
    $path
}

function Get-DriverLog {
    <# The checked drivers' log. -Brief drops the pointer-shape drawings and flush counters. #>
    param([switch]$Brief)

    $path = Join-Path $script:TestDir 'debug.log'
    if (-not (Test-Path $path)) { return }
    $lines = Get-Content $path
    if ($Brief) { $lines = $lines | Where-Object { $_ -notmatch 'cap type|flush:|pointer shape|^viogpud: [.#O+]{32}$' } }
    $lines
}

function Get-CursorTrace {
    <# What QEMU saw on the cursor queue. The file is buffered, so recent lines can lag. #>
    $path = Join-Path $script:TestDir 'trace.log'
    if (Test-Path $path) { Get-Content $path }
}

function Resize-TestVmWindow {
    <# Resize the QEMU window (needs -Display sdl or gtk); reports the resulting client area. #>
    param([Parameter(Mandatory)][int]$Width, [Parameter(Mandatory)][int]$Height)

    if (-not ('ViogpuTest.Window' -as [type])) {
        Add-Type -Namespace ViogpuTest -Name Window -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr hWnd, IntPtr after, int x, int y, int cx, int cy, uint flags);
[DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr hWnd, out RECT rect);
[StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
'@
    }
    $process = Get-TestQemuProcess |
        Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
    if (-not $process) { throw 'No QEMU window. Start-TestVm -Display sdl.' }

    # SWP_NOMOVE | SWP_NOZORDER
    [void][ViogpuTest.Window]::SetWindowPos($process.MainWindowHandle, [IntPtr]::Zero, 0, 0, $Width, $Height, 0x0006)
    $rect = New-Object ViogpuTest.Window+RECT
    [void][ViogpuTest.Window]::GetClientRect($process.MainWindowHandle, [ref]$rect)
    "client area $($rect.Right)x$($rect.Bottom)"
}

function Invoke-GuestRun {
    <# Open Start > Run in the guest, type a command line and press Enter. #>
    param([Parameter(Mandatory)][string]$CommandLine)

    Send-Key 'meta_l-r'
    Start-Sleep 3
    Send-Text $CommandLine
    Send-Key 'ret'
}

function Enable-DriverTuning {
    <#
        Let a free build's measurement controls change the driver's settings
        (inc\viogpu_ioctl.h, VIOGPU_TUNING_VALUE): ddtest's bench, calls,
        stress, pointer, ioctl and simd modes, and gfxbench latency with a
        hold-off, burst cap or shared setting. Read at boot, so call it
        before Update-Driver's reboot or reboot after it. Call once the
        desktop is up; the guest needs the driver's service key, which any
        earlier install of it made.
    #>
    Invoke-GuestRun 'reg add HKLM\SYSTEM\CurrentControlSet\Services\viogpu\Parameters /v AllowTuning /t REG_DWORD /d 1 /f'
    Start-Sleep 5
}

function Update-Driver {
    <#
        For a guest that already has the driver: reinstall it from E:, accept
        the unsigned-driver prompt, and reboot. Call once the desktop is up;
        returns about three and a half minutes later with the desktop up again.
        -CommandLine installs another driver on a device whose wizard is not
        up, for example a VESA driver on std VGA.
    #>
    param([string]$CommandLine = 'e:\drvinst.exe')

    Invoke-GuestRun $CommandLine
    Start-Sleep 25
    Send-Key 'alt-c'            # Continue Anyway
    Start-Sleep 40
    Send-Key 'ret'
    Start-Sleep 2
    Invoke-GuestRun 'shutdown -r -t 0'
    Start-Sleep 150
}

function Install-Driver {
    <#
        For a guest on the stock VGA driver: XP's Found New Hardware wizard is
        up and blocks the USB stick from mounting, so dismiss it first, then
        install as Update-Driver does. -CommandLine installs another driver,
        for example 'e:\drvinst.exe e:\qxl.inf PCI\VEN_1B36&DEV_0100'.
    #>
    param([string]$CommandLine = 'e:\drvinst.exe')

    Send-Key 'meta_l-r'         # give Alt+Tab something to switch away from
    Start-Sleep 3
    Send-Key 'alt-tab'
    Start-Sleep 2
    Send-Key 'esc'              # cancels the wizard; the Run box stays open
    Start-Sleep 30
    Send-Text $CommandLine
    Send-Key 'ret'
    Start-Sleep 20
    Send-Key 'alt-c'
    Start-Sleep 30
    Send-Key 'ret'
    Start-Sleep 2
    Invoke-GuestRun 'shutdown -r -t 0'
    Start-Sleep 150
}
