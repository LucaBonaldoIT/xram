# SPDX-License-Identifier: GPL-3.0-or-later
# Creates the xram test VM. Run elevated. Changes only the VM and its virtual disk.
param(
    [Parameter(Mandatory)][string]$Iso,
    [string]$Name = 'xram-test',
    [int]$ImageIndex = 6,
    [int64]$Memory = 6GB
)
$ErrorActionPreference = 'Stop'
$root = Split-Path (Split-Path $PSScriptRoot)
$dir = Join-Path $root 'out\vm'
$vhd = Join-Path $dir "$Name.vhdx"
if (Get-VM -Name $Name -ErrorAction SilentlyContinue) { throw "VM $Name already exists" }
if (Test-Path $vhd) { throw "$vhd already exists" }
New-Item -ItemType Directory -Force $dir | Out-Null

function Invoke-Native([string]$exe, [string[]]$a) {
    $o = & $exe @a
    if ($LASTEXITCODE) { throw "$exe $($a -join ' ') failed ($LASTEXITCODE): $o" }
}

# Throwaway local password, kept next to the VM in the git-ignored folder.
$pw = 'Xr1-' + [guid]::NewGuid().ToString('N').Substring(0, 16)
[IO.File]::WriteAllText((Join-Path $dir 'password.txt'), $pw)

$hive = 'HKLM\XRVM_SYSTEM'
$isoMounted = $false; $vhdMounted = $false; $hiveLoaded = $false
try {
    $img = Mount-DiskImage $Iso -Access ReadOnly -PassThru; $isoMounted = $true
    $wim = "$(($img | Get-Volume).DriveLetter):\sources\install.wim"

    New-VHD -Path $vhd -Dynamic -SizeBytes 50GB | Out-Null
    $disk = Mount-VHD $vhd -Passthru | Get-Disk; $vhdMounted = $true
    # Guard: only ever partition the empty virtual disk created above.
    if ($disk.BusType -ne 'File Backed Virtual' -or $disk.PartitionStyle -ne 'RAW') { throw 'unexpected disk' }
    $disk | Initialize-Disk -PartitionStyle GPT
    $disk | Get-Partition -ErrorAction SilentlyContinue | Remove-Partition -Confirm:$false
    $efi = $disk | New-Partition -Size 260MB -GptType '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}' -AssignDriveLetter
    $efi | Format-Volume -FileSystem FAT32 -Confirm:$false | Out-Null
    $disk | New-Partition -Size 16MB -GptType '{e3c9e316-0b5c-4db8-817d-f92df00215ae}' | Out-Null
    $win = $disk | New-Partition -UseMaximumSize -AssignDriveLetter
    $win | Format-Volume -FileSystem NTFS -NewFileSystemLabel XRTEST -Confirm:$false | Out-Null
    $e = ($efi | Get-Partition).DriveLetter; $w = ($win | Get-Partition).DriveLetter
    "EFI ${e}: Windows ${w}: - applying image"
    Expand-WindowsImage -ImagePath $wim -Index $ImageIndex -ApplyPath "${w}:\" | Out-Null

    # /s targets the virtual disk only; the host's boot entries are not touched.
    Invoke-Native bcdboot @("${w}:\Windows", '/s', "${e}:", '/f', 'UEFI')
    $bcd = "${e}:\EFI\Microsoft\Boot\BCD"
    Invoke-Native bcdedit @('/store', $bcd, '/set', '{default}', 'testsigning', 'on')
    Invoke-Native bcdedit @('/store', $bcd, '/set', '{default}', 'recoveryenabled', 'no')

    Invoke-Native reg @('load', $hive, "${w}:\Windows\System32\config\SYSTEM"); $hiveLoaded = $true
    $mm = "$hive\ControlSet001\Control\Session Manager\Memory Management"
    Invoke-Native reg @('add', $mm, '/v', 'PagingFiles', '/t', 'REG_MULTI_SZ', '/d', '', '/f')
    Invoke-Native reg @('add', "$hive\ControlSet001\Control\CI\Policy", '/v', 'VerifiedAndReputablePolicyState', '/t', 'REG_DWORD', '/d', '0', '/f')
    Invoke-Native reg @('add', "$hive\ControlSet001\Control\Session Manager\Power", '/v', 'HiberbootEnabled', '/t', 'REG_DWORD', '/d', '0', '/f')

    $xml = @"
<?xml version="1.0" encoding="utf-8"?>
<unattend xmlns="urn:schemas-microsoft-com:unattend" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
 <settings pass="specialize">
  <component name="Microsoft-Windows-Shell-Setup" processorArchitecture="amd64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
   <ComputerName>XRTEST</ComputerName>
  </component>
 </settings>
 <settings pass="oobeSystem">
  <component name="Microsoft-Windows-International-Core" processorArchitecture="amd64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
   <InputLocale>en-US</InputLocale><SystemLocale>en-US</SystemLocale><UILanguage>en-US</UILanguage><UserLocale>en-US</UserLocale>
  </component>
  <component name="Microsoft-Windows-Shell-Setup" processorArchitecture="amd64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
   <OOBE><HideEULAPage>true</HideEULAPage><HideOnlineAccountScreens>true</HideOnlineAccountScreens><HideWirelessSetupInOOBE>true</HideWirelessSetupInOOBE><ProtectYourPC>3</ProtectYourPC></OOBE>
   <UserAccounts><LocalAccounts><LocalAccount wcm:action="add"><Name>xr</Name><Group>Administrators</Group><Password><Value>$pw</Value><PlainText>true</PlainText></Password></LocalAccount></LocalAccounts></UserAccounts>
   <AutoLogon><Enabled>true</Enabled><Username>xr</Username><LogonCount>999</LogonCount><Password><Value>$pw</Value><PlainText>true</PlainText></Password></AutoLogon>
  </component>
 </settings>
</unattend>
"@
    New-Item -ItemType Directory -Force "${w}:\Windows\Panther" | Out-Null
    [IO.File]::WriteAllText("${w}:\Windows\Panther\unattend.xml", $xml)
}
finally {
    if ($hiveLoaded) { [gc]::Collect(); Start-Sleep 1; & reg unload $hive | Out-Null; if ($LASTEXITCODE) { Write-Warning "could not unload $hive" } }
    if ($vhdMounted) { Dismount-VHD $vhd }
    if ($isoMounted) { Dismount-DiskImage $Iso | Out-Null }
}

New-VM -Name $Name -Generation 2 -MemoryStartupBytes $Memory -VHDPath $vhd -Path $dir | Out-Null
Set-VMMemory $Name -DynamicMemoryEnabled $false
Set-VMProcessor $Name -Count 4
Set-VMFirmware $Name -EnableSecureBoot Off   # test-signed driver, inside the VM only
Set-VM $Name -AutomaticCheckpointsEnabled $false -CheckpointType Standard -AutomaticStartAction Nothing
Set-VMKeyProtector $Name -NewLocalKeyProtector
Enable-VMTPM $Name
Get-VMNetworkAdapter $Name | Remove-VMNetworkAdapter
Start-VM $Name
"VM started"
