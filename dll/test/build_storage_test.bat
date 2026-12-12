@echo off
setlocal
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find VC\Auxiliary\Build\vcvars64.bat`) do set "VCVARS=%%i"
if not defined VCVARS exit /b 2
call "%VCVARS%" >nul || exit /b 2
cd /d "%~dp0"
set "OUT=%TEMP%\JefStorageTest-%RANDOM%-%RANDOM%"
cl /nologo /Od /EHsc /MT /std:c++20 /DNOMINMAX StorageTest.cpp /Fe:"%OUT%.exe" /Fo:"%OUT%.obj" /link /IMPLIB:"%OUT%.lib" gdiplus.lib gdi32.lib user32.lib shlwapi.lib ole32.lib msimg32.lib || exit /b 2
"%OUT%.exe" "%OUT%-data" || exit /b 1
"%OUT%.exe" "%OUT%-data" --reopen
exit /b %errorlevel%
