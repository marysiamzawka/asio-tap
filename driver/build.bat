@echo off
rem Builds driver\bin\asio_tap.dll (x64) with the VS2017 Build Tools.
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2017\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist bin mkdir bin
if not exist obj mkdir obj
rem C4324: intentional cache-line padding between producer and consumer counters
cl /nologo /std:c++17 /EHsc /W4 /wd4324 /O2 /MT /LD /DUNICODE /D_UNICODE /Foobj\ ^
   src\asio_tap.cpp src\capture.cpp src\log.cpp src\resampler.cpp src\wasapi_out.cpp ^
   /Fe:bin\asio_tap.dll ^
   /link /DEF:src\asio_tap.def ole32.lib advapi32.lib || exit /b 1
if not exist bin\asio_tap.ini copy /y asio_tap.ini bin\asio_tap.ini >nul
echo build ok
