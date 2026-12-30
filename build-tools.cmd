@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Builds xramctl and the driver test program in out\tools.
setlocal
cd /d "%~dp0"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
set "VSDIR="
for /f "usebackq delims=" %%i in (`vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR echo Visual Studio with the C++ tools was not found& exit /b 1
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist out\tools mkdir out\tools
set CF=/nologo /MP /MT /O2 /external:anglebrackets /external:W0 /Foout\tools\
set ZF=/D_CRT_SECURE_NO_WARNINGS /DZSTD_LEGACY_SUPPORT=0 /DZSTD_DISABLE_ASM=1
if not exist out\tools\zstd mkdir out\tools\zstd
cl %CF% /c /W0 %ZF% /Foout\tools\zstd\ third_party\zstd\common\*.c third_party\zstd\compress\*.c third_party\zstd\dictBuilder\*.c || exit /b 1
cl %CF% /W4 /WX /Ithird_party\zstd /Feout\tools\xramctl.exe tools\xramctl.c tools\swap.c tools\guard.c tools\dict.c tools\symbols.c out\tools\zstd\*.obj /link advapi32.lib setupapi.lib newdev.lib ole32.lib wtsapi32.lib dbghelp.lib winhttp.lib || exit /b 1
cl %CF% /W4 /WX /Feout\tools\xramtest.exe tests\xramtest.c /link advapi32.lib || exit /b 1
echo TOOLS BUILD OK
