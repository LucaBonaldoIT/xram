@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Builds xramd, the version without a driver, in out\compat.
setlocal
cd /d "%~dp0"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
set "VSDIR="
for /f "usebackq delims=" %%i in (`vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR echo Visual Studio with the C++ tools was not found& exit /b 1
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist out\compat mkdir out\compat
set CF=/nologo /c /MP /MT /O2 /Zi /Foout\compat\ /Fdout\compat\ /D_CRT_SECURE_NO_WARNINGS
cl %CF% /W4 /WX /Ithird_party\zstd /external:anglebrackets /external:W0 compat\xramd.c compat\kdump.c compat\top.c tools\swap.c tools\guard.c tools\dict.c tools\symbols.c core\xr_core.c || exit /b 1
cl %CF% /W0 /DZSTD_LEGACY_SUPPORT=0 /DZSTD_DISABLE_ASM=1 third_party\zstd\common\*.c third_party\zstd\compress\*.c third_party\zstd\decompress\*.c third_party\zstd\dictBuilder\*.c || exit /b 1
link /nologo /debug /opt:ref /out:out\compat\xramd.exe out\compat\*.obj ws2_32.lib iphlpapi.lib advapi32.lib iscsidsc.lib ole32.lib wtsapi32.lib dbghelp.lib winhttp.lib || exit /b 1
echo COMPAT BUILD OK
