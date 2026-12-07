<#
AuraOS — QEMU 启动器（WHPX 硬件加速，失败自动回退 TCG）

用法示例：
    powershell -ExecutionPolicy Bypass -File scripts\run_qemu.ps1
    powershell -ExecutionPolicy Bypass -File scripts\run_qemu.ps1 -Mode virtio -Smp 4 -Mem 4096
    powershell -ExecutionPolicy Bypass -File scripts\run_qemu.ps1 -NoAccel

为什么先复制 ISO：QEMU 在 Windows 上打不开含中文的路径；本脚本把 ISO 同步到
纯 ASCII 的 %USERPROFILE%\.aura-qemu\ 下再启动。
#>
param(
    [ValidateSet('compat', 'virtio')][string]$Mode = 'compat',
    [string]$Iso = '',
    [int]$Mem = 2048,
    [int]$Smp = 1,
    [string]$Disk = '',
    [switch]$CreateDisk,
    [switch]$NoAccel,
    [switch]$Paused
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
if (-not (Test-Path (Join-Path $root '内核源码'))) {
    Write-Host "无法定位仓库根目录（当前推断: $root）" -ForegroundColor Red
    exit 1
}

# ---- 定位 qemu（常见安装位置；也可自行加入 PATH）----
$qemu = (Get-Command qemu-system-x86_64.exe -ErrorAction SilentlyContinue).Source
if (-not $qemu) {
    foreach ($p in @(
        (Join-Path $env:USERPROFILE 'msys2\ucrt64\bin\qemu-system-x86_64.exe'),
        'C:\msys2\ucrt64\bin\qemu-system-x86_64.exe',
        'C:\Program Files\qemu\qemu-system-x86_64.exe')) {
        if (Test-Path $p) { $qemu = $p; break }
    }
}
if (-not $qemu) {
    Write-Host "找不到 qemu-system-x86_64.exe，请安装 QEMU 或把它加入 PATH。" -ForegroundColor Red
    exit 1
}

# ---- ISO ----
if (-not $Iso) { $Iso = Join-Path $root '内核源码\AuraOS生成\AuraOS.iso' }
if (-not (Test-Path $Iso)) {
    Write-Host "找不到 ISO: $Iso`n先构建: bash scripts/build_all.sh" -ForegroundColor Red
    exit 1
}
$vmDir  = Join-Path $env:USERPROFILE '.aura-qemu'
$isoRun = Join-Path $vmDir 'AuraOS.iso'
if (-not (Test-Path $vmDir)) { New-Item -ItemType Directory -Force -Path $vmDir | Out-Null }
$src = Get-Item $Iso
$needCopy = $true
if (Test-Path $isoRun) {
    $old = Get-Item $isoRun
    if ($old.Length -eq $src.Length -and $old.LastWriteTime -ge $src.LastWriteTime) { $needCopy = $false }
}
if ($needCopy) { Copy-Item $Iso -Destination $isoRun -Force }

if (-not $NoAccel) {
    $busy = @(Get-Process -Name 'VirtualBoxVM', 'vmware-vmx' -ErrorAction SilentlyContinue)
    if ($busy.Count -gt 0) {
        Write-Host "提示: $((($busy.ProcessName | Sort-Object -Unique) -join ',')) 正在运行，WHPX 需要独占 VT-x。" -ForegroundColor Yellow
    }
}
if ($Disk -and $CreateDisk -and -not (Test-Path $Disk)) {
    & (Join-Path (Split-Path $qemu) 'qemu-img.exe') create -f qcow2 $Disk 512M | Out-Null
}

$serialLog = Join-Path $vmDir 'serial.log'
if (Test-Path $serialLog) { Remove-Item $serialLog -Force -ErrorAction SilentlyContinue }

$a = @('-M', 'q35', '-m', "$Mem", '-smp', "$Smp", '-boot', 'd', '-cdrom', $isoRun,
       '-name', 'AuraOS', '-rtc', 'base=localtime', '-serial', "file:$serialLog", '-monitor', 'none')
if ($NoAccel) { $a += @('-accel', 'tcg') } else { $a += @('-accel', 'whpx', '-accel', 'tcg') }
if ($Paused) { $a += @('-S') }

switch ($Mode) {
    'compat' {
        $a += @('-vga', 'std',
                '-netdev', 'user,id=n0', '-device', 'e1000e,netdev=n0',
                '-display', 'gtk,zoom-to-fit=on,grab-on-hover=on')
        if ($Disk) { $a += @('-drive', "file=$Disk,if=none,id=d0,format=qcow2", '-device', 'ide-hd,drive=d0,bus=ide.1') }
    }
    'virtio' {
        $a += @('-device', 'virtio-vga',
                '-netdev', 'user,id=n0', '-device', 'virtio-net-pci,netdev=n0',
                '-device', 'virtio-keyboard-pci', '-device', 'virtio-mouse-pci',
                '-display', 'gtk,zoom-to-fit=on,grab-on-hover=on')
        if ($Disk) { $a += @('-drive', "file=$Disk,if=none,id=d0,format=qcow2", '-device', 'virtio-blk-pci,drive=d0') }
    }
}

Write-Host ("QEMU [{0}] accel={1} smp={2} mem={3}MB" -f $Mode, $(if ($NoAccel) { 'tcg' } else { 'whpx->tcg' }), $Smp, $Mem) -ForegroundColor Cyan
Write-Host ("镜像: $isoRun") -ForegroundColor DarkGray
Write-Host ("串口: $serialLog") -ForegroundColor DarkGray
& $qemu @a
