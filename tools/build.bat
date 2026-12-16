@echo off
rem Builds the test tools (x64) with the newest Visual Studio / Build Tools
rem that has the C++ x64 tools (found via vswhere).
setlocal
call "%~dp0vsenv.bat" || exit /b 1
cd /d "%~dp0"
if not exist bin mkdir bin
if not exist obj mkdir obj
set CFLAGS=/nologo /std:c++17 /EHsc /W4 /O2 /MT /DUNICODE /D_UNICODE /Foobj\
cl %CFLAGS% src\tonegen.cpp /Fe:bin\tonegen.exe || exit /b 1
cl %CFLAGS% src\proccap.cpp /Fe:bin\proccap.exe || exit /b 1
cl %CFLAGS% src\asiohost.cpp /Fe:bin\asiohost.exe || exit /b 1
echo build ok
