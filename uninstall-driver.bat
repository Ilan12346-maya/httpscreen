@echo off
setlocal
REM ============================================================
REM  httpscreen - Dev-Uninstall (Doppelklick)
REM  Fordert Adminrechte an (UAC), laeuft scripts\uninstall-dev.ps1
REM  -Uninstall und schreibt ALLES nach uninstall-log.txt
REM  ( fuer den Head lesbar ). Analog zu install-driver.bat,
REM  aber pfad-relativ (%~dp0) -> funktioniert aus jedem Verzeichnis.
REM ============================================================

set "ROOT=%~dp0"
set "SCRIPT=%ROOT%scripts\uninstall-dev.ps1"
set "LOGFILE=%ROOT%uninstall-log.txt"

REM --- Bereits Admin? ---
net session >nul 2>&1
if %errorlevel%==0 goto :run

REM --- Nicht Admin: sich selbst erhoeht neu starten (loest UAC aus) ---
echo Benoetige Adminrechte - UAC-Fenster gleich...
powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
exit /b

:run
cd /d "%ROOT%"
title httpscreen dev-uninstall
echo === httpscreen dev-uninstall (uninstall-dev.ps1 -Uninstall) ===
echo Log: %LOGFILE%
echo.

REM Start-Transcript schreibt die ganze Session (inkl. Write-Host/Fehler) in die Logdatei.
powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Transcript -Path '%LOGFILE%' -Force; try { & '%SCRIPT%' -Uninstall } finally { Stop-Transcript }"

echo.
echo === Fertig. Log: %LOGFILE% ===
echo testsigning und die Zertifikate bleiben aktiv (Hinweise s. Ausgabe oben).
pause