# SPDX-License-Identifier: GPL-3.0-or-later
# Fills the test VM's memory with incompressible data. Expected: xram closes the
# large program, the small one survives, and Windows keeps running. Works with the
# driver and with xramd, whichever is running.
param([int]$HogMB = 7000)
. "$PSScriptRoot\vm.ps1"
# Runs a block in the guest, giving up after a time limit even if the guest hangs.
function Invoke-Limited([int]$Seconds, [scriptblock]$Block, $Arg) {
    $j = Start-Job -ArgumentList $PSScriptRoot, "$Block", $Arg {
        param($dir, $block, $arg)
        . "$dir\vm.ps1"
        $s = New-XrSession 20
        Invoke-Command $s -ScriptBlock ([scriptblock]::Create($block)) -ArgumentList $arg
    }
    if (Wait-Job $j -Timeout $Seconds) { Receive-Job $j -ErrorAction SilentlyContinue } else { Stop-Job $j }
}
$start = Invoke-Limited 35 {
    $log = if ((Get-Service xramd -ErrorAction SilentlyContinue).Status -eq "Running") { "C:\Program Files\xram\xramd.log" } elseif (Get-Process xramd -ErrorAction SilentlyContinue) { "C:\xram\compat\xramd.txt" } else { "C:\Program Files\xram\xram.log" }
    Get-Process hog, small, xramtest -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep 1
    Copy-Item C:\xram\pkg\xramtest.exe C:\xram\hog.exe -Force
    Copy-Item C:\xram\pkg\xramtest.exe C:\xram\small.exe -Force
    Remove-Item C:\xram\hog.txt, C:\xram\small.txt -ErrorAction SilentlyContinue
    # Delayed through a scheduled task, so that this session is gone before memory fills.
    $cmd = "Start-Process C:\xram\small.exe 'mem 200 45' -RedirectStandardOutput C:\xram\small.txt -WindowStyle Hidden; Start-Sleep 2; Start-Process C:\xram\hog.exe 'mem $($args[0]) 45 100' -RedirectStandardOutput C:\xram\hog.txt -WindowStyle Hidden"
    $a = New-ScheduledTaskAction -Execute powershell.exe -Argument "-NoProfile -Command `"$cmd`""
    Register-ScheduledTask oom -Action $a -User SYSTEM -RunLevel Highest -Force | Out-Null
    Start-ScheduledTask oom
    [pscustomobject]@{ Boot = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.Ticks; Closed = @(Select-String 'closed hog\.exe' $log).Count }
} $HogMB
if (-not $start) { 'FAIL: could not start the test'; exit 1 }
Start-Sleep 28
$r = Invoke-Limited 40 {
    $log = if ((Get-Service xramd -ErrorAction SilentlyContinue).Status -eq "Running") { "C:\Program Files\xram\xramd.log" } elseif (Get-Process xramd -ErrorAction SilentlyContinue) { "C:\xram\compat\xramd.txt" } else { "C:\Program Files\xram\xram.log" }
    [pscustomobject]@{
        Boot = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.Ticks
        Hog = [bool](Get-Process hog -ErrorAction SilentlyContinue); Small = [bool](Get-Process small -ErrorAction SilentlyContinue)
        FreeMB = [int]((Get-CimInstance Win32_OperatingSystem).FreePhysicalMemory / 1KB)
        Closed = @(Select-String 'closed hog\.exe' $log).Count
        HogOut = (Get-Content C:\xram\hog.txt) -join ' | '; SmallOut = (Get-Content C:\xram\small.txt -Tail 1)
        Log = (Get-Content $log | Where-Object { $_ -notmatch "^stored" } | Select-Object -Last 4) -join ' | '
        Status = if ($log -match "xramd") { (Get-Content $log | Where-Object { $_ -match "^stored" } | Select-Object -Last 1) } else { (cmd /c 'C:\xram\pkg\xramctl.exe status 2>&1') -join "`n" }
    }
}
$v = Get-VM $XrVm
"VM: heartbeat $($v.Heartbeat), CPU $($v.CPUUsage)%"
if (-not $r) { 'FAIL: the VM does not answer'; exit 1 }
$r | Format-List HogOut, SmallOut, FreeMB, Log, Status
if ($r.Boot -ne $start.Boot) { 'FAIL: Windows crashed'; exit 1 }
if ($r.HogOut -notmatch 'committed') { 'FAIL: the large program never got its memory, so nothing was tested'; exit 1 }
if ($r.Hog) { 'FAIL: the large program is still running'; exit 1 }
if (-not $r.Small) { 'FAIL: the small program did not survive'; exit 1 }
if ($r.Closed -ne $start.Closed + 1) { 'FAIL: the guard did not close it'; exit 1 }
'PASS'
