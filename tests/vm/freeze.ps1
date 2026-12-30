# SPDX-License-Identifier: GPL-3.0-or-later
# For a VM that no longer answers: forces a crash dump, fetches it to out\dumps
# and prints memory use and the stacks of the given processes.
param([string]$Processes = 'xramd.exe,hog.exe', [string]$Extra = '', [switch]$Fetch)
. "$PSScriptRoot\vm.ps1"
$dir = "$XrRoot\out\dumps"; $null = New-Item -ItemType Directory -Force $dir
if (-not $Fetch) { Debug-VM $XrVm -InjectNonMaskableInterrupt -Force }
Start-Sleep 22
# The restart after the dump does not always work, but a cold start does
if ((Get-VM $XrVm).Heartbeat -notmatch "^Ok") { Start-Sleep 12 }
if ((Get-VM $XrVm).Heartbeat -notmatch "^Ok") { Stop-VM $XrVm -TurnOff -Force -ErrorAction SilentlyContinue; Start-VM $XrVm }
$s = New-XrSession 90
Invoke-Command $s {
    foreach ($i in 1..15) { $m = Get-Item C:\Windows\MEMORY.DMP -ErrorAction SilentlyContinue; if ($m -and $m.LastWriteTime -gt (Get-Date).AddMinutes(-4)) { break }; Start-Sleep 2 }
    "dump of $($m.LastWriteTime), $([int]($m.Length / 1MB)) MB"
    Get-Content C:\xram\compat\xramd.txt -Tail 6 -ErrorAction SilentlyContinue
}
Copy-Item C:\Windows\MEMORY.DMP "$dir\freeze.dmp" -FromSession $s -Force
$c = @('.reload /f nt', '!vm 1') + ($Processes -split ',' | ForEach-Object { ".echo ==== $_"; "!process 0 17 $_" }) + ($Extra -split ';' | Where-Object { $_ }) + 'q'
$c | Set-Content "$dir\freeze.txt" -Encoding ascii
$p = Start-Process "${env:ProgramFiles(x86)}\Windows Kits\10\Debuggers\x64\kd.exe" "-z `"$dir\freeze.dmp`" -y `"srv*$dir\sym*https://msdl.microsoft.com/download/symbols;$XrRoot\out\compat;$XrRoot\out\driver`" -cf `"$dir\freeze.txt`" -logo `"$dir\freeze.log`"" -PassThru -WindowStyle Hidden
if (-not $p.WaitForExit(120000)) { $p.Kill(); 'the debugger took too long' }
Get-Content "$dir\freeze.log" | Where-Object { $_ -match 'Available Pages|ResAvail|Modified PF|NonPagedPoolNx Usage|Pages For AWE|Free Space|have failed|Committed pages|Commit limit|^\s*====|THREAD |^\s*[0-9a-f`]+ [0-9a-f`]+ : .* : |Ticks:' } |
    ForEach-Object { $_ -replace '^\s*[0-9a-f`]+ [0-9a-f`]+ : .* : ', '      ' -replace '(THREAD \S+)\s+Cid (\S+).*?(WAIT: |RUNNING|READY)', '$1 $2 $3' } | Select-Object -First 400
