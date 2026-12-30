# SPDX-License-Identifier: GPL-3.0-or-later
# Restarts the VM with one kind of swap, for comparisons:
#   xram     only xram, Windows' memory compression off
#   windows  Windows' memory compression and a pagefile on C:
#   disk     a pagefile on C:, no compression
#   compat   only xramd, xram without its driver (needs service.ps1 once)
#   none     no swap at all, for trying something else
param([Parameter(Mandatory)][ValidateSet('xram', 'windows', 'disk', 'compat', 'none')][string]$Mode, [int]$PagefileMB = 6106)
. "$PSScriptRoot\vm.ps1"
foreach ($try in 1..3) {
    $s = New-XrSession 80
    Invoke-Command $s -ArgumentList $Mode, $PagefileMB {
        param($mode, $mb)
        $mm = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management'
        $files = if ($mode -in 'windows', 'disk') { @("C:\pagefile.sys $mb $mb") } else { @() }
        Set-ItemProperty $mm PagingFiles ([string[]]$files) -Type MultiString
        $null = cmd /c "sc config xram start= $(if ($mode -eq 'xram') { 'demand' } else { 'disabled' }) 2>&1"
        $null = cmd /c "sc config xramswap start= $(if ($mode -eq 'xram') { 'auto' } else { 'disabled' }) 2>&1"
        $null = cmd /c "sc config xramd start= $(if ($mode -eq 'compat') { 'auto' } else { 'disabled' }) 2>&1"
        Set-ItemProperty $mm DisablePagingExecutive ([int]($mode -eq 'compat')) -Type DWord
        if ($mode -eq 'windows') { Enable-MMAgent -MemoryCompression } else { Disable-MMAgent -MemoryCompression }
        Start-Sleep 3
        shutdown /r /t 0
    }
    Start-Sleep 12
    $s = New-XrSession 80
    Start-Sleep 8
    $r = Invoke-Command $s {
        $p = Get-CimInstance Win32_PageFileUsage; $o = Get-CimInstance Win32_OperatingSystem
        [pscustomobject]@{ Compression = [bool](Get-Process 'Memory Compression' -ErrorAction SilentlyContinue); Pagefile = "$($p.Name)"
            Xram = (Get-CimInstance Win32_SystemDriver -Filter "Name='xram'").State -eq 'Running'; Compat = [bool](Get-Process xramd -ErrorAction SilentlyContinue)
            Commit = [int]($o.TotalVirtualMemorySize / 1024); Free = [int]($o.FreePhysicalMemory / 1024) }
    }
    $good = $r.Compression -eq ($Mode -eq 'windows') -and $r.Xram -eq ($Mode -eq 'xram') -and $r.Compat -eq ($Mode -eq 'compat') -and ($r.Pagefile -like 'C:*') -eq ($Mode -in 'windows', 'disk')
    if ($good) { break }
}
"MODE $Mode $(if ($good) { 'confirmed' } else { 'NOT ACTIVE' }): compression $($r.Compression), pagefile '$($r.Pagefile)', xram $($r.Xram), xramd $($r.Compat), commit limit $($r.Commit) MB, free RAM $($r.Free) MB"
