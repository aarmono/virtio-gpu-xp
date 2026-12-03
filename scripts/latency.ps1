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
    [string]$Disk,
    [int]$BootSeconds = 75,
    [string]$OutDir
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
        }
    }
}

$results = @()
foreach ($device in $Vga) {
    foreach ($display in $Ui) {
        $csv = Join-Path $OutDir "$device-$display.csv"
        Write-Host "== $device on $display"
        # GTK zooms virtio-gpu's screen to fit its window by default (QEMU does
        # that for devices that take the host's size hints); show it 1:1 like
        # the others, or the marker is scaled and cannot be read.
        $options = if ($display -eq 'gtk') { 'zoom-to-fit=off' } else { '' }
        $started = Start-TestVm -Vga $device -Disk $Disk -Config fre -Display $display -DisplayOptions $options `
            -ExtraArgs "-serial tcp:127.0.0.1:$serialPort,server=on,wait=off"
        Write-Host "   $started"
        $qemuPid = (Get-TestQemuProcess | Select-Object -First 1).Id
        $timeout = $BootSeconds + 120 + $Trials * 2
        $probe = Start-Process powershell.exe -PassThru -WindowStyle Hidden -ArgumentList @(
            '-NoProfile', '-Command',
            "Add-Type -Path '$PSScriptRoot\latency.cs'; [LatencyProbe]::Run($qemuPid, $serialPort, '$csv', $timeout)")
        try {
            Start-Sleep $BootSeconds
            Invoke-GuestRun "e:\gfxbench.exe latency 1024 768 $Trials"
            if (-not $probe.WaitForExit(($timeout - $BootSeconds) * 1000)) {
                Write-Warning "$device/$display`: no DONE from the guest"
                Save-Screenshot "latency-$device-$display-timeout" | Write-Host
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

$results | Export-Csv (Join-Path $OutDir 'results.csv') -NoTypeInformation
$fmt = { param($v) if ($null -eq $v) { 'n/a' } else { '{0:N1}' -f $v } }
$md = @("# Display latency in a local QEMU window, $(Get-Date -Format 'yyyy-MM-dd HH:mm')", '',
        'Milliseconds from the guest starting a change to it showing in the window. Guest = time the guest spent drawing it.', '',
        '| device | ui | trial | shown | median | p90 | max | guest | anim fps | anim gap p90 / max |',
        '|---|---|---|---:|---:|---:|---:|---:|---:|---:|')
foreach ($r in $results) {
    $anim = $r.Trial -eq 'anim'
    $md += "| $($r.Vga) | $($r.Ui) | $($r.Trial) | $($r.Shown)/$($r.Count) | $(& $fmt $r.LatMedian) | $(& $fmt $r.LatP90) | $(& $fmt $r.LatMax) | $(& $fmt $r.GuestMedian) | " +
           "$(if ($anim) { & $fmt $r.ShownFps } else { '' }) | $(if ($anim) { "$(& $fmt $r.GapP90) / $(& $fmt $r.GapMax)" } else { '' }) |"
}
$md += ''
$md += ($results | Select-Object Vga, Ui, Driver, Capture -Unique | ForEach-Object { "- $($_.Vga)/$($_.Ui): driver ``$($_.Driver)``; $($_.Capture)" })
$md | Set-Content (Join-Path $OutDir 'summary.md') -Encoding utf8
$md | Write-Host
Write-Host "`nResults in $OutDir"
