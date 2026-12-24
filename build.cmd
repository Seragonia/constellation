@echo off
rem Usage: build.cmd <preset> [test]   Sets up the MSVC headers and libraries for Clang, then configures, builds and optionally tests.
setlocal
cd /d "%~dp0"
call "%~dp0build\vcvars.cmd" || exit /b 1
rem The sanitizer runtime DLLs live with the compiler.
for /d %%d in ("tools\llvm\lib\clang\*") do set "PATH=%CD%\%%d\lib\windows;%PATH%"
set "PATH=%~dp0tools\cmake\cmake-4.5.1-windows-x86_64\bin;%~dp0tools\ninja;%PATH%"
rem CN_BUILD_NAME puts the build under out\<name>\<preset>, so two builds of one tree do not share a directory.
set "OUT=out\%1"
if defined CN_BUILD_NAME set "OUT=out\%CN_BUILD_NAME%\%1"
cmake --preset %1 -B "%OUT%" >nul || exit /b 1
cmake --build "%OUT%" || exit /b 1
if "%2"=="test" ctest --test-dir "%OUT%" --output-on-failure || exit /b 1
