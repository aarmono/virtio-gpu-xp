<#
.SYNOPSIS
    Create, install and run the Windows XP test guest under QEMU.

.EXAMPLE
    .\scripts\vm.ps1 create
    .\scripts\vm.ps1 install -Iso D:\iso\xp-sp3.iso
    .\scripts\vm.ps1 run                    # std VGA, for setting the guest up
    .\scripts\vm.ps1 run -Display virtio    # virtio-vga, for driver work
    .\scripts\vm.ps1 run -Display virtio -KernelDebug   # then, in another terminal:
    .\scripts\vm.ps1 debug                  # windbg attached to the guest's COM1

.NOTES
    Kernel debugging needs "/debug /debugport=com1 /baudrate=115200" on the
    guest's boot.ini entry. With -KernelDebug the guest does not start until
    "debug" connects.

    The build output directory is exposed to the guest as a read-only FAT
    USB stick, populated each time "run" starts.

    "qemu-img snapshot -a clean-install vm\xp.qcow2" rolls the guest back to
    the state right after XP setup.

    The guest runs on qemu-system-x86_64 with WHPX (hardware virtualization)
    by default. That needs the Windows "HypervisorPlatform" feature; pass
    -Accel tcg for pure emulation where it is missing.
#>
param(
    [Parameter(Mandatory, Position = 0)]
    [ValidateSet('create', 'install', 'run', 'debug')]
    [string]$Mode,

    [string]$Iso,
    [ValidateSet('std', 'virtio')]
    [string]$Display = 'std',
    [ValidateSet('chk', 'fre')]
    [string]$Config = 'chk',
    [switch]$KernelDebug,
    [ValidateSet('whpx', 'tcg')]
    [string]$Accel = 'whpx',

    [string]$QemuDir = 'C:\Program Files\qemu',
    [string]$WdkRoot = $(if ($env:WDKROOT) { $env:WDKROOT }
                         elseif (Test-Path 'D:\WinDDK\7600.16385.1') { 'D:\WinDDK\7600.16385.1' }
                         else { 'C:\WinDDK\7600.16385.1' }),
    [int]$MemoryMB = 1024,
    [string]$DiskSize = '8G'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$vmDir = Join-Path $root 'vm'
$disk = Join-Path $vmDir 'xp.qcow2'
$pipe = 'viogpu-xp-kd'

function Get-QemuTool([string]$name) {
    $path = Join-Path $QemuDir $name
    if (-not (Test-Path $path)) { throw "$name not found in $QemuDir. Pass -QemuDir." }
    $path
}

function Get-BaseArgs {
    # Only the x86_64 build has WHPX. Its default qemu64 CPU advertises AMD
    # SVM, which an Intel host cannot provide under WHPX, so turn that off.
    @(
        '-machine', 'pc', '-accel', $Accel, '-cpu', 'qemu64,-svm', '-m', $MemoryMB,
        '-drive', "file=$disk,if=ide,index=0,media=disk",
        '-usb', '-device', 'usb-tablet',
        '-nic', 'user,model=rtl8139',
        '-rtc', 'base=localtime'
    )
}

switch ($Mode) {
    'create' {
        if (Test-Path $disk) { throw "$disk already exists; delete it yourself to start over." }
        New-Item -ItemType Directory -Force $vmDir | Out-Null
        & (Get-QemuTool 'qemu-img.exe') create -f qcow2 $disk $DiskSize
    }

    'install' {
        if (-not $Iso -or -not (Test-Path $Iso)) { throw 'Pass -Iso <path to the XP SP3 install ISO>.' }
        if (-not (Test-Path $disk)) { throw "Run 'create' first." }
        $qemuArgs = (Get-BaseArgs) + @('-vga', 'std', '-cdrom', $Iso, '-boot', 'd')
        & (Get-QemuTool 'qemu-system-x86_64.exe') @qemuArgs
    }

    'run' {
        if (-not (Test-Path $disk)) { throw "Run 'create' and 'install' first." }
        $qemuArgs = Get-BaseArgs
        if ($Display -eq 'virtio') {
            $qemuArgs += @('-vga', 'none', '-device', 'virtio-vga')
        } else {
            $qemuArgs += @('-vga', 'std')
        }

        # Checked drivers log to port 0xE9; QEMU writes that to vm\debug.log.
        $qemuArgs += @('-debugcon', "file:$vmDir\debug.log")

        # COM1 on a named pipe for kd/windbg. QEMU does not start the guest
        # until a client connects to the pipe, so this is opt-in.
        if ($KernelDebug) {
            Write-Host "Waiting for the debugger: run '.\scripts\vm.ps1 debug' in another terminal."
            $qemuArgs += @('-serial', "pipe:$pipe")
        }

        # Build output as a read-only FAT volume on a USB stick. (An IDE disk
        # cannot be read-only: QEMU exits with "Block node is read-only".)
        $out = Join-Path $vmDir 'share'
        New-Item -ItemType Directory -Force $out | Out-Null
        foreach ($f in "miniport\viogpu.inf",
                       "tools\drvinst\obj${Config}_wxp_x86\i386\drvinst.exe",
                       "tools\viogpusvc\obj${Config}_wxp_x86\i386\viogpusvc.exe",
                       "tools\ddtest\obj${Config}_wxp_x86\i386\ddtest.exe",
                       "miniport\obj${Config}_wxp_x86\i386\viogpu.sys",
                       "miniport\obj${Config}_wxp_x86\i386\viogpu.pdb",
                       "display\obj${Config}_wxp_x86\i386\viogpud.dll",
                       "display\obj${Config}_wxp_x86\i386\viogpud.pdb") {
            $src = Join-Path $root $f
            if (Test-Path $src) { Copy-Item $src $out -Force }
        }
        $qemuArgs += @('-drive', "if=none,id=share,file=fat:$out,format=raw,readonly=on",
                       '-device', 'usb-storage,drive=share')

        if ($Iso) { $qemuArgs += @('-cdrom', $Iso) }
        & (Get-QemuTool 'qemu-system-x86_64.exe') @qemuArgs
    }

    'debug' {
        $windbg = Join-Path $WdkRoot 'Debuggers\windbg.exe'
        $symbols = "srv*$vmDir\symbols*https://msdl.microsoft.com/download/symbols;" +
                   "$root\miniport\obj${Config}_wxp_x86\i386;$root\display\obj${Config}_wxp_x86\i386"
        & $windbg -k "com:pipe,port=\\.\pipe\$pipe,resets=0,reconnect" -y $symbols -srcpath $root
    }
}
