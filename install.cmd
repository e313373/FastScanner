@echo off
rem Adds "Show Usage with Fast Scanner" to the Explorer context menu of folders and drives,
rem pointing at FastScanner.exe next to this script. Current user only: no admin rights needed.
rem Run it again after moving the folder. Undo: uninstall.cmd.
rem FS_REG_ROOT (testing only) replaces the registry root HKCU\Software\Classes.
setlocal
set "EXE=%~dp0FastScanner.exe"
if not exist "%EXE%" (
    echo FastScanner.exe not found next to this script: "%EXE%"
    exit /b 1
)
if defined FS_REG_ROOT (set "ROOT=%FS_REG_ROOT%") else (set "ROOT=HKCU\Software\Classes")

reg add "%ROOT%\Directory\shell\FastScanner" /ve /d "Show Usage with Fast Scanner" /f >nul || goto :failed
reg add "%ROOT%\Directory\shell\FastScanner" /v Icon /d "%EXE%" /f >nul || goto :failed
reg add "%ROOT%\Directory\shell\FastScanner\command" /ve /d "\"%EXE%\" \"%%1\"" /f >nul || goto :failed
reg add "%ROOT%\Drive\shell\FastScanner" /ve /d "Show Usage with Fast Scanner" /f >nul || goto :failed
reg add "%ROOT%\Drive\shell\FastScanner" /v Icon /d "%EXE%" /f >nul || goto :failed
reg add "%ROOT%\Drive\shell\FastScanner\command" /ve /d "\"%EXE%\" \"%%1\"" /f >nul || goto :failed
echo Context menu added: "%EXE%"
exit /b 0

:failed
echo Could not write the registry under %ROOT%
exit /b 1
