# SPDX-License-Identifier: GPL-3.0-or-later
# Signs the current build, installs it in the test VM, reboots, and checks that
# the new driver is the one running and that swap is on.
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\vm.ps1"
& "$XrRoot\tests\sign-driver.ps1"
$want = (Get-FileHash "$XrRoot\out\driver\pkg\xram.sys").Hash
$wantTool = (Get-FileHash "$XrRoot\out\tools\xramctl.exe").Hash
$s = New-XrSession 60
Copy-Item "$XrRoot\out\driver\pkg\*", "$XrRoot\out\tools\*.exe" C:\xram\pkg\ -ToSession $s -Force
$before = Invoke-Command $s { cmd /c 'C:\xram\pkg\xramctl.exe install 2>&1' | Out-Host; (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.Ticks; shutdown /r /f /t 0 } | Select-Object -Last 1
Remove-PSSession $s
Start-Sleep 12
$end = (Get-Date).AddSeconds(75)
for (;;) {
    try {
        $s = New-XrSession 5
        $r = Invoke-Command $s {
            $o = Get-CimInstance Win32_OperatingSystem
            $p = (Get-CimInstance Win32_SystemDriver -Filter "Name='xram'").PathName -replace '^\\\?\?\\', ''
            [pscustomobject]@{ Boot = $o.LastBootUpTime.Ticks; Hash = (Get-FileHash $p).Hash; Tool = (Get-FileHash "C:\Program Files\xram\xramctl.exe").Hash; Commit = [int]($o.TotalVirtualMemorySize / 1KB); Ram = [int]($o.TotalVisibleMemorySize / 1KB); Service = "$((Get-Service xramswap).Status)"; Log = (Get-Content 'C:\Program Files\xram\xram.log' -Tail 3) -join ' | ' }
        }
        Remove-PSSession $s
        if ($r.Boot -ne $before -and $r.Service -eq "Running" -and $r.Commit -gt $r.Ram + 128) { break }
    } catch { }
    if ((Get-Date) -gt $end) { throw "The VM did not come back with swap on. Last state: $($r | Out-String)" }
    Start-Sleep 1
}
if ($r.Hash -ne $want) { throw 'The VM is still running an old driver' }
if ($r.Tool -ne $wantTool) { throw "The VM is still running an old xramctl" }
if ($r.Service -ne "Running") { throw "The xram service is not running: $($r.Log)" }
"DEPLOYED: commit limit $($r.Commit) MB, service $($r.Service), log: $($r.Log)"
