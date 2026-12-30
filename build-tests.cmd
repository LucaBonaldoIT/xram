@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Builds the tests. Argument: rel (engine, optimised), asan (engine, AddressSanitizer),
rem iscsi (connections of xramd), ratio (how well memory in use compresses), or none
rem for all but the last.
setlocal
cd /d "%~dp0"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
set "VSDIR="
for /f "usebackq delims=" %%i in (`vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR echo Visual Studio with the C++ tools was not found& exit /b 1
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set SRC=tests\core_test.c core\xr_core.c third_party\zstd\common\*.c third_party\zstd\compress\*.c third_party\zstd\decompress\*.c third_party\zstd\dictBuilder\*.c
set CF=/nologo /MP /MT /W3 /D_CRT_SECURE_NO_WARNINGS /DXR_TEST /DZSTD_LEGACY_SUPPORT=0
if "%~1"=="" (call :rel && call :asan && call :iscsi) else call :%~1
if errorlevel 1 exit /b 1
echo BUILD OK
exit /b 0

:iscsi
if not exist out\iscsi mkdir out\iscsi
cl %CF% /O2 /Zi /DZSTD_DISABLE_ASM=1 /Ithird_party\zstd /Foout\iscsi\ /Fdout\iscsi\ /Feout\iscsi\iscsi_test.exe tests\iscsi_test.c compat\kdump.c compat\top.c tools\swap.c tools\guard.c tools\dict.c tools\symbols.c %SRC:tests\core_test.c=% /link ws2_32.lib iphlpapi.lib advapi32.lib iscsidsc.lib ole32.lib wtsapi32.lib dbghelp.lib winhttp.lib
exit /b %errorlevel%

:ratio
if not exist out\ratio mkdir out\ratio
cl %CF% /O2 /DZSTD_DISABLE_ASM=1 /Ithird_party\zstd /Ithird_party\zstd\dictBuilder /Foout\ratio\ /Feout\ratio\ratio.exe tests\ratio.c %SRC:tests\core_test.c core\xr_core.c=% /link advapi32.lib
exit /b %errorlevel%

:rel
if not exist out\rel mkdir out\rel
cl %CF% /O2 /Foout\rel\ /Feout\rel\core_test.exe %SRC%
exit /b %errorlevel%

:asan
if not exist out\asan mkdir out\asan
cl %CF% /O1 /Zi /fsanitize=address /Foout\asan\ /Fdout\asan\ /Feout\asan\core_test.exe %SRC% || exit /b 1
copy /y "%VCToolsInstallDir%bin\Hostx64\x64\clang_rt.asan_dynamic-x86_64.dll" out\asan\ >nul
exit /b %errorlevel%
