# SPDX-License-Identifier: GPL-3.0-or-later
# Runs all kinds of load in turn, with a restart before each round, until the
# time is up or something fails. Uses whichever version is active in the VM.
param([int]$Minutes = 60)
. "$PSScriptRoot\vm.ps1"
$end = (Get-Date).AddMinutes($Minutes); $round = 0; $done = @{}
function Invoke-InVm([scriptblock]$Do, $Argument, [int]$Seconds) {
    $j = Start-Job -ArgumentList $PSScriptRoot, "$Do", $Argument { param($d, $do, $arg) . "$d\vm.ps1"; $s = New-XrSession 90; Invoke-Command $s -ArgumentList $arg ([scriptblock]::Create($do)) }
    if (Wait-Job $j -Timeout $Seconds) { Receive-Job $j 2>&1 | ForEach-Object { "$_" } } else { Stop-Job $j; 'FAIL: no answer' }
    Remove-Job $j -Force
}
while ((Get-Date) -lt $end) {
    $round++
    $boot = @(Invoke-InVm { (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.Ticks; shutdown /r /f /t 0 } $null 60)[0]
    foreach ($i in 1..20) {
        Start-Sleep 10
        $new = @(Invoke-InVm { (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.Ticks } $null 60)
        if ($new[0] -match '^\d+$' -and $new[0] -ne $boot) { break }
    }
    $new = @(Invoke-InVm { Start-Sleep 50; (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.Ticks; (Get-CimInstance Win32_PageFileUsage | Measure-Object AllocatedBaseSize -Sum).Sum } $null 170)
    if ($new[0] -eq $boot -or [int]$new[1] -lt 5000) { "round $round FAIL after the restart: $new"; return }
    foreach ($t in 'apps 8 700 30', 'full', 'apps 10 700 30', 'pressure', 'apps 12 700 30', 'full' | Sort-Object { Get-Random }) {
        $o = switch -Wildcard ($t) {
            'apps*' { Invoke-InVm { param($l) $env:XRAM_SAMPLE = 'C:\xram\sample.bin'; cmd /c "C:\xram\bench.exe $l 2>&1" } $t 200 }
            'full' { powershell -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot\oom.ps1" -HogMB 7000 }
            'pressure' { powershell -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot\pressure.ps1" }
        }
        $now = @(Invoke-InVm { (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.Ticks } $null 100)[0]
        $ok = "$o" -match 'PASS|no wrong data' -and "$o" -notmatch 'FAIL|crash' -and $now -eq $new[0]
        if (-not $ok) { "round $round FAIL in '$t' at $(Get-Date -Format HH:mm:ss): boot changed: $($now -ne $new[0]); $("$o".Substring(0, [Math]::Min(700, "$o".Length)))"; return }
        $done[($t -split ' ')[0]]++
    }
    # without the driver: how often Windows lost connections to the disk
    Invoke-InVm { if ((Get-Service xramd -ErrorAction SilentlyContinue).Status -eq 'Running') { "  $((& 'C:\Program Files\xram\xramd.exe' status) -replace '.*(errors:.*?); .*?(resets.*?), added.*?(slowest.*)', '$1; $2; $3'); lost: $(@(Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'iScsiPrt'; Id = 20; StartTime = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime } -ErrorAction SilentlyContinue).Count)" } } $null 60
    "$(Get-Date -Format HH:mm) round ${round}: all passed (so far: $(($done.GetEnumerator() | Sort-Object Name | ForEach-Object { "$($_.Name) $($_.Value)" }) -join ', '))"
}
"SOAK PASSED: $round rounds in $Minutes minutes"
