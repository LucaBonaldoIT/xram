# SPDX-License-Identifier: GPL-3.0-or-later
# Starts xramd (xram without its driver) in the VM. Run "mode.ps1 none" first,
# once, so that there is no other swap. -Restart restarts the VM before that.
param([int]$DiskMB = 6144, [switch]$Restart)
# After a crash the first start can fail and leave the VM off or without an answer
if ($Restart) {
    foreach ($try in 1..4) {
        Stop-VM xram-test -TurnOff -Force -ErrorAction SilentlyContinue; Start-VM xram-test
        foreach ($i in 1..14) { if ((Get-VM xram-test).Heartbeat -match "^Ok") { break }; Start-Sleep 2 }
        if ((Get-VM xram-test).Heartbeat -match "^Ok") { break }
    }
    Start-Sleep 4
}
$j = Start-Job -ArgumentList $PSScriptRoot, $DiskMB {
    param($dir, $mb)
    . "$dir\vm.ps1"
    $s = New-XrSession 60
    Invoke-Command $s { $null = New-Item -ItemType Directory -Force C:\xram\compat; if (Get-Process xramd -ErrorAction SilentlyContinue) { throw 'xramd is already running' } }
    Copy-Item "$XrRoot\out\compat\xramd.exe", "$XrRoot\out\tools\xramtest.exe" C:\xram\compat\ -ToSession $s -Force
    Invoke-Command $s -ArgumentList $mb {
        param($mb)
        Set-Location C:\xram\compat
        Remove-Item xramd.txt -ErrorAction SilentlyContinue
        # As SYSTEM, which may lock memory
        $a = New-ScheduledTaskAction -Execute cmd.exe -Argument "/c C:\xram\compat\xramd.exe $mb > C:\xram\compat\xramd.txt 2>&1"
        $set = New-ScheduledTaskSettingsSet -Priority 4 -ExecutionTimeLimit ([timespan]::Zero)
        $null = Register-ScheduledTask xramd -Action $a -User SYSTEM -RunLevel Highest -Settings $set -Force
        Start-ScheduledTask xramd
        foreach ($i in 1..120) { if ((Get-Content xramd.txt -ErrorAction SilentlyContinue) -match '^ready|^error') { break }; Start-Sleep -Milliseconds 500 }
        Get-Content xramd.txt
        "started in $([int]($i / 2)) s; Secure Boot $(Confirm-SecureBootUEFI); pagefile $((Get-CimInstance Win32_PageFileUsage).AllocatedBaseSize) MB"
    }
}
if (Wait-Job $j -Timeout 130) { Receive-Job $j } else { Receive-Job $j; Stop-Job $j; 'FAIL: the VM does not answer' }
