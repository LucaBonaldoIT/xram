# SPDX-License-Identifier: GPL-3.0-or-later
# Runs the same program-switching tests with each kind of swap, on programs that
# hold pages of real memory: C:\xram\sample.bin in the VM, made on the first run. Loads: "count MB seconds; ..."
param([string]$Modes = 'windows,disk,xram,compat', [string]$Loads = '8 700 30;10 700 30;12 700 30')
foreach ($m in $Modes -split ',') {
    & "$PSScriptRoot\mode.ps1" $m
    $j = Start-Job -ArgumentList $PSScriptRoot, $Loads {
        param($dir, $loads)
        . "$dir\vm.ps1"
        $s = New-XrSession 20
        Copy-Item "$XrRoot\out\tools\xramtest.exe" C:\xram\bench.exe -ToSession $s -Force
        Invoke-Command $s -ArgumentList $loads {
            param($loads)
            if (-not (Test-Path C:\xram\sample.bin)) { C:\xram\bench.exe sample C:\xram\sample.bin 120 }
            $env:XRAM_SAMPLE = "C:\xram\sample.bin"
            Start-Sleep 50      # by then xram has its dictionary
            foreach ($l in $loads -split ';') { cmd /c "C:\xram\bench.exe apps $l 2>&1"; Start-Sleep 5 }
        }
    }
    if (Wait-Job $j -Timeout (160 + 90 * ($Loads -split ';').Count)) { Receive-Job $j } else { Receive-Job $j; Stop-Job $j; 'FAIL: the VM does not answer' }
}
