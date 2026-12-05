@echo off
rem Builds ..\Jef_Data\Jef64.dll (or the path given) with Visual Studio's
rem compiler (x64), and writes ..\Jef_Data\build.txt ("build N;", from
rem kDllBuild), which the installed copy compares with its own build at
rem startup to update itself.
rem Any Visual Studio with the x64 C++ tools (vswhere finds the newest).
set VCVARS=
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find VC\Auxiliary\Build\vcvars64.bat`) do set "VCVARS=%%i"
if not defined VCVARS set "VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
call "%VCVARS%" >nul
cd /d "%~dp0"
if "%~1"=="" (set OUT=..\Jef_Data\Jef64.dll) else (set OUT=%~1)
rem ZBrush may have the DLL loaded: a loaded DLL can be renamed, then replaced.
if exist "%OUT%.old" del "%OUT%.old" 2>nul
if exist "%OUT%" move /y "%OUT%" "%OUT%.old" >nul 2>nul
cl /nologo /O2 /EHsc /MT /LD /std:c++20 /DNOMINMAX ReferenceScaler.cpp /Fe:"%OUT%" /Fo:%TEMP%\ /link /IMPLIB:%TEMP%\Jef64.lib gdiplus.lib gdi32.lib user32.lib shlwapi.lib ole32.lib msimg32.lib || exit /b 1
if not "%~1"=="" exit /b 0
for /f "tokens=6 delims=; " %%a in ('findstr /c:"static const int kDllBuild" ReferenceScaler.cpp') do (echo build %%a;)> ..\Jef_Data\build.txt
