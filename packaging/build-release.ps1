# WSM release packager.
#
# Builds dist\WSM-<ver>-win64\ (and a .zip of it): everything a clean Windows PC needs to set up
# the macOS runtime and run Mac apps, and nothing from this machine (no runtime disk, no apps
# list, no browser cache, no keys). macOS itself is never shipped: setup downloads it from Apple
# on the user's PC.
#
# Layout (paths the code resolves relative to the install root):
#   bin\                      wsm.exe, wsmd.exe, WsmManager.exe, wsmlaunch.exe
#   ui\                       the WSM library and setup wizard
#   src\wsm-guest\...         scripts WSM copies into macOS (install, trim, shrink, first boot)
#   cache\cargo\bin\          reims-ctl.exe + reims-util.exe (runtime owner, OpenCore builder)
#   runtime\reims-ctl\qemu\current\   QEMU with reims-vgpu, x86-64 only, debug info stripped
#   runtime\reims-ctl\prebuilt\       the GPU option ROM and macOS GPU kexts
#   licenses\
param([string]$Version = "0.2.9", [switch]$NoZip, [string]$BinDir = "", [string]$QemuDir = "", [string]$WinUiDir = "")

$ErrorActionPreference = 'Stop'
$root  = Split-Path -Parent $PSScriptRoot
if ($Version -notmatch '^[0-9A-Za-z][0-9A-Za-z._-]*$') { throw 'Invalid package version' }
$stage = Join-Path $root "dist\WSM-$Version-win64"
$zip   = Join-Path $root "dist\WSM-$Version-win64.zip"
$strip = Join-Path $root "toolchains\msys64\clang64\bin\llvm-strip.exe"
if (-not $BinDir) { $BinDir = Join-Path $root 'build\native\bin' }
if (-not $WinUiDir) { $WinUiDir = Join-Path $root 'src\wsm-settings\bin\publish' }

function Copy-Dir($from, $to, [string[]]$excludeFiles = @(), [string[]]$excludeDirs = @()) {
    New-Item -ItemType Directory -Force -Path $to | Out-Null
    $args = @($from, $to, '/E', '/NFL', '/NDL', '/NJH', '/NJS', '/NP', '/R:1', '/W:1')
    if ($excludeFiles.Count) { $args += '/XF'; $args += $excludeFiles }
    if ($excludeDirs.Count)  { $args += '/XD'; $args += $excludeDirs }
    & robocopy @args | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "copy failed: $from -> $to (robocopy $LASTEXITCODE)" }
    $global:LASTEXITCODE = 0
}

# Fresh stage every time.
$distRoot = [IO.Path]::GetFullPath((Join-Path $root 'dist')) + [IO.Path]::DirectorySeparatorChar
if (-not [IO.Path]::GetFullPath($stage).StartsWith($distRoot, [StringComparison]::OrdinalIgnoreCase)) { throw 'Stage must remain inside dist' }
if (Test-Path $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
New-Item -ItemType Directory -Force -Path "$stage\bin", "$stage\licenses" | Out-Null

# 1. WSM native binaries + WinUI 3 WSM Settings app (WsmManager.exe).
foreach ($exe in 'wsm.exe', 'wsmd.exe', 'wsmlaunch.exe') {
    $p = Join-Path $BinDir $exe
    if (-not (Test-Path $p)) { throw "missing $exe - build first (cmake --build build\native)" }
    Copy-Item $p "$stage\bin\" -Force
}
if (Test-Path (Join-Path $WinUiDir 'WsmManager.exe')) {
    Copy-Dir $WinUiDir "$stage\bin"
} elseif (Test-Path (Join-Path $BinDir 'WsmManager.exe')) {
    Copy-Item (Join-Path $BinDir 'WsmManager.exe') "$stage\bin\" -Force
} else {
    throw "missing WinUI 3 WsmManager.exe - publish src\wsm-settings first"
}
foreach ($optExe in @(
    (Join-Path $BinDir 'wsm-vmm.exe'),
    (Join-Path $root 'src\wsm-vmm\target\release\wsm-vmm.exe')
)) {
    if (Test-Path $optExe) {
        Copy-Item $optExe "$stage\bin\wsm-vmm.exe" -Force
        break
    }
}
foreach ($d in 'agent', 'provision', 'macos27') {
    Copy-Dir (Join-Path $root "src\wsm-guest\$d") "$stage\src\wsm-guest\$d"
}
$guestAudio = Join-Path $root 'src\wsm-guest-audio'
if (Test-Path $guestAudio) {
    Copy-Dir $guestAudio "$stage\src\wsm-guest-audio"
}

# 2. The runtime owner.
New-Item -ItemType Directory -Force -Path "$stage\cache\cargo\bin" | Out-Null
foreach ($exe in 'reims-ctl.exe', 'reims-util.exe') { Copy-Item (Join-Path $root "cache\cargo\bin\$exe") "$stage\cache\cargo\bin\" -Force }
Copy-Dir (Join-Path $root 'runtime\reims-ctl\prebuilt') "$stage\runtime\reims-ctl\prebuilt"

# 3. QEMU, as a real folder (reims-ctl loads qemu\current\bin\qemu-system-x86_64.exe).
#    Only what an x86-64 macOS guest uses: no firmware for other CPUs, no second (windowless)
#    QEMU build, no developer tools.
if (-not $QemuDir) { $QemuDir = Join-Path $root 'runtime\reims-ctl\qemu\current' }
$qemu = (Get-Item -LiteralPath $QemuDir).FullName
$t = (Get-Item $qemu).Target; if ($t) { $qemu = @($t)[0] }
$otherCpus = @('edk2-aarch64-*', 'edk2-riscv64-*', 'edk2-loongarch64-*', 'hexagon*', 'hppa-firmware*', 'openbios-*',
               's390-ccw.img', 'slof.bin', 'skiboot.lid', 'u-boot*', 'palcode-clipper', 'opensbi-*', 'npcm*',
               'ast27x0_bootrom.bin', 'QEMU,*.bin', 'vof*.bin', 'pnv-pnor.bin', 'qemu_vga.ndrv', 'dtb')
$devTools  = @('qemu-system-x86_64w.exe', 'qemu-io.exe', 'qemu-nbd.exe', 'qemu-storage-daemon.exe', 'qemu-edid.exe',
               'elf2dmp.exe', '*.exe.debug-orig', '*.pdb', '*.log', '*.jsonl')
Copy-Dir $qemu "$stage\runtime\reims-ctl\qemu\current" ($otherCpus + $devTools) @('include')
# These two files are required by the bundled x86-64 QEMU command line. A package
# without them starts reims-ctl but fails before the guest is created (issue #38).
foreach ($asset in 'share\kvmvapic.bin', 'share\efi-virtio.rom') {
    $p = Join-Path "$stage\runtime\reims-ctl\qemu\current" $asset
    if (-not (Test-Path $p -PathType Leaf)) { throw "missing required QEMU runtime asset in package: $asset" }
}
# The QEMU build must carry WSM's WHPX fixes (nested-virtualization fallback, startup IPIs for
# the extra vCPUs). 0.2.5 was packaged from an older build without them and failed with
# "WHPX: Failed to create a virtual processor" on some PCs (issue #138).
$qexe = [System.IO.File]::ReadAllBytes("$stage\runtime\reims-ctl\qemu\current\bin\qemu-system-x86_64.exe")
$qtext = [System.Text.Encoding]::ASCII.GetString($qexe)
foreach ($marker in 'whpx_forward_startup_ipis', 'continuing without nested virt') {
    if (-not $qtext.Contains($marker)) { throw "bundled QEMU lacks the WHPX fix '$marker': build from the fixed QEMU (-QemuDir)" }
}
if (Test-Path $strip) {
    Get-ChildItem "$stage\runtime\reims-ctl\qemu\current\bin\*.exe" | ForEach-Object { & $strip --strip-debug $_.FullName }
} else { Write-Warning "llvm-strip not found: QEMU ships with debug info (~170 MB more)" }

# 4. Licences (QEMU is GPL-2.0: its source is the reims-vgpu checkout's QEMU tree).
& (Join-Path $PSScriptRoot 'copy-licenses.ps1') -Root $root -Stage $stage -QemuDir $qemu
foreach ($l in @(@('upstream\reims-vgpu\LICENSE', 'LICENSE-reims-vgpu.txt'), @('upstream\metal2vulkan\LICENSE', 'LICENSE-metal2vulkan.txt'),
                 @('upstream\maclator\LICENSE', 'LICENSE-maclator.txt'), @('upstream\rebar\LICENSE', 'LICENSE-rebar.txt'))) {
    $p = Join-Path $root $l[0]; if (Test-Path $p) { Copy-Item $p (Join-Path "$stage\licenses" $l[1]) }
}
foreach ($l in Get-ChildItem $qemu -File -Filter 'COPYING*' -ErrorAction SilentlyContinue) { Copy-Item $l.FullName "$stage\licenses\QEMU-$($l.Name).txt" }
foreach ($l in @('edk2-licenses.txt')) { $p = Join-Path $qemu "share\$l"; if (Test-Path $p) { Copy-Item $p "$stage\licenses\$l" } }
if ($QemuDir -and (Test-Path (Join-Path $PSScriptRoot 'patches\QEMU-SOURCES.txt'))) {
    Copy-Dir (Join-Path $PSScriptRoot 'patches') "$stage\licenses\qemu-patches"
}

# 5. Nothing personal may be in the package.
$leaks = Get-ChildItem $stage -Recurse -Force | Where-Object {
    $_.FullName -match '\\(webview2|EBWebView|vms|installers|base|snapshots)(\\|$)' -or
    $_.Name -in @('apps.json', 'id_ed25519', 'id_ed25519.pub', 'password', 'runtime-ready.json', 'license-acceptance.json', 'recent-apps.txt') -or
    $_.Extension -in @('.qcow2', '.img', '.dmg')
}
if ($leaks) { $leaks | ForEach-Object { Write-Host "  leak: $($_.FullName)" }; throw "the package contains files from this machine" }

$size = (Get-ChildItem $stage -Recurse -File | Measure-Object Length -Sum).Sum
Write-Host ("Staged {0} ({1:N0} MB)" -f $stage, ($size / 1MB))
if (-not $NoZip) {
    if (Test-Path $zip) { Remove-Item -Force $zip }
    & "$env:SystemRoot\System32\tar.exe" -a -cf $zip -C (Split-Path $stage) (Split-Path $stage -Leaf)
    if ($LASTEXITCODE -ne 0) { throw "zip failed" }
    Write-Host ("Packaged {0} ({1:N0} MB)" -f $zip, ((Get-Item $zip).Length / 1MB))
}
