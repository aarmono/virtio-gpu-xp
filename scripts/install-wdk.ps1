<#
.SYNOPSIS
    Download WDK 7.1 from Microsoft and unpack the parts build.cmd needs.

.DESCRIPTION
    Used by the GitHub Actions build (.github\workflows\build.yml), which has
    no WDK. It downloads the WDK 7.1 ISO, mounts it, and unpacks the x86 build
    tools, headers and libraries with an administrative msiexec install, which
    copies files without registering anything. Prints the WDK root (the folder
    holding bin\setenv.bat) and, under GitHub Actions, sets WDKROOT for later
    steps.

    The ISO is tried from Microsoft first, then from two archived copies in
    case Microsoft takes it down. Whichever site serves it, the file must
    match the pinned SHA-256 or it is rejected.

.EXAMPLE
    .\scripts\install-wdk.ps1 -Dest D:\WinDDK-ci -Iso $env:USERPROFILE\Downloads\GRMWDK_EN_7600_1.ISO
#>
param(
    # Where the WDK is unpacked. Must not contain spaces.
    [Parameter(Mandatory)] [string] $Dest,
    # An ISO already on disk; skips the download.
    [string] $Iso = '',
    # Where the ISO is downloaded (about 620 MB) and msiexec's logs are kept.
    [string] $Work = (Join-Path $env:TEMP 'wdk-download'),
    # Tried in order until one gives a file with the right hash.
    [string[]] $IsoUrls = @(
        'https://download.microsoft.com/download/4/A/2/4A25C7D5-EFBE-4182-B6A9-AE6850409A78/GRMWDK_EN_7600_1.ISO',
        'https://archive.org/download/grmwdk-en-7600-1/GRMWDK_EN_7600_1.ISO',
        'https://web.archive.org/web/20261112184936id_/https://download.microsoft.com/download/4/A/2/4A25C7D5-EFBE-4182-B6A9-AE6850409A78/GRMWDK_EN_7600_1.ISO'
    ),
    # SHA-256 of GRMWDK_EN_7600_1.ISO (649,877,504 bytes; SHA-1
    # DE6ABDB8EB4E08942ADD4AA270C763ED4E3D8242, matching archive.org's copy).
    [string] $IsoSha256 = '5EDC723B50EA28A070CAD361DD0927DF402B7A861A036BBCF11D27EBBA77657D'
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest is very slow with its progress bar

if ($Dest -match ' ') { throw "Dest must not contain spaces (the WDK's build tool cannot cope): $Dest" }

# The MSIs in the ISO's WDK folder that build.cmd needs for an XP x86 build:
# compiler, linker and build.exe; headers; and the Win7 and XP x86 libraries.
$packages = 'buildtools_x86fre', 'headers', 'libs_x86fre', 'wxplibs_x86fre'

function Find-WdkRoot {
    # An administrative install keeps the MSI's own folder layout under
    # TARGETDIR, so find the root by its setenv.bat rather than assume it.
    $setenv = Get-ChildItem $Dest -Recurse -Filter setenv.bat -ErrorAction SilentlyContinue |
        Where-Object { $_.Directory.Name -eq 'bin' } | Select-Object -First 1
    if ($setenv) { $setenv.Directory.Parent.FullName }
}

function Publish-WdkRoot([string] $root) {
    if ($root -match ' ') { throw "WDK root contains a space: $root" }
    Write-Host "WDK root: $root"
    if ($env:GITHUB_ENV) { "WDKROOT=$root" | Out-File -FilePath $env:GITHUB_ENV -Encoding utf8 -Append }
    $root
}

# Already unpacked (a cache hit in CI): nothing to download.
$existing = Find-WdkRoot
if ($existing) { Publish-WdkRoot $existing; return }

function Test-IsoHash([string] $path) {
    $hash = (Get-FileHash $path -Algorithm SHA256).Hash
    if ($hash -eq $IsoSha256.ToUpperInvariant()) { return $true }
    Write-Warning "$path has SHA-256 $hash, expected $IsoSha256"
    $false
}

New-Item -ItemType Directory -Force $Dest, $Work | Out-Null

if ($Iso) {
    $Iso = (Resolve-Path $Iso).Path
    if (-not (Test-IsoHash $Iso)) { throw "Not the expected WDK 7.1 ISO: $Iso" }
} else {
    $Iso = Join-Path $Work 'GRMWDK_EN_7600_1.ISO'
    if ((Test-Path $Iso) -and -not (Test-IsoHash $Iso)) { Remove-Item $Iso }
    foreach ($url in $IsoUrls) {
        if (Test-Path $Iso) { break }
        Write-Host "Downloading $url"
        try {
            Invoke-WebRequest -Uri $url -OutFile "$Iso.part" -UseBasicParsing
        } catch {
            Write-Warning "Download failed: $($_.Exception.Message)"
            continue
        }
        if (Test-IsoHash "$Iso.part") { Move-Item "$Iso.part" $Iso }
        else { Remove-Item "$Iso.part" }
    }
    if (-not (Test-Path $Iso)) { throw 'No source gave the WDK 7.1 ISO with the expected hash.' }
}
Write-Host "Using $Iso"

$image = Mount-DiskImage -ImagePath $Iso -PassThru
try {
    $letter = ($image | Get-Volume).DriveLetter
    $wdk = "${letter}:\WDK"
    foreach ($p in $packages) {
        $msi = Join-Path $wdk "$p.msi"
        if (-not (Test-Path $msi)) { throw "Not in the ISO: $msi" }
        Write-Host "Unpacking $p"
        $log = Join-Path $Work "$p.log"
        $proc = Start-Process msiexec.exe -Wait -PassThru -ArgumentList @(
            '/a', "`"$msi`"", '/qn', "TARGETDIR=`"$Dest`"", '/l*', "`"$log`"")
        if ($proc.ExitCode -ne 0) { throw "msiexec failed on $p with exit code $($proc.ExitCode); see $log" }
    }
} finally {
    Dismount-DiskImage -ImagePath $Iso | Out-Null
}

$root = Find-WdkRoot
if (-not $root) { throw "bin\setenv.bat not found under $Dest" }
Publish-WdkRoot $root
