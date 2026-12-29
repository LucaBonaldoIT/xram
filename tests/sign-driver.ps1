# SPDX-License-Identifier: GPL-3.0-or-later
# Makes a test-signed driver package in out\driver\pkg. The certificate is not trusted
# on this PC; only machines that import xram-test.cer and enable test signing accept it.
$ErrorActionPreference = 'Stop'
$out = Join-Path (Split-Path $PSScriptRoot) 'out\driver'
$pkg = Join-Path $out 'pkg'
$bin = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\10.*" -Directory | Sort-Object Name | Select-Object -Last 1 -Expand FullName
New-Item -ItemType Directory -Force $pkg | Out-Null
Copy-Item "$out\xram.sys", "$out\xram.inf" $pkg -Force
Remove-Item "$pkg\xram.cat" -ErrorAction SilentlyContinue
# Windows keeps the old file if a package has the same version, so make each build unique.
$now = Get-Date
$ver = "0.1.{0}.{1}" -f [int]($now - [datetime]"2026-01-01").TotalDays, [int][math]::Floor($now.TimeOfDay.TotalSeconds / 2)
$inf = [IO.File]::ReadAllText("$pkg\xram.inf") -replace "(?m)^(DriverVer\s*=).*?(\r?)$", ("`$1 {0},{1}`$2" -f $now.ToString("MM/dd/yyyy", [cultureinfo]::InvariantCulture), $ver)
[IO.File]::WriteAllText("$pkg\xram.inf", $inf)
$cert = Get-ChildItem Cert:\CurrentUser\My | Where-Object { $_.Subject -eq 'CN=xram test signing' -and $_.NotAfter -gt (Get-Date).AddDays(7) } | Select-Object -First 1
if (-not $cert) { $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject 'CN=xram test signing' -CertStoreLocation Cert:\CurrentUser\My -NotAfter (Get-Date).AddYears(1) }
Export-Certificate -Cert $cert -FilePath "$pkg\xram-test.cer" | Out-Null
function Invoke-Checked([string]$exe, [string[]]$a) { $o = & $exe @a; if ($LASTEXITCODE) { throw "$exe failed: $($o -join "`n")" } }
Invoke-Checked "$bin\x64\signtool.exe" @('sign', '/q', '/fd', 'SHA256', '/sha1', $cert.Thumbprint, "$pkg\xram.sys")
Invoke-Checked "$bin\x86\inf2cat.exe" @("/driver:$pkg", '/os:10_X64', '/uselocaltime')
Invoke-Checked "$bin\x64\signtool.exe" @('sign', '/q', '/fd', 'SHA256', '/sha1', $cert.Thumbprint, "$pkg\xram.cat")
"SIGNED $pkg"
