@echo off
rem Build Spike 1b (AMF H.264 Validierung) mit VS2022 cl
setlocal
cd /d "%~dp0"

call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
if errorlevel 1 (
    echo FEHLER: vcvars64.bat nicht gefunden oder fehlgeschlagen
    exit /b 1
)

cl /nologo /std:c++17 /EHsc /O2 /W3 /DUNICODE /D_UNICODE ^
   /I "%~dp0..\..\..\third_party\amf\include" ^
   amf_spike1b.cpp ^
   /Fe:amf_spike1b.exe /Fo:amf_spike1b.obj ^
   /link d3d11.lib dxgi.lib ole32.lib
if errorlevel 1 (
    echo BUILD FEHLGESCHLAGEN
    exit /b 1
)
echo BUILD OK: amf_spike1b.exe
endlocal