@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Builds the engine tests. Argument: rel (optimised), asan (AddressSanitizer), or none for both.
setlocal
cd /d "%~dp0"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
set "VSDIR="
for /f "usebackq delims=" %%i in (`vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR echo Visual Studio with the C++ tools was not found& exit /b 1
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set SRC=tests\core_test.c core\xr_core.c core\xr_ahead.c third_party\zstd\common\*.c third_party\zstd\compress\*.c third_party\zstd\decompress\*.c third_party\zstd\dictBuilder\*.c
set CF=/nologo /MP /MT /W3 /D_CRT_SECURE_NO_WARNINGS /DXR_TEST /DZSTD_LEGACY_SUPPORT=0
if not "%~1"=="asan" call :rel || exit /b 1
if not "%~1"=="rel" call :asan || exit /b 1
echo BUILD OK
exit /b 0

:rel
if not exist out\rel mkdir out\rel
cl %CF% /O2 /Foout\rel\ /Feout\rel\core_test.exe %SRC%
exit /b %errorlevel%

:asan
if not exist out\asan mkdir out\asan
cl %CF% /O1 /Zi /fsanitize=address /Foout\asan\ /Fdout\asan\ /Feout\asan\core_test.exe %SRC% || exit /b 1
copy /y "%VCToolsInstallDir%bin\Hostx64\x64\clang_rt.asan_dynamic-x86_64.dll" out\asan\ >nul
exit /b %errorlevel%
