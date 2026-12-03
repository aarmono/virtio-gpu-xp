<#
.SYNOPSIS
    Measure display latency as seen in a local QEMU window (SDL or GTK) for
    each display device: this driver on virtio-vga, QXL, and std VGA.

.DESCRIPTION
    Boots the bench disk with a real window, runs "gfxbench latency" in the
    guest, and times each change from the moment the guest starts drawing it
    to the moment it shows in the window on the host's screen
    (scripts\latency.cs). The window is made topmost for the run, so leave
    the screen alone while it runs.

        .\scripts\latency.ps1                          # all devices, sdl and gtk
        .\scripts\latency.ps1 -Vga virtio -Ui sdl -Trials 20
        .\scripts\latency.ps1 -Vga virtio -Ui sdl -HoldOff 0,1,8,16 -BurstMax 0
        .\scripts\latency.ps1 -Vga virtio -Ui sdl -BurstMax 1,8,16
        .\scripts\latency.ps1 -QemuArgs '-machine kernel-irqchip=on'   # APIC in Hyper-V

    -HoldOff and -BurstMax run this driver once per combination, with the
    miniport's flush hold-off (the first window after idle) and the most it
    may grow to during a burst set to those many milliseconds (DESIGN.md
    section 8); a cap at or below the hold-off keeps it fixed. Leave one out
    to keep the driver's own value. QXL and std VGA ignore both and run once.
    For this driver the summary also gives the batches and rectangles sent to
    the host per trial. -Shared 0,1 does the same for the shared flush slots
    (off: every flush is an IOCTL).

    Trials (gfxbench.c, "gfxbench latency"), each from a quiet screen:
        key       one character drawn
        repaint   a dialog-sized repaint, about 110 GDI calls
        scroll    an 800x600 area scrolled by one line
        full      the whole screen redrawn from an application buffer
        anim      320x240 animation paced at 60 fps (5x the trial count)

    Output: vm\bench\latency-<time>\<vga>-<ui>.csv (raw events) and
    summary.md. Latency includes the host compositor (one 60 Hz frame at
    most) and the capture interval, the same for every device.
#>
param(
    [ValidateSet('virtio', 'qxl', 'std')][string[]]$Vga = @('virtio', 'qxl', 'std'),
    [ValidateSet('sdl', 'gtk')][string[]]$Ui = @('sdl', 'gtk'),
    [int]$Trials = 40,
    [ValidateRange(0, 100)][int[]]$HoldOff,
    [ValidateRange(0, 100)][int[]]$BurstMax,
    [ValidateRange(0, 1)][int[]]$Shared,
    [string]$Disk,
    [int]$BootSeconds = 75,
    [string]$OutDir,
    # More QEMU arguments for every boot, such as '-machine kernel-irqchip=on'.
    [string]$QemuArgs = '',
    # More -display gtk options, such as 'gl=on'.
    [string]$GtkOptions = ''
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'testlib.ps1')
$root = Split-Path $PSScriptRoot -Parent
if (-not $Disk) { $Disk = Join-Path $root 'vm\xp-bench.qcow2' }
if (-not $OutDir) { $OutDir = Join-Path $root ('vm\bench\latency-' + (Get-Date -Format 'yyyyMMdd-HHmmss')) }
New-Item -ItemType Directory -Force $OutDir | Out-Null
$serialPort = 45460

function Get-Percentile([double[]]$values, [double]$p) {
    $sorted = @($values | Sort-Object)
    if ($sorted.Count -eq 0) { return $null }
    $sorted[[int][math]::Min($sorted.Count - 1, [math]::Floor($p * $sorted.Count))]
}

function Read-Latency([string]$path) {
    $starts = @{}; $guest = @{}; $seen = @{}; $names = @{}; $driver = ''; $note = ''
    $flush = @{}; $holdOffMs = $null; $burstMaxMs = $null; $sharedOn = $null
    foreach ($line in Get-Content $path) {
        if ($line.StartsWith('#')) { if ($line -match 'captures') { $note = $line.TrimStart('# ') }; continue }
        $parts = $line.Split(',', 3)
        $t = [double]$parts[1]
        if ($parts[0] -eq 'V') {
            $id = [int]$parts[2].Split(',')[0]; $n = [int]$parts[2].Split(',')[1]
            $key = "$id/$n"
            if (-not $seen.ContainsKey($key)) { $seen[$key] = $t }
        } elseif ($parts[0] -eq 'L') {
            $text = $parts[2]
            if ($text -match '^S (\d+) (\d+)') { $starts["$($Matches[1])/$($Matches[2])"] = $t }
            elseif ($text -match '^E (\d+) (\d+) (\d+)') { $guest["$($Matches[1])/$($Matches[2])"] = [double]$Matches[3] / 1000 }
            elseif ($text -match '^BEGIN id=(\d+) trial=(\S+)') { $names[[int]$Matches[1]] = $Matches[2] }
            elseif ($text -match '^DRIVER (.*)$') { $driver = $Matches[1] }
            elseif ($text -match '^ERROR (.*)$') { Write-Warning "$(Split-Path $path -Leaf): $($Matches[1])" }
            elseif ($text -match '^FLUSH holdoff=(\d+)(?: burst=(\d+))?(?: shared=(\d+))?') {
                $holdOffMs = [int]$Matches[1]
                if ($Matches[2]) { $burstMaxMs = [int]$Matches[2] }
                if ($Matches[3]) { $sharedOn = [int]$Matches[3] }
            }
            elseif ($text -match '^FLUSH id=(\d+) .*trials=(\d+) requests=(\d+) submits=(\d+) rects=(\d+)') {
                $n = [double]$Matches[2]
                $flush[[int]$Matches[1]] = @{ Requests = $Matches[3] / $n; Submits = $Matches[4] / $n; Rects = $Matches[5] / $n }
            }
        }
    }
    foreach ($id in ($names.Keys | Sort-Object)) {
        $keys = @($starts.Keys | Where-Object { $_.StartsWith("$id/") })
        $lat = @(); $g = @(); $shownTimes = @()
        foreach ($key in $keys) {
            if ($guest.ContainsKey($key)) { $g += $guest[$key] }
            if ($seen.ContainsKey($key)) { $lat += $seen[$key] - $starts[$key]; $shownTimes += $seen[$key] }
        }
        $span = if ($keys.Count -gt 1) { (($keys | ForEach-Object { $starts[$_] }) | Measure-Object -Maximum -Minimum) } else { $null }
        $intervals = @()
        $sortedShown = @($shownTimes | Sort-Object)
        for ($i = 1; $i -lt $sortedShown.Count; $i++) { $intervals += $sortedShown[$i] - $sortedShown[$i - 1] }
        [pscustomobject]@{
            Driver = $driver; Trial = $names[$id]; Count = $keys.Count; Shown = $lat.Count
            LatMedian = Get-Percentile $lat 0.5; LatP90 = Get-Percentile $lat 0.9; LatMax = ($lat | Measure-Object -Maximum).Maximum
            GuestMedian = Get-Percentile $g 0.5
            ShownFps = if ($span -and $span.Maximum -gt $span.Minimum) { $lat.Count * 1000 / ($span.Maximum - $span.Minimum) } else { $null }
            GapP90 = Get-Percentile $intervals 0.9; GapMax = ($intervals | Measure-Object -Maximum).Maximum
            Capture = $note
            HoldOffMs = $holdOffMs
            BurstMaxMs = $burstMaxMs
            SharedOn = $sharedOn
            RequestsPerTrial = if ($flush.ContainsKey($id)) { $flush[$id].Requests } else { $null }
            SubmitsPerTrial = if ($flush.ContainsKey($id)) { $flush[$id].Submits } else { $null }
            RectsPerTrial = if ($flush.ContainsKey($id)) { $flush[$id].Rects } else { $null }
        }
    }
}

# The probe reads the screen, which fails while the session is locked or the
# display is off; every trial would then come back unseen.
function Assert-ScreenReadable {
    Add-Type -AssemblyName System.Drawing
    $bitmap = New-Object System.Drawing.Bitmap 1, 1
    $graphics = [System.Drawing.Graphics]::FromImage($bitmap)
    try { $graphics.CopyFromScreen(0, 0, 0, 0, $bitmap.Size) }
    catch { throw 'The screen cannot be read (is the session locked?). Unlock it and keep it visible for the run.' }
    finally { $graphics.Dispose(); $bitmap.Dispose() }
}

$results = @()
foreach ($device in $Vga) {
    # Only this driver has these settings. Each is (hold-off, burst cap,
    # shared slots); $null leaves a value at the driver's own.
    $settings = New-Object System.Collections.ArrayList
    $holdOffs = @($null); $caps = @($null); $shares = @($null)
    if ($device -eq 'virtio') {
        if ($HoldOff.Count -gt 0) { $holdOffs = $HoldOff }
        if ($BurstMax.Count -gt 0) { $caps = $BurstMax }
        if ($Shared.Count -gt 0) { $shares = $Shared }
    }
    foreach ($h in $holdOffs) { foreach ($m in $caps) { foreach ($s in $shares) { [void]$settings.Add(@($h, $m, $s)) } } }
    foreach ($display in $Ui) {
        foreach ($setting in $settings) {
            $h = $setting[0]; $m = $setting[1]; $s = $setting[2]
            $suffix = ''; $label = ''; $arguments = ''
            if ($null -ne $h) { $suffix += "-h$h"; $label += ", hold-off $h ms" }
            if ($null -ne $m) { $suffix += "-b$m"; $label += ", burst cap $m ms" }
            if ($null -ne $s) { $suffix += "-s$s"; $label += ", shared slots $(if ($s) { 'on' } else { 'off' })" }
            if ($null -ne $h -or $null -ne $m -or $null -ne $s) {
                $arguments = ' ' + ((@($h, $m, $s) | ForEach-Object { if ($null -ne $_) { "$_" } else { '-' } }) -join ' ')
            }
            $csv = Join-Path $OutDir "$device-$display$suffix.csv"
            Assert-ScreenReadable
            Write-Host "== $device on $display$label"
            # GTK zooms virtio-gpu's screen to fit its window by default (QEMU does
            # that for devices that take the host's size hints); show it 1:1 like
            # the others, or the marker is scaled and cannot be read.
            $options = if ($display -eq 'gtk') { 'zoom-to-fit=off' + $(if ($GtkOptions) { ",$GtkOptions" }) } else { '' }
            $started = Start-TestVm -Vga $device -Disk $Disk -Config fre -Display $display -DisplayOptions $options `
                -ExtraArgs "-serial tcp:127.0.0.1:$serialPort,server=on,wait=off $QemuArgs"
            Write-Host "   $started"
            $qemuPid = (Get-TestQemuProcess | Select-Object -First 1).Id
            $timeout = $BootSeconds + 120 + $Trials * 2
            $probe = Start-Process powershell.exe -PassThru -WindowStyle Hidden -ArgumentList @(
                '-NoProfile', '-Command',
                "Add-Type -Path '$PSScriptRoot\latency.cs'; [LatencyProbe]::Run($qemuPid, $serialPort, '$csv', $timeout)")
            try {
                Start-Sleep $BootSeconds
                $command = "e:\gfxbench.exe latency 1024 768 $Trials"
                $command += $arguments
                Invoke-GuestRun $command
                if (-not $probe.WaitForExit(($timeout - $BootSeconds) * 1000)) {
                    Write-Warning "$device/$display$suffix`: no DONE from the guest"
                    Save-Screenshot "latency-$device-$display$suffix-timeout" | Write-Host
                    $probe.Kill()
                }
            } finally {
                Stop-TestVm
            }
            foreach ($row in @(Read-Latency $csv)) {
                $row | Add-Member Vga $device -PassThru | Add-Member Ui $display
                $results += $row
            }
        }
    }
}

$results | Export-Csv (Join-Path $OutDir 'results.csv') -NoTypeInformation
$fmt = { param($v) if ($null -eq $v) { 'n/a' } else { '{0:N1}' -f $v } }
$md = @("# Display latency in a local QEMU window, $(Get-Date -Format 'yyyy-MM-dd HH:mm')$(if ($QemuArgs) { ", QEMU $QemuArgs" })", '',
        'Milliseconds from the guest starting a change to it showing in the window. Guest = time the guest spent drawing it.',
        'Hold-off (first window / burst cap, ms), batches and rects: this driver only; batches and rectangles sent to the host per trial (anim: per frame).', '',
        '| device | ui | hold-off | trial | shown | median | p90 | max | guest | batches | rects | anim fps | anim gap p90 / max |',
        '|---|---|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|')
foreach ($r in $results) {
    $anim = $r.Trial -eq 'anim'
    $md += "| $($r.Vga) | $($r.Ui) | $(if ($null -ne $r.HoldOffMs) { "$($r.HoldOffMs)$(if ($null -ne $r.BurstMaxMs) { " / $($r.BurstMaxMs)" })$(if ($null -ne $r.SharedOn) { ", shared $(if ($r.SharedOn) { 'on' } else { 'off' })" })" }) | $($r.Trial) | $($r.Shown)/$($r.Count) | $(& $fmt $r.LatMedian) | $(& $fmt $r.LatP90) | $(& $fmt $r.LatMax) | $(& $fmt $r.GuestMedian) | " +
           "$(if ($null -ne $r.SubmitsPerTrial) { & $fmt $r.SubmitsPerTrial }) | $(if ($null -ne $r.RectsPerTrial) { & $fmt $r.RectsPerTrial }) | " +
           "$(if ($anim) { & $fmt $r.ShownFps } else { '' }) | $(if ($anim) { "$(& $fmt $r.GapP90) / $(& $fmt $r.GapMax)" } else { '' }) |"
}
$md += ''
$md += ($results | Select-Object Vga, Ui, HoldOffMs, BurstMaxMs, SharedOn, Driver, Capture -Unique | ForEach-Object {
    "- $($_.Vga)/$($_.Ui)$(if ($null -ne $_.HoldOffMs) { ", hold-off $($_.HoldOffMs) ms" })$(if ($null -ne $_.BurstMaxMs) { ", burst cap $($_.BurstMaxMs) ms" })$(if ($null -ne $_.SharedOn) { ", shared slots $(if ($_.SharedOn) { 'on' } else { 'off' })" }): driver ``$($_.Driver)``; $($_.Capture)" })
$md | Set-Content (Join-Path $OutDir 'summary.md') -Encoding utf8
$md | Write-Host
Write-Host "`nResults in $OutDir"
