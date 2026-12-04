@echo off
rem WASD Launcher build with MSVC (Visual Studio 2022, "Desktop development with C++"). Result: one WASDLauncher.exe
rem (WebView2 loader linked statically, home.html, push.html and app.manifest embedded as resources).
rem Run it from any prompt: the compiler is found through vswhere unless cl is already on PATH.
setlocal
cd /d "%~dp0"

where cl >nul 2>nul && goto :compile
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" echo [FAIL] Visual Studio not found (no vswhere.exe) & exit /b 1
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR echo [FAIL] MSVC C++ tools not installed & exit /b 1
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul

:compile
set WV2=sdk\pkg\build\native
if not exist "%WV2%\include\WebView2.h" echo [FAIL] WebView2 SDK not found in %WV2% (see README, Build) & exit /b 1

rc /nologo resource.rc || (echo [FAIL] rc & exit /b 1)

cl /nologo /utf-8 /std:c++17 /EHsc /O2 /W3 /MT /DUNICODE /D_UNICODE /I"%WV2%\include" main.cpp resource.res /Fe:WASDLauncher.exe ^
   /link /SUBSYSTEM:WINDOWS /MANIFEST:NO "%WV2%\x64\WebView2LoaderStatic.lib" ^
   user32.lib gdi32.lib shell32.lib ole32.lib oleaut32.lib advapi32.lib shlwapi.lib version.lib wininet.lib dwmapi.lib gdiplus.lib winmm.lib runtimeobject.lib || (del *.obj 2>nul & echo [FAIL] compile & exit /b 1)

del *.obj 2>nul
echo.
if exist WASDLauncher.exe (echo [OK] WASDLauncher.exe built) else (echo [FAIL] build failed & exit /b 1)
