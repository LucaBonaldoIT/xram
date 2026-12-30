# SPDX-License-Identifier: GPL-3.0-or-later
# Starts xramd (xram without its driver) in the VM, connects Windows' iSCSI
# driver to it, and puts the pagefile there. The VM must have no other swap:
# run mode.ps1 none first.
param([int]$DiskMB = 6144, [switch]$NoPagefile)
$j = Start-Job -ArgumentList $PSScriptRoot, $DiskMB, $NoPagefile.IsPresent {
    param($dir, $mb, $noPagefile)
    . "$dir\vm.ps1"
    $s = New-XrSession 40
    Invoke-Command $s { $null = New-Item -ItemType Directory -Force C:\xram\compat }
    Copy-Item "$XrRoot\out\compat\xramd.exe", "$XrRoot\out\tools\xramctl.exe", "$XrRoot\out\tools\xramtest.exe" C:\xram\compat\ -ToSession $s -Force
    Invoke-Command $s -ArgumentList $mb, $noPagefile {
        param($mb, $noPagefile)
        Set-Location C:\xram\compat
        # As SYSTEM, which may lock memory
        $a = New-ScheduledTaskAction -Execute cmd.exe -Argument "/c C:\xram\compat\xramd.exe $mb > C:\xram\compat\xramd.txt 2>&1"
        $set = New-ScheduledTaskSettingsSet -Priority 4 -ExecutionTimeLimit ([timespan]::Zero)
        $null = Register-ScheduledTask xramd -Action $a -User SYSTEM -RunLevel Highest -Settings $set -Force
        Start-ScheduledTask xramd
        foreach ($i in 1..40) { if ((Get-Content xramd.txt -ErrorAction SilentlyContinue) -match 'ready') { break }; Start-Sleep -Milliseconds 250 }
        Set-Service msiscsi -StartupType Automatic; Start-Service msiscsi
        $r = cmd /c 'iscsicli QAddTargetPortal 127.0.0.1 2>&1'; "add portal: $($r[-1])"
        $r = cmd /c 'iscsicli QLoginTarget iqn.2026-01.io.github.lucabonaldoit:xram 2>&1'; "log in: $($r[-1])"
        Start-Sleep 2
        Get-Disk | Where-Object FriendlyName -like 'XRAM*' | ForEach-Object { "disk $($_.Number): $($_.FriendlyName), $([int]($_.Size / 1MB)) MB, sector $($_.LogicalSectorSize), bus $($_.BusType), $($_.OperationalStatus)" }
        if (-not $noPagefile) { cmd /c '.\xramctl.exe start 2>&1' }
        Get-CimInstance Win32_PageFileUsage | ForEach-Object { "pagefile $($_.Name) $($_.AllocatedBaseSize) MB" }
        Get-Content xramd.txt -Tail 12
    }
}
if (Wait-Job $j -Timeout 100) { Receive-Job $j } else { Receive-Job $j; Stop-Job $j; 'FAIL: the VM does not answer' }
