# run_vbox_test.ps1 -- boot-test AuraOS in a SEPARATE scratch VirtualBox VM.
#
# The scratch VM is created, booted, screenshotted and destroyed. Any VM you
# already have is never touched (we only ever operate on -VmName).
#
# WHY THE SCRATCH VM MIRRORS A KNOWN-GOOD CONFIG (EFI + AHCI + uart1 file):
#   That combination is proven to boot this kernel. If you change firmware or
#   the disk controller here, a boot failure tells you nothing about the kernel.
#
# CHANGED 2026-12-07 -- everything machine-specific is now a parameter:
#   · VBoxManage.exe is located at run time (PATH / Program Files / -VBoxManage)
#   · the VM name defaults to a generic 'AuraOS_Test'
#   · the ISO is found under 内核源码/AuraOS生成/ (the real build output),
#     with older layouts still accepted; override with -Iso
#   Previously these were hardcoded to one machine, and the ISO path pointed at
#   a build/ layout that no longer exists.
#
# ASCII-only on purpose (PowerShell 5.1 reads .ps1 as ANSI without BOM).
param(
  # IMPORTANT: default 90 s. This kernel boots slowly under VirtualBox:
  #   measured -- at 45-50 s it may only reach "memory init" with a few hundred
  #   bytes of log; 90 s reliably reaches the shell prompt.
  #   LESSON: 45 s once made "boot not finished" look like "code regression".
  #   RULE: never conclude "regression" without re-testing at 90 s first.
  [int]$Seconds = 90,

  # Generic by default; pass -VmName to reuse your own scratch VM name.
  [string]$VmName = 'AuraOS_Test',

  # Keep the VM registered after the run (default: delete it).
  [switch]$Keep,

  # IMPORTANT: RAM should match a known-good value (512 MB) unless you are
  # deliberately testing something else. The page allocator derives its base
  # from the largest usable region, so changing RAM changes memory layout.
  [int]$MemoryMB = 512,

  # Overrides -- leave empty to auto-detect.
  [string]$VBoxManage = '',
  [string]$Iso = '',
  [string]$OutDir = ''
)

$ErrorActionPreference = "Continue"
. (Join-Path $PSScriptRoot 'vm-common.ps1')

try {
    $VBM  = Resolve-VBoxManage -Explicit $VBoxManage
    $Root = Get-AuraRepoRoot -ScriptPath $MyInvocation.MyCommand.Path
    $Iso  = Resolve-AuraIso -RepoRoot $Root -Explicit $Iso
    $Dir  = Get-AuraArtifactDir -RepoRoot $Root -Explicit $OutDir
} catch {
    Write-Host ("ERROR: " + $_.Exception.Message) -ForegroundColor Red
    exit 1
}

$Ser  = Join-Path $Dir 'agent_serial.log'
$Shot = Join-Path $Dir 'agent_shot.png'

Write-Host "=== VirtualBox boot test (scratch VM) ===" -ForegroundColor Cyan
Write-Host ("  VBoxManage : {0}" -f $VBM)
Write-Host ("  ISO        : {0} ({1} MB)" -f $Iso, [math]::Round((Get-Item $Iso).Length/1MB,1))
Write-Host ("  VM         : {0}   mem={1}MB cpus=1" -f $VmName, $MemoryMB)
Write-Host ("  Serial     : {0}" -f $Ser)
Write-Host ""

# --- remove previous scratch VM (only this name) ---
$vms = (& $VBM list vms) | Out-String
if ($vms -match [regex]::Escape('"' + $VmName + '"')) {
    & $VBM controlvm $VmName poweroff | Out-Null
    Start-Sleep -Milliseconds 1000
    & $VBM unregistervm $VmName --delete | Out-Null
}
if (Test-Path $Ser)  { Remove-Item $Ser  -Force }
if (Test-Path $Shot) { Remove-Item $Shot -Force }

# --- create VM mirroring the known-good config ---
& $VBM createvm --name $VmName --ostype Other_64 --register | Out-Null
& $VBM modifyvm $VmName `
    --memory $MemoryMB --cpus 1 `
    --firmware efi `
    --vram 16 --graphicscontroller vboxvga `
    --nic1 none --audio-enabled off `
    --boot1 dvd --boot2 none --boot3 none --boot4 none `
    --uart1 0x3F8 4 --uartmode1 file $Ser | Out-Null
& $VBM storagectl $VmName --name AHCI --add sata --controller IntelAhci --portcount 2 --bootable on | Out-Null
& $VBM storageattach $VmName --storagectl AHCI --port 0 --device 0 --type dvddrive --medium $Iso | Out-Null

Write-Host "Starting headless ..." -ForegroundColor Yellow
& $VBM startvm $VmName --type headless | Out-Null
Start-Sleep -Seconds $Seconds

$mi = (& $VBM showvminfo $VmName --machinereadable) | Out-String
$st = ($mi -split "`n" | Where-Object { $_ -match '^VMState=' }) -join ''
Write-Host ("State: {0}" -f $st)

& $VBM controlvm $VmName screenshotpng $Shot 2>&1 | Out-Null
if (Test-Path $Shot) { Write-Host ("Shot : {0} ({1} bytes)" -f $Shot, (Get-Item $Shot).Length) }

& $VBM controlvm $VmName poweroff 2>&1 | Out-Null
Start-Sleep -Milliseconds 1500
if (-not $Keep) { & $VBM unregistervm $VmName --delete 2>&1 | Out-Null }

Write-Host ""
if (Test-Path $Ser) {
    $len = (Get-Item $Ser).Length
    Write-Host ("=== serial: {0} bytes ===" -f $len) -ForegroundColor Green
    if ($len -gt 0) {
        $b = [System.IO.File]::ReadAllBytes($Ser)
        $t = [System.Text.Encoding]::UTF8.GetString($b)
        $lines = $t -split "`r?`n"
        $n = $lines.Count
        $tail = if ($n -gt 55) { $lines[($n-55)..($n-1)] } else { $lines }
        $tail | ForEach-Object { $_ }
    } else {
        Write-Host "(kernel produced no serial output)" -ForegroundColor Red
    }
} else {
    Write-Host "!! serial file not created (VM may not have started)" -ForegroundColor Red
}
