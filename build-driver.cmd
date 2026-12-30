@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Builds the unsigned driver package in out\driver. Needs the Windows Driver Kit.
setlocal
cd /d "%~dp0"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
set "VSDIR="
for /f "usebackq delims=" %%i in (`vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR echo Visual Studio with the C++ tools was not found& exit /b 1
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "KIT=%WindowsSdkDir%"
set "VER=%WindowsSDKVersion:\=%"
if not exist "%KIT%Include\%VER%\km\storport.h" echo The Windows Driver Kit %VER% was not found& exit /b 1
set "INCLUDE=%KIT%Include\%VER%\km;%KIT%Include\%VER%\km\crt;%KIT%Include\%VER%\shared;%VCToolsInstallDir%include"
set "LIB=%KIT%Lib\%VER%\km\x64"
if not exist out\driver\obj mkdir out\driver\obj
set CF=/nologo /c /MP /kernel /external:anglebrackets /external:W0 /O2 /Zi /GS /Gy /D_AMD64_ /D_WIN64 /DAMD64 /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 /DNTDDI_VERSION=0x0A000008 /Foout\driver\obj\ /Fdout\driver\obj\
cl %CF% /W4 /WX driver\xram.c driver\reclaim.c core\xr_core.c || exit /b 1
rem zstd is third-party code: do not fail on its warnings
cl %CF% /W0 /DZSTD_LEGACY_SUPPORT=0 /DZSTD_DISABLE_ASM=1 third_party\zstd\common\*.c third_party\zstd\compress\*.c third_party\zstd\decompress\*.c || exit /b 1
link /nologo /driver /subsystem:native,10.0 /entry:GsDriverEntry /machine:x64 /nodefaultlib /debug /opt:ref /opt:icf /release /out:out\driver\xram.sys /pdb:out\driver\xram.pdb out\driver\obj\*.obj ntoskrnl.lib hal.lib storport.lib bufferoverflowfastfailk.lib || exit /b 1
copy /y driver\xram.inf out\driver\ >nul || exit /b 1
echo DRIVER BUILD OK
