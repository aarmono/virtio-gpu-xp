<#
.SYNOPSIS
    Make vm\xp-bench.qcow2, the disk scripts\bench.ps1 compares drivers on.

.DESCRIPTION
    Copies vm\xp.qcow2 (which already has this driver and a working std VGA
    driver), installs the free build of this driver over it with its
    measurement controls allowed (Enable-DriverTuning), then the Red Hat QXL
    driver on qxl-vga, each followed by a clean shutdown. Takes about ten
    minutes and drives the guest through testlib.ps1.

        .\scripts\bench-setup.ps1 -QxlDir vm\drivers\qxl-xp\x\xp\x86

    QxlDir holds qxl.inf, qxl.cat, qxl.sys and qxldd.dll from qxl_xp_x86.zip
    (spice-space.org, download/windows/qxl/qxl-0.1-21/, the last release with
    an XP build). Build the free configuration first (build.cmd fre).
#>
param(
    [Parameter(Mandatory)][string]$QxlDir,
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'testlib.ps1')
$root = Split-Path $PSScriptRoot -Parent
$source = Join-Path $root 'vm\xp.qcow2'
$disk = Join-Path $root 'vm\xp-bench.qcow2'

function Stop-Guest {
    Invoke-GuestRun 'shutdown -s -t 0'
    $deadline = (Get-Date).AddSeconds(180)
    while ((Get-TestQemuProcess) -and (Get-Date) -lt $deadline) { Start-Sleep 5 }
    if (Get-TestQemuProcess) { throw 'The guest did not shut down.' }
}

if ((Test-Path $disk) -and -not $Force) { throw "$disk exists; pass -Force to replace it." }
Copy-Item $source $disk -Force

Write-Host 'virtio-vga: installing the free build'
Start-TestVm -Vga virtio -Disk $disk -Config fre -Persist | Write-Host
Start-Sleep 75
Enable-DriverTuning
Update-Driver
Stop-Guest

Write-Host 'qxl-vga: installing the QXL driver'
$qxl = 'qxl.inf', 'qxl.cat', 'qxl.sys', 'qxldd.dll' | ForEach-Object { Join-Path $QxlDir $_ }
Start-TestVm -Vga qxl -Disk $disk -Config fre -Persist -ShareFiles $qxl | Write-Host
Start-Sleep 75
Install-Driver -CommandLine 'e:\drvinst.exe e:\qxl.inf PCI\VEN_1B36&DEV_0100'
Stop-Guest

Write-Host "Done: $disk"
