@echo off
rem Usage: build.cmd <preset> [test]   Sets up the MSVC headers and libraries for Clang, then configures, builds and optionally tests.
setlocal
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 || exit /b 1
rem The sanitizer runtime DLLs live with the compiler.
for /d %%d in ("tools\llvm\lib\clang\*") do set "PATH=%CD%\%%d\lib\windows;%PATH%"
set "PATH=%~dp0tools\cmake\cmake-4.5.1-windows-x86_64\bin;%~dp0tools\ninja;%PATH%"
rem CN_AGENT gives each parallel writer its own build directory.
set "OUT=out\%1"
if defined CN_AGENT set "OUT=out\%CN_AGENT%\%1"
cmake --preset %1 -B "%OUT%" >nul || exit /b 1
cmake --build "%OUT%" || exit /b 1
if "%2"=="test" ctest --test-dir "%OUT%" --output-on-failure || exit /b 1
