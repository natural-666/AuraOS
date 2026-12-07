# type_in_vm.ps1 -- send keystrokes to a running VM via VBoxManage.
#
# The kernel prints to COM1 but reads input from the PS/2 keyboard, so
# "controlvm keyboardputscancode" is the way to type into it.
#
# CHANGED 2026-12-07 -- no longer tied to one machine:
#   · -VM defaults to the generic scratch name 'AuraOS_Test'
#     (pass -VM <your vm> to target a different one)
#   · VBoxManage.exe is located at run time; override with -VBoxManage
#
# ASCII-only on purpose (PowerShell 5.1 reads .ps1 as ANSI without BOM).
param(
  [Parameter(Mandatory=$true)][string]$Text,
  [switch]$Enter,
  # Target VM name. Default matches run_vbox_test.ps1's scratch VM.
  [string]$VM = 'AuraOS_Test',
  # Override if VBoxManage.exe is not on PATH / in Program Files.
  [string]$VBoxManage = ''
)

$ErrorActionPreference = "Continue"
. (Join-Path $PSScriptRoot 'vm-common.ps1')

try {
    $VBM = Resolve-VBoxManage -Explicit $VBoxManage
} catch {
    Write-Host ("ERROR: " + $_.Exception.Message) -ForegroundColor Red
    exit 1
}

# PS/2 set-1 scancodes: make code, release code = make | 0x80
$map = @{
  'a'='1e'; 'b'='30'; 'c'='2e'; 'd'='20'; 'e'='12'; 'f'='21'; 'g'='22'; 'h'='23'
  'i'='17'; 'j'='24'; 'k'='25'; 'l'='26'; 'm'='32'; 'n'='31'; 'o'='18'; 'p'='19'
  'q'='10'; 'r'='13'; 's'='1f'; 't'='14'; 'u'='16'; 'v'='2f'; 'w'='11'; 'x'='2d'
  'y'='15'; 'z'='2c'
  '1'='02'; '2'='03'; '3'='04'; '4'='05'; '5'='06'; '6'='07'; '7'='08'; '8'='09'
  '9'='0a'; '0'='0b'
  ' '='39'; '-'='0c'; '='='0d'; '/'='35'; '.'='34'; ','='33'; ';'='27'
}
# US keyboard shifted symbols -> PS/2 set-1 make code of the UNSHIFTED key.
# These need Left-Shift held, so they cannot go into $map (that branch sends the
# make code with no Shift). Missing '>' meant shell redirection could not be typed
# at all -- "echo hi > /tmp/a" silently arrived as "echo hi /tmp/a".
$shiftMap = @{
  '!'='02'; '@'='03'; '#'='04'; '$'='05'; '%'='06'; '^'='07'; '&'='08'
  '*'='09'; '('='0a'; ')'='0b'; '_'='0c'; '+'='0d'; '{'='1a'; '}'='1b'
  '|'='2b'; ':'='27'; '"'='28'; '~'='29'; '<'='33'; '>'='34'; '?'='35'
}
$enterKey = '1c'

$seq = @()
foreach ($ch in $Text.ToCharArray()) {
  $k = [string]$ch
  # IMPORTANT: do NOT ToLower() the whole string.
  #   The VFS is case-sensitive (/us/GLYZH != /us/glyzh). The original version
  #   lowercased everything, so "ls /us/GLYZH/WD" arrived as "ls /us/glyzh/wd"
  #   and the terminal reported "directory does not exist".
  #   Uppercase letters are sent as: left-Shift down, make, make-release, Shift up.
  if ($shiftMap.ContainsKey($k)) {
    $base = $shiftMap[$k]
    $seq += '2a'                                    # left Shift down
    $seq += $base
    $seq += ('{0:x2}' -f (([Convert]::ToInt32($base,16)) -bor 0x80))
    $seq += 'aa'                                    # left Shift up
  } elseif ($map.ContainsKey($k)) {
    $seq += $map[$k]
    $seq += ('{0:x2}' -f (([Convert]::ToInt32($map[$k],16)) -bor 0x80))
  } elseif ($map.ContainsKey($k.ToLower())) {
    $base = $map[$k.ToLower()]
    $seq += '2a'                                    # left Shift down
    $seq += $base
    $seq += ('{0:x2}' -f (([Convert]::ToInt32($base,16)) -bor 0x80))
    $seq += 'aa'                                    # left Shift up
  } else {
    Write-Host ("  [skip] unsupported char: {0}" -f $k) -ForegroundColor Yellow
  }
}
if ($Enter) { $seq += $enterKey; $seq += '9c' }

if ($seq.Count -eq 0) { Write-Host "nothing to send"; exit 1 }

# send in small groups to avoid overwhelming the input ring
$batch = 8
for ($i = 0; $i -lt $seq.Count; $i += $batch) {
  $chunk = $seq[$i..([Math]::Min($i+$batch-1, $seq.Count-1))]
  & $VBM controlvm $VM keyboardputscancode @chunk 2>&1 | Out-Null
  Start-Sleep -Milliseconds 30
}
Write-Host ("sent: '{0}'{1} ({2} scancodes)" -f $Text, $(if($Enter){"+Enter"}else{""}), $seq.Count)
