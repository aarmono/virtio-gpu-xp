<#
.SYNOPSIS
    Compare display drivers on the same XP guest: this driver on virtio-vga,
    the Red Hat QXL driver on qxl-vga, and the guest's std VGA driver.
    Throughput only; scripts\latency.ps1 measures what a local window shows.

.DESCRIPTION
    For each display device: boot the bench disk (a throwaway boot), start
    tools\gfxbench in the guest, and watch the screen over QEMU's VNC server
    with scripts\vncmarker.cs. gfxbench reports, over COM1, how fast each
    workload ran in the guest; the VNC client counts how many of those frames
    reached the host's display. Both go into one table.

        .\scripts\bench.ps1                       # all three, 1024x768, 5 s x 3 passes
        .\scripts\bench.ps1 -Vga virtio,qxl -Seconds 3 -Passes 1
        .\scripts\bench.ps1 -QemuArgs '-machine kernel-irqchip=on'   # APIC in Hyper-V

    Output goes to vm\bench\<time>\: <vga>.serial (gfxbench's lines),
    <vga>.vnc.csv (markers the host saw), results.csv (every pass) and
    summary.md (medians across passes).

    The bench disk is vm\xp-bench.qcow2, made by scripts\bench-setup.ps1: a
    copy of vm\xp.qcow2 with the free build of this driver and the Red Hat
    QXL driver installed, each bound to its own device. (VBEMP was tried on
    std VGA and left the screen black: it chose an 800x600 4bpp planar mode.)

    What the host-side figure means: QEMU's VNC server sends at most one
    update every 30 ms, so "shown fps" tops out near 33 for every device.
    For std VGA and QXL (without a SPICE client) the display is only read at
    that refresh anyway, so that is what a QEMU window would show too.
    virtio-gpu pushes each flush to the display as it comes, so a QEMU window
    can show more of its frames than VNC does.
#>
param(
    [ValidateSet('virtio', 'qxl', 'std')][string[]]$Vga = @('virtio', 'qxl', 'std'),
    [int]$Width = 1024,
    [int]$Height = 768,
    [int]$Seconds = 5,
    [int]$Passes = 3,
    [string]$Disk,
    [int]$BootSeconds = 75,
    [string]$OutDir,
    # More QEMU arguments for every boot, such as '-machine kernel-irqchip=on'.
    [string]$QemuArgs = ''
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'testlib.ps1')
$root = Split-Path $PSScriptRoot -Parent
if (-not $Disk) { $Disk = Join-Path $root 'vm\xp-bench.qcow2' }
if (-not $OutDir) { $OutDir = Join-Path $root ('vm\bench\' + (Get-Date -Format 'yyyyMMdd-HHmmss')) }
New-Item -ItemType Directory -Force $OutDir | Out-Null
$vncDisplay = 1
$names = @{ virtio = 'virtio-gpu (this driver)'; qxl = 'QXL (Red Hat)'; std = 'std VGA' }

function Read-Results([string]$vga, [string]$serialPath, [string]$vncPath) {
    $lines = if (Test-Path $serialPath) { Get-Content $serialPath } else { @() }
    $driver = ($lines | Where-Object { $_ -like 'DRIVER *' } | Select-Object -First 1) -replace '^DRIVER ', ''
    $mode = ($lines | Where-Object { $_ -like 'GFXBENCH *' } | Select-Object -First 1) -replace '^GFXBENCH ', ''
    $ddraw = ($lines | Where-Object { $_ -like 'DDRAW *' } | Select-Object -First 1) -replace '^DDRAW ', ''

    # What the host saw: runs of the same workload id between idle markers.
    $segments = New-Object System.Collections.ArrayList
    $current = $null
    if (Test-Path $vncPath) {
        foreach ($line in Get-Content $vncPath) {
            if ($line.StartsWith('#')) { continue }
            $parts = $line.Split(',')
            $id = [int]$parts[1]
            if ($id -eq 15) { $current = $null; continue }
            if ($null -eq $current -or $current.Id -ne $id) {
                $current = [pscustomobject]@{ Id = $id; Count = 0 }
                [void]$segments.Add($current)
            }
            $current.Count++
        }
    }

    $index = 0
    foreach ($line in $lines) {
        if ($line -notmatch '^(RESULT|SKIP) ') { continue }
        $fields = @{}
        foreach ($token in $line.Split(' ')) {
            if ($token -match '^([a-z]+)=(.*)$') { $fields[$Matches[1]] = $Matches[2] }
        }
        $row = [ordered]@{
            Vga = $vga; Driver = $driver; Pass = [int]$fields.pass; Workload = $fields.workload
            Frames = $null; Ms = $null; GuestFps = $null; GuestOpsPerSec = $null
            ShownFrames = $null; ShownFps = $null; ShownPercent = $null; Note = ''
        }
        if ($line.StartsWith('SKIP')) {
            $row.Note = "skipped: $($fields.reason)"
        } else {
            $row.Frames = [int]$fields.frames
            $row.Ms = [double]$fields.ms
            $row.GuestFps = [double]$fields.fps
            $row.GuestOpsPerSec = [double]$fields.opsps
            if ($line -match ' failed$') { $row.Note = 'failed part-way' }
            # Segments come in the same order as the results; a missing one is left blank.
            if ($index -lt $segments.Count -and $segments[$index].Id -eq [int]$fields.id) {
                $row.ShownFrames = $segments[$index].Count
                $row.ShownFps = [math]::Round($row.ShownFrames * 1000.0 / $row.Ms, 1)
                $row.ShownPercent = [math]::Round([math]::Min(100, $row.ShownFrames * 100.0 / [math]::Max(1, $row.Frames)), 1)
                $index++
            } else {
                $row.Note = ($row.Note + ' host saw no frames').Trim()
            }
        }
        [pscustomobject]$row
    }
    [pscustomobject]@{ Summary = $true; Vga = $vga; Driver = $driver; Mode = $mode; DDraw = $ddraw }
}

function Get-Median([double[]]$values) {
    $sorted = @($values | Where-Object { $null -ne $_ } | Sort-Object)
    if ($sorted.Count -eq 0) { return $null }
    $middle = [int][math]::Floor($sorted.Count / 2)
    if ($sorted.Count % 2) { return $sorted[$middle] }
    ($sorted[$middle - 1] + $sorted[$middle]) / 2
}

$all = @()
$infos = @()
foreach ($device in $Vga) {
    $serial = Join-Path $OutDir "$device.serial"
    $vnc = Join-Path $OutDir "$device.vnc.csv"
    Write-Host "== $($names[$device]): booting"
    Start-TestVm -Vga $device -Disk $Disk -Config fre -SerialFile $serial -VncDisplay $vncDisplay -ExtraArgs $QemuArgs | Write-Host

    # The VNC reader runs in its own process so it keeps up while this one waits.
    $reader = Start-Process powershell.exe -PassThru -WindowStyle Hidden -ArgumentList @(
        '-NoProfile', '-Command',
        "Add-Type -Path '$PSScriptRoot\vncmarker.cs'; [VncMarker]::Run('127.0.0.1', $(5900 + $vncDisplay), '$vnc')")

    try {
        Start-Sleep $BootSeconds
        Invoke-GuestRun "e:\gfxbench.exe $Width $Height $Seconds $Passes"
        # Ten workloads a pass, each with a second of idle and some setup; slow
        # drivers overrun their seconds by the length of one frame at most.
        $limit = (Get-Date).AddSeconds(120 + $Passes * 10 * ($Seconds + 4))
        while ((Get-Date) -lt $limit) {
            Start-Sleep 5
            if ((Test-Path $serial) -and (Select-String -Path $serial -Pattern '^DONE' -Quiet)) { break }
        }
        if (-not ((Test-Path $serial) -and (Select-String -Path $serial -Pattern '^DONE' -Quiet))) {
            Write-Warning "$device`: gfxbench did not finish; saving a screenshot"
            Save-Screenshot "bench-$device-timeout" | Write-Host
        }
    } finally {
        Stop-TestVm
        if (-not $reader.WaitForExit(15000)) { $reader.Kill() }
    }

    $parsed = @(Read-Results $device $serial $vnc)
    $infos += $parsed | Where-Object { $_.PSObject.Properties['Summary'] }
    $rows = @($parsed | Where-Object { -not $_.PSObject.Properties['Summary'] })
    $all += $rows
    Write-Host "   $(@($rows | Where-Object { $null -ne $_.Frames }).Count) results"
}

$all | Export-Csv (Join-Path $OutDir 'results.csv') -NoTypeInformation

# Medians across passes, one row per workload, one column pair per device.
$workloads = @($all | Select-Object -ExpandProperty Workload -Unique)
$md = @("# gfxbench, $(Get-Date -Format 'yyyy-MM-dd HH:mm')$(if ($QemuArgs) { ", QEMU $QemuArgs" })", '')
foreach ($info in $infos) {
    $md += "- **$($names[$info.Vga])**: driver ``$($info.Driver)``, $($info.Mode), DirectDraw: $($info.DDraw)"
}
$md += ''
$md += 'Guest = workload frames per second inside the guest (ops/s in brackets for multi-op frames). Shown = distinct frames the host display received per second, via VNC (capped near 33). Medians of the passes.'
$md += ''
$header = '| workload |'
$rule = '|---|'
foreach ($device in $Vga) { $header += " $device guest | $device shown |"; $rule += '---:|---:|' }
$md += $header
$md += $rule
foreach ($workload in $workloads) {
    $line = "| $workload |"
    foreach ($device in $Vga) {
        $rows = @($all | Where-Object { $_.Vga -eq $device -and $_.Workload -eq $workload })
        $done = @($rows | Where-Object { $null -ne $_.GuestFps })
        if ($done.Count -eq 0) {
            $note = ($rows | Select-Object -First 1).Note
            $line += " $note | |"
            continue
        }
        $fps = Get-Median ($done | ForEach-Object { $_.GuestFps })
        $ops = Get-Median ($done | ForEach-Object { $_.GuestOpsPerSec })
        $shown = Get-Median ($done | ForEach-Object { $_.ShownFps })
        $guest = '{0:N1}' -f $fps
        if ([math]::Abs($ops - $fps) -gt 0.5) { $guest += ' ({0:N0})' -f $ops }
        $line += " $guest | $(if ($null -ne $shown) { '{0:N1}' -f $shown } else { 'n/a' }) |"
    }
    $md += $line
}
$md | Set-Content (Join-Path $OutDir 'summary.md') -Encoding utf8
$md | Write-Host
Write-Host "`nResults in $OutDir"
