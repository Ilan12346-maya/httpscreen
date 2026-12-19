@echo off
setlocal
REM ============================================================
REM  httpscreen - Dev-Install (Doppelklick)
REM  Fordert Adminrechte an (UAC), fuehrt scripts\install-dev.ps1 -Install,
REM  und schreibt ALLES nach install-log.txt ( fuer den Head lesbar ).
REM  Pfad-relativ (%~dp0) -> funktioniert aus jedem Verzeichnis.
REM ============================================================

set "ROOT=%~dp0"
set "SCRIPT=%ROOT%scripts\install-dev.ps1"
set "LOGFILE=%ROOT%install-log.txt"

REM --- Bereits Admin? ---
net session >nul 2>&1
if %errorlevel%==0 goto :run

REM --- Nicht Admin: sich selbst erhoeht neu starten (loest UAC aus) ---
echo Benoetige Adminrechte - UAC-Fenster gleich...
powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
exit /b

:run
cd /d "%ROOT%"
title httpscreen dev-install
echo === httpscreen dev-install (install-dev.ps1 -Install) ===
echo Log: %LOGFILE%
echo.

REM Start-Transcript schreibt die ganze Session (inkl. Write-Host/Fehler) in die Logdatei.
powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Transcript -Path '%LOGFILE%' -Force; try { & '%SCRIPT%' -Install -SkipSign } finally { Stop-Transcript }"

echo.
echo === Fertig. Log: %LOGFILE% ===
echo Falls testsigning gerade AKTIVIERT wurde, ist ein REBOOT noetig.
pause
