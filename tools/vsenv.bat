@echo off
rem Sets up the MSVC x64 build environment in the caller's cmd session.
rem Finds the newest Visual Studio / Build Tools install that has the C++ x64 tools.
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo error: vswhere.exe not found - install Visual Studio or the Build Tools with the C++ workload
    exit /b 1
)
set "VSINSTALL="
"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath > "%TEMP%\asio_tap_vsinstall.txt"
set /p VSINSTALL=<"%TEMP%\asio_tap_vsinstall.txt"
del "%TEMP%\asio_tap_vsinstall.txt" >nul 2>nul
if not defined VSINSTALL (
    echo error: no Visual Studio install with the C++ x64 tools found
    exit /b 1
)
call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
exit /b 0
