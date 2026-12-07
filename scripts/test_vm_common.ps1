# test_vm_common.ps1 -- smoke-test the vm-common helpers (run with -ExecutionPolicy Bypass)
$ErrorActionPreference = "Continue"
. (Join-Path $PSScriptRoot 'vm-common.ps1')

Write-Host "=== Resolve-VBoxManage ==="
try {
    $v = Resolve-VBoxManage
    Write-Host ("  OK: " + $v) -ForegroundColor Green
} catch {
    Write-Host ("  FAIL: " + $_.Exception.Message) -ForegroundColor Yellow
}

Write-Host ""
Write-Host "=== Get-AuraRepoRoot ==="
$root = Get-AuraRepoRoot -ScriptPath (Join-Path $PSScriptRoot 'run_vbox_test.ps1')
Write-Host ("  root: " + $root)
Write-Host ("  exists: " + (Test-Path $root))

Write-Host ""
Write-Host "=== Resolve-AuraIso (no ISO built -> expect friendly error) ==="
try {
    $i = Resolve-AuraIso -RepoRoot $root
    Write-Host ("  OK: " + $i) -ForegroundColor Green
} catch {
    $first = ($_.Exception.Message -split "`n")[0]
    Write-Host ("  expected error: " + $first) -ForegroundColor Yellow
}

Write-Host ""
Write-Host "=== Get-AuraArtifactDir ==="
try {
    $d = Get-AuraArtifactDir -RepoRoot $root
    Write-Host ("  dir: " + $d)
} catch {
    Write-Host ("  FAIL: " + $_.Exception.Message) -ForegroundColor Yellow
}
