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
set CF=/nologo /MP /MT /O2 /W4 /WX /external:anglebrackets /external:W0 /Foout\tools\
cl %CF% /Feout\tools\xramctl.exe tools\xramctl.c tools\swap.c tools\guard.c /link advapi32.lib setupapi.lib newdev.lib ole32.lib wtsapi32.lib || exit /b 1
cl %CF% /Feout\tools\xramtest.exe tests\xramtest.c || exit /b 1
echo TOOLS BUILD OK
