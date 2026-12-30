# SPDX-License-Identifier: GPL-3.0-or-later
# Installs xramd as a service in the VM, then restarts Windows several times
# with swap in use, and checks that it shuts down properly and swap returns.
param([int]$Restarts = 3, [int]$FillMB = 6000, [switch]$NoInstall)
. "$PSScriptRoot\vm.ps1"
$s = New-XrSession 60
if (-not $NoInstall) {
    Copy-Item "$PSScriptRoot\..\..\out\compat\xramd.exe" C:\xram\xramd-new.exe -ToSession $s -Force
    Invoke-Command $s {
        if (Get-Service xramswap -ErrorAction SilentlyContinue) { "driver version: $(C:\xram\pkg\xramctl.exe uninstall)" }
        Unregister-ScheduledTask xramd -Confirm:$false -ErrorAction SilentlyContinue
        C:\xram\xramd-new.exe install --experimental
    }
}
foreach ($i in 0..$Restarts) {
    $fill = if ($i -and $FillMB) { $FillMB } else { 0 }
    $before = Invoke-Command $s -ArgumentList $fill {
        param($mb)
        if ($mb) {
            Start-Process C:\xram\pkg\xramtest.exe "mem $mb 600" -WindowStyle Hidden
            Start-Sleep 20
            C:\Program` Files\xram\xramd.exe status | Out-Host
        }
        (Get-CimInstance Win32_OperatingSystem).LastBootUpTime
        shutdown /r /t 0
    }
    $t = Get-Date
    Remove-PSSession $s
    $s = $null
    while (-not $s -and ((Get-Date) - $t).TotalSeconds -lt 200) {
        Start-Sleep 5
        try { $n = New-XrSession 20; if ((Invoke-Command $n { (Get-CimInstance Win32_OperatingSystem).LastBootUpTime }) -ne $before[-1]) { $s = $n } } catch { }
    }
    if (-not $s) { "FAIL: restart ${i}: the VM did not come back in 200 s"; return }
    $took = [int]((Get-Date) - $t).TotalSeconds
    Start-Sleep 10
    Invoke-Command $s -ArgumentList $i, $took, $t {
        param($i, $took)
        $bad = Get-WinEvent -FilterHashtable @{ LogName = 'System'; Id = 41, 1001, 6008; StartTime = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.AddSeconds(-30) } -ErrorAction SilentlyContinue |
            Where-Object { $_.ProviderName -match 'Kernel-Power|EventLog|WER' }
        $p = Get-CimInstance Win32_PageFileUsage
        $ok = -not $bad -and $p.AllocatedBaseSize -gt 5000 -and (Get-Service xramd).Status -eq 'Running'
        "$(if ($ok) { 'PASS' } else { 'FAIL' }) restart ${i}: back in $took s, service $((Get-Service xramd).Status), pagefile $($p.AllocatedBaseSize) MB at $($p.Name)$(if ($bad) { ', UNCLEAN SHUTDOWN: ' + (($bad | ForEach-Object { $_.Id }) -join ',') })"
        if (-not $ok) { Get-Content 'C:\Program Files\xram\xramd.log' -Tail 12 }
    }
}
