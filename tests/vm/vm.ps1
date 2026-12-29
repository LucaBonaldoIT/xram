# SPDX-License-Identifier: GPL-3.0-or-later
# Helpers for driving the test VM. Dot-source this file.
$XrVm = 'xram-test'
$XrRoot = Split-Path (Split-Path $PSScriptRoot)
function Get-XrCred {
    $pw = [IO.File]::ReadAllText("$XrRoot\out\vm\password.txt").Trim()
    New-Object pscredential('xr', (ConvertTo-SecureString $pw -AsPlainText -Force))
}
# Opens a session, waiting for the VM to come up.
function New-XrSession([int]$Seconds = 90) {
    $c = Get-XrCred; $end = (Get-Date).AddSeconds($Seconds)
    for (;;) {
        try { return New-PSSession -VMName $XrVm -Credential $c -ErrorAction Stop }
        catch { if ((Get-Date) -gt $end) { throw }; Start-Sleep 2 }
    }
}
