# vm-common.ps1 -- shared helpers for the VirtualBox/QEMU VM scripts.
#
# WHY THIS FILE EXISTS
#   These scripts used to hardcode three things that are specific to one
#   developer's machine:
#     · the VBoxManage.exe path
#     · the VM name (a machine-specific scratch VM name)
#     · the ISO location (an old build/ layout that no longer exists)
#   That made them unusable on any other machine and, worse, silently wrong
#   here too (the ISO really lives under 内核源码/AuraOS生成/).
#
#   Now everything is resolved at run time: env/PATH first, then the usual
#   install locations, and any value can be overridden by a parameter.
#
# ASCII-ONLY on purpose: PowerShell 5.1 reads .ps1 as ANSI when there is no BOM,
# so non-ASCII text here would be corrupted into syntax errors.

# Default names/locations -- generic, not tied to one machine.
$script:AuraDefaultVmName = 'AuraOS_Test'

function Resolve-VBoxManage {
    <#
      Find VBoxManage.exe.
      Order: explicit parameter -> PATH -> Program Files -> Program Files(x86).
    #>
    param([string]$Explicit)

    if ($Explicit) {
        if (Test-Path $Explicit) { return (Resolve-Path $Explicit).Path }
        throw "VBoxManage not found at the path given by -VBoxManage: $Explicit"
    }
    if ($env:VBOXMANAGE) {
        if (Test-Path $env:VBOXMANAGE) { return (Resolve-Path $env:VBOXMANAGE).Path }
    }
    $cmd = Get-Command VBoxManage.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }

    $pf   = $env:ProgramFiles
    $pf86 = ${env:ProgramFiles(x86)}
    $cands = @()
    if ($pf)   { $cands += (Join-Path $pf   'Oracle\VirtualBox\VBoxManage.exe') }
    if ($pf86) { $cands += (Join-Path $pf86 'Oracle\VirtualBox\VBoxManage.exe') }
    foreach ($p in $cands) {
        if (Test-Path $p) { return (Resolve-Path $p).Path }
    }
    throw ("VBoxManage.exe not found. Install VirtualBox, add it to PATH, " +
           "or pass -VBoxManage <path>.")
}

function Get-AuraRepoRoot {
    <#
      Repo root = two levels above this script (scripts/ -> repo root).
    #>
    param([string]$ScriptPath)
    $here = Split-Path -Parent $ScriptPath
    return (Split-Path -Parent $here)
}

function Resolve-AuraIso {
    <#
      Find the built ISO. Default layout is 内核源码/AuraOS生成/AuraOS.iso
      (see 内核源码/Makefile: BUILD_DIR = AuraOS生成, ISO = $(BUILD_DIR)/AuraOS.iso).
      Older layouts are still accepted so the script keeps working if the
      build directory moves.
    #>
    param([string]$RepoRoot, [string]$Explicit)

    if ($Explicit) {
        if (Test-Path $Explicit) { return (Resolve-Path $Explicit).Path }
        throw "ISO not found at the path given by -Iso: $Explicit"
    }
    $cands = @(
        (Join-Path $RepoRoot '内核源码\AuraOS生成\AuraOS.iso'),
        (Join-Path $RepoRoot '内核源码\build\AuraOS.iso'),
        (Join-Path $RepoRoot 'build\AuraOS.iso'),
        (Join-Path $RepoRoot 'AuraOS.iso')
    )
    foreach ($p in $cands) {
        if (Test-Path $p) { return (Resolve-Path $p).Path }
    }

    # Fallback: search the tree. This keeps the script working even if the
    # build directory is renamed -- and it does not rely on the Chinese
    # directory names above matching byte-for-byte.
    $hit = Get-ChildItem -Path $RepoRoot -Recurse -Filter 'AuraOS.iso' `
               -File -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($hit) { return $hit.FullName }

    throw ("AuraOS.iso not found. Build it first:  make iso`n" +
           "Searched:`n  " + ($cands -join "`n  ") + "`n  and a recursive search under the repo root.")
}

function Get-AuraArtifactDir {
    <#
      Where to put serial log / screenshot. Prefer the build output dir
      (already gitignored), else a temp dir.
    #>
    param([string]$RepoRoot, [string]$Explicit)

    if ($Explicit) {
        if (-not (Test-Path $Explicit)) {
            New-Item -ItemType Directory -Path $Explicit -Force | Out-Null
        }
        return (Resolve-Path $Explicit).Path
    }
    $b = Join-Path $RepoRoot '内核源码\AuraOS生成'
    if (Test-Path $b) { return (Resolve-Path $b).Path }

    $t = Join-Path $env:TEMP 'aura-vm'
    if (-not (Test-Path $t)) { New-Item -ItemType Directory -Path $t -Force | Out-Null }
    return $t
}
