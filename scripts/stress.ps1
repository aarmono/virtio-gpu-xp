<#
.SYNOPSIS
    Stress the shared flush slots and check that nothing is stranded in them.

.DESCRIPTION
    Boots the guest headless, runs "ddtest stress", and for each round takes
    QEMU's screenshot of the virtio-gpu scanout while the guest holds still,
    then checks every cell of the round's grid against the colour the guest
    drew. A wrong cell is a rectangle the driver never sent to the host.

    The rounds mix random drawing with random pauses, the slots turned off
    and on, mode sets between 1024x768 and 800x600 straight after drawing,
    and the guest clock at its default tick and at 1 ms (see ddtest.c).

        .\scripts\stress.ps1                      # bench disk, its installed driver
        .\scripts\stress.ps1 -Config chk -Install # install the checked build first

    -Install reinstalls the driver from the build output (about four minutes)
    on a throwaway boot; without it the disk's installed driver is tested,
    with ddtest from the build output of -Config.
#>
param(
    [ValidateSet('chk', 'fre')][string]$Config = 'fre',
    [string]$Disk = 'vm\xp-bench.qcow2',
    [switch]$Install,
    [int]$Rounds = 24,
    [string]$OutDir
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'testlib.ps1')

$root = Split-Path $PSScriptRoot -Parent
Set-Location $root
if (-not $OutDir) { $OutDir = "vm\test\stress-$(Get-Date -Format 'yyyyMMdd-HHmm')" }
New-Item -ItemType Directory -Force $OutDir | Out-Null
$OutDir = (Resolve-Path $OutDir).Path
$Disk = (Resolve-Path $Disk).Path

if (-not ('ViogpuTest.StressCheck' -as [type])) {
    Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @'
using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;

namespace ViogpuTest {
    public static class StressCheck {
        // As StressCellColor in ddtest.c: a COLORREF, 0x00BBGGRR.
        static uint CellColor(int round, int column, int row) {
            uint h = unchecked((uint)(round + 1) * 0x9E3779B1u ^ (uint)column * 0x85EBCA77u ^ (uint)row * 0xC2B2AE3Du);
            h ^= h >> 15;
            h = unchecked(h * 0x2C1B3C6Du);
            h ^= h >> 12;
            return h & 0xFFFFFF;
        }

        // Check the grid of one round; returns "ok ..." or a description of what is wrong.
        public static string Check(string path, int round, int width, int height, int cell, int step) {
            using (Bitmap bitmap = new Bitmap(path)) {
                if (bitmap.Width != width || bitmap.Height != height) {
                    return "screen is " + bitmap.Width + "x" + bitmap.Height + ", expected " + width + "x" + height;
                }
                BitmapData data = bitmap.LockBits(new Rectangle(0, 0, width, height), ImageLockMode.ReadOnly,
                                                  PixelFormat.Format32bppRgb);
                int[] pixels = new int[data.Stride / 4 * height];
                Marshal.Copy(data.Scan0, pixels, 0, pixels.Length);
                int stride = data.Stride / 4;
                bitmap.UnlockBits(data);

                int columns = width / cell, rows = height / cell, count = columns * rows;
                int[] order = new int[count];
                for (int i = 0; i < count; i++) {
                    order[(int)((long)i * step % count)] = i;
                }

                int bad = 0, firstOrder = int.MaxValue, lastOrder = -1;
                int left = int.MaxValue, top = int.MaxValue, right = -1, bottom = -1;
                string example = "";
                for (int row = 0; row < rows; row++) {
                    for (int column = 0; column < columns; column++) {
                        uint c = CellColor(round, column, row);
                        int expected = (int)(((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF));
                        bool wrong = false;
                        int seen = 0;
                        for (int dy = 0; dy < cell; dy++) {
                            for (int dx = 0; dx < cell; dx++) {
                                int p = pixels[(row * cell + dy) * stride + column * cell + dx] & 0xFFFFFF;
                                if (p != expected) { wrong = true; seen = p; }
                            }
                        }
                        if (!wrong) continue;
                        bad++;
                        int o = order[row * columns + column];
                        firstOrder = Math.Min(firstOrder, o);
                        lastOrder = Math.Max(lastOrder, o);
                        left = Math.Min(left, column * cell);
                        top = Math.Min(top, row * cell);
                        right = Math.Max(right, column * cell + cell);
                        bottom = Math.Max(bottom, row * cell + cell);
                        if (example.Length == 0) {
                            example = String.Format("cell ({0},{1}) is {2:X6}, expected {3:X6}", column, row, seen, expected);
                        }
                    }
                }
                if (bad == 0) {
                    return "ok, " + count + " cells";
                }
                return String.Format("{0} of {1} cells wrong, drawn {2}th to {3}th of {1}, in ({4},{5})-({6},{7}); {8}",
                                     bad, count, firstOrder + 1, lastOrder + 1, left, top, right, bottom, example);
            }
        }
    }
}
'@
}

$serial = Join-Path $OutDir 'serial.txt'
Remove-Item $serial -ErrorAction SilentlyContinue
Start-TestVm -Disk $Disk -Config $Config -SerialFile $serial | Write-Host
try {
    Start-Sleep 75
    if ($Install) {
        Write-Host 'installing the driver'
        Update-Driver
    }
    Invoke-GuestRun "e:\ddtest.exe stress $Rounds"

    $settings = $null
    $checked = @{}
    $results = New-Object System.Collections.ArrayList
    $deadline = (Get-Date).AddSeconds(120 + 15 * $Rounds)
    $done = $false
    while (-not $done -and (Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 200
        if (-not (Test-Path $serial)) { continue }
        # QEMU holds the file open for writing.
        $stream = New-Object IO.FileStream($serial, [IO.FileMode]::Open, [IO.FileAccess]::Read,
                                           [IO.FileShare]::ReadWrite)
        try { $text = (New-Object IO.StreamReader($stream)).ReadToEnd() } finally { $stream.Dispose() }
        if (-not $settings -and $text -match 'STRESS rounds=(\d+) cell=(\d+) step=(\d+)[^\n]*') {
            $settings = @{ Cell = [int]$Matches[2]; Step = [int]$Matches[3] }
            Write-Host $Matches[0]
        }
        foreach ($match in [regex]::Matches($text, 'GRID round=(\d+) width=(\d+) height=(\d+)[^\n]*\n')) {
            $round = [int]$match.Groups[1].Value
            if ($checked.ContainsKey($round)) { continue }
            $checked[$round] = $true
            Start-Sleep -Milliseconds 500      # let the last batch land
            $png = Join-Path $OutDir ('round-{0:D2}.png' -f $round)
            Send-Hmp "screendump $($png -replace '\\', '/') -f png" | Out-Null
            $wait = (Get-Date).AddSeconds(5)
            while (-not (Test-Path $png) -and (Get-Date) -lt $wait) { Start-Sleep -Milliseconds 100 }
            $verdict = if (Test-Path $png) {
                [ViogpuTest.StressCheck]::Check($png, $round, [int]$match.Groups[2].Value,
                                                [int]$match.Groups[3].Value, $settings.Cell, $settings.Step)
            } else { 'no screenshot' }
            $line = "$($match.Value.Trim()) => $verdict"
            Write-Host $line
            [void]$results.Add([pscustomobject]@{ Round = $round; Ok = $verdict -like 'ok*'; Line = $line })
        }
        if ($text -match 'STRESS done') { $done = $true }
        foreach ($match in [regex]::Matches($text, 'ERROR[^\n]*')) {
            if (-not $checked.ContainsKey($match.Value)) { $checked[$match.Value] = $true; Write-Host $match.Value }
        }
    }

    $failed = @($results | Where-Object { -not $_.Ok }).Count
    $summary = "stress: $($results.Count) of $Rounds rounds checked, $failed wrong$(if (-not $done) { ', guest did not finish' })"
    Write-Host $summary
    $results | ForEach-Object { $_.Line } | Set-Content (Join-Path $OutDir 'results.txt')
    Add-Content (Join-Path $OutDir 'results.txt') $summary
    if ($Config -eq 'chk') {
        Get-DriverLog -Brief | Where-Object { $_ -match 'assert|fail|error|timeout|reset' } |
            Select-Object -First 40 | ForEach-Object { Write-Host "log: $_" }
        Copy-Item (Join-Path $script:TestDir 'debug.log') $OutDir -ErrorAction SilentlyContinue
    }
    Write-Host "Results in $OutDir"
}
finally {
    Stop-TestVm
}
