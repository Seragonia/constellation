@echo off
rem Usage: build\lint.cmd [fix]   clang-format and ruff over the tree, clang-tidy over src; fails on any finding.
setlocal enabledelayedexpansion
cd /d "%~dp0.."
call "%~dp0vcvars.cmd" || exit /b 1
set "PATH=%CD%\tools\cmake\cmake-4.5.1-windows-x86_64\bin;%CD%\tools\ninja;%PATH%"
set "OUT=out\debug"
if defined CN_BUILD_NAME set "OUT=out\%CN_BUILD_NAME%\debug"
cmake --preset debug -B "%OUT%" >nul || exit /b 1
set "FILES=%OUT%\lint_files.txt"
type nul >"%FILES%"
for /r src %%f in (*.c *.h) do echo %%f>>"%FILES%"
for /r tests %%f in (*.c *.h) do echo %%f>>"%FILES%"
for /r include %%f in (*.c *.h) do echo %%f>>"%FILES%"
for /r bindings %%f in (*.c *.h) do echo %%f>>"%FILES%"
if "%1"=="fix" (tools\llvm\bin\clang-format.exe -i --files="%FILES%" || exit /b 1)
set FAIL=0
tools\llvm\bin\clang-format.exe --dry-run -Werror --files="%FILES%" || set FAIL=1
rem Third-party code stays verbatim. The POSIX OS layer is not in this Windows build's compile database; ./build.sh lint checks it on Linux.
for /r src %%f in (*.c) do (echo "%%f" | findstr /i /r "\\os\\posix \\third_party" >nul || tools\llvm\bin\clang-tidy.exe -p "%OUT%" --quiet "%%f" || set FAIL=1)
if "%1"=="fix" (python -m ruff format . & python -m ruff check --fix .)
python -m ruff format --check . || set FAIL=1
python -m ruff check . || set FAIL=1
if !FAIL!==1 (echo FAIL: lint findings above & exit /b 1)
echo OK: lint clean
