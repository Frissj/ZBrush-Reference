@echo off
rem Builds and runs NativeScan (Jef's native lookups run over a ZBrush.exe
rem without running ZBrush). Arguments go to NativeScan: <ZBrush.exe> [--dump].
set VCVARS=
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find VC\Auxiliary\Build\vcvars64.bat 2^>nul`) do set "VCVARS=%%i"
if not defined VCVARS set "VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
call "%VCVARS%" >nul
cd /d "%~dp0"
cl /nologo /O2 /EHsc /MT /std:c++20 /DNOMINMAX NativeScan.cpp /Fe:NativeScan.exe /Fo:%TEMP%\ /link /BASE:0x7FF600000000 || exit /b 2
if "%~1"=="" exit /b 0
.\NativeScan.exe %*
