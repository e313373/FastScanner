@echo off
setlocal
cd /d "%~dp0"

rem Find the MSVC x64 tools unless they are already set up (Developer Command Prompt).
if not defined VCINSTALLDIR (
    set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
    set "VSDIR="
    call :find_vs
)
if not defined VCINSTALLDIR (
    if not defined VSDIR (
        echo Visual Studio or Build Tools with the C++ x64 tools and a Windows SDK were not found.
        exit /b 1
    )
    call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
)

if not exist build mkdir build
set CFLAGS=/nologo /O2 /EHsc /std:c++20 /utf-8 /W3 /MT /DUNICODE /D_UNICODE /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /DWIN32_LEAN_AND_MEAN /Fobuild\ /Fdbuild\

cl %CFLAGS% src\bench.cpp src\scanner.cpp src\mft.cpp /Fe:build\bench.exe /link advapi32.lib || exit /b 1
cl %CFLAGS% src\fsscan.cpp src\scanner.cpp src\mft.cpp /Fe:fsscan.exe /link advapi32.lib || exit /b 1

if exist src\app.rc rc /nologo /fo build\app.res src\app.rc || exit /b 1
if exist src\main.cpp cl %CFLAGS% src\main.cpp src\scanner.cpp src\mft.cpp build\app.res /Fe:FastScanner.exe /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib shell32.lib ole32.lib advapi32.lib d2d1.lib dwrite.lib dwmapi.lib comctl32.lib shlwapi.lib || exit /b 1
echo BUILD OK
exit /b 0

:find_vs
if not exist "%VSWHERE%" exit /b 0
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
exit /b 0
