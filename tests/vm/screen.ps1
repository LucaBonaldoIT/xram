# SPDX-License-Identifier: GPL-3.0-or-later
# Saves what the VM's screen shows to out\screen.png.
$ns = 'root\virtualization\v2'
$svc = Get-WmiObject -Namespace $ns Msvm_VirtualSystemManagementService
$vm = Get-WmiObject -Namespace $ns Msvm_ComputerSystem -Filter "ElementName='xram-test'"
$set = @($vm.GetRelated('Msvm_VirtualSystemSettingData') | Where-Object VirtualSystemType -eq 'Microsoft:Hyper-V:System:Realized')[0]
$p = $svc.GetMethodParameters('GetVirtualSystemThumbnailImage')
$p['TargetSystem'] = $set.Path.Path; $p['WidthPixels'] = 1024; $p['HeightPixels'] = 768
[byte[]]$b = $svc.InvokeMethod('GetVirtualSystemThumbnailImage', $p, $null)['ImageData']
if ($b.Length -lt 1024 * 768 * 2) { "no picture ($($b.Length) bytes)"; exit 1 }
Add-Type -AssemblyName System.Drawing
$bmp = New-Object Drawing.Bitmap 1024, 768, ([Drawing.Imaging.PixelFormat]::Format16bppRgb565)
$d = $bmp.LockBits((New-Object Drawing.Rectangle 0, 0, 1024, 768), 'WriteOnly', $bmp.PixelFormat)
[Runtime.InteropServices.Marshal]::Copy($b, 0, $d.Scan0, 1024 * 768 * 2)
$bmp.UnlockBits($d)
$bmp.Save((Join-Path $PSScriptRoot '..\..\out\screen.png'))
'saved'
