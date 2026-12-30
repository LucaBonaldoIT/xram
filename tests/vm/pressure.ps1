# SPDX-License-Identifier: GPL-3.0-or-later
# Uses more memory than the VM has, with data that compresses well. Expected: it
# completes with no wrong data, and the out-of-memory guard closes nothing.
param([int]$MB = 7000, [int]$Seconds = 45)
$j = Start-Job -ArgumentList $PSScriptRoot, $MB, $Seconds {
    param($dir, $mb, $seconds)
    . "$dir\vm.ps1"
    $s = New-XrSession 20
    Invoke-Command $s -ArgumentList $mb, $seconds {
        param($mb, $seconds)
        $log = if ((Get-Service xramd -ErrorAction SilentlyContinue).Status -eq "Running") { "C:\Program Files\xram\xramd.log" } elseif (Get-Process xramd -ErrorAction SilentlyContinue) { "C:\xram\compat\xramd.txt" } else { "C:\Program Files\xram\xram.log" }
        Get-Process hog, small, xramtest -ErrorAction SilentlyContinue | Stop-Process -Force
        Start-Sleep 1
        $before = @(Select-String 'Memory (was|is) full' $log).Count
        $p = Start-Process C:\xram\pkg\xramtest.exe "mem $mb $seconds" -RedirectStandardOutput C:\xram\mem.txt -PassThru -WindowStyle Hidden
        $null = $p.Handle
        $ended = $p.WaitForExit(($seconds + 25) * 1000)
        Get-Content C:\xram\mem.txt | Select-Object -Last 2
        cmd /c 'C:\xram\pkg\xramctl.exe status 2>&1' | Select-String 'data|RAM|ratio|errors' | ForEach-Object { "$_" }
        $alarms = @(Select-String 'Memory (was|is) full' $log).Count - $before
        if ($ended -and $p.ExitCode -eq 0 -and -not $alarms) { 'PASS' } else { "FAIL: finished $ended, exit code $($p.ExitCode), guard alarms $alarms" }
    }
}
if (Wait-Job $j -Timeout ($Seconds + 60)) { Receive-Job $j } else { Stop-Job $j; 'FAIL: the VM does not answer' }
