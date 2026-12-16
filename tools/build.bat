@echo off
rem Builds the step-1 test tools with the VS2017 Build Tools (x64).
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2017\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist bin mkdir bin
if not exist obj mkdir obj
set CFLAGS=/nologo /std:c++17 /EHsc /W4 /O2 /MT /DUNICODE /D_UNICODE /Foobj\
cl %CFLAGS% src\tonegen.cpp /Fe:bin\tonegen.exe || exit /b 1
cl %CFLAGS% src\proccap.cpp /Fe:bin\proccap.exe || exit /b 1
cl %CFLAGS% src\asiohost.cpp /Fe:bin\asiohost.exe || exit /b 1
echo build ok
