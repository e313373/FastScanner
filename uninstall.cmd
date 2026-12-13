@echo off
rem Removes the context menu entries added by install.cmd (current user).
rem Run as administrator, it also removes the machine-wide entries that the old
rem "Add FastScanner to Context Menu.reg" wrote.
rem FS_REG_ROOT (testing only) replaces the registry root HKCU\Software\Classes.
setlocal
if defined FS_REG_ROOT (set "ROOT=%FS_REG_ROOT%") else (set "ROOT=HKCU\Software\Classes")
reg delete "%ROOT%\Directory\shell\FastScanner" /f >nul 2>&1
reg delete "%ROOT%\Drive\shell\FastScanner" /f >nul 2>&1
if not defined FS_REG_ROOT (
    reg delete "HKLM\Software\Classes\Directory\shell\FastScanner" /f >nul 2>&1
    reg delete "HKLM\Software\Classes\Drive\shell\FastScanner" /f >nul 2>&1
)
echo Context menu entries removed.
exit /b 0
