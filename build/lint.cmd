@echo off
rem Usage: build\lint.cmd [fix]   clang-format, clang-tidy, cppcheck and ruff over the tree; fails on any finding.
setlocal enabledelayedexpansion
cd /d "%~dp0.."
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 || exit /b 1
set "PATH=%CD%\tools\cmake\cmake-4.5.1-windows-x86_64\bin;%CD%\tools\ninja;%PATH%"
set "OUT=out\debug"
if defined CN_AGENT set "OUT=out\%CN_AGENT%\debug"
cmake --preset debug -B "%OUT%" >nul || exit /b 1
set FILES=
for /r src %%f in (*.c *.h) do set "FILES=!FILES! "%%f""
for /r tests %%f in (*.c *.h) do set "FILES=!FILES! "%%f""
if "%1"=="fix" (tools\llvm\bin\clang-format.exe -i %FILES% || exit /b 1)
set FAIL=0
tools\llvm\bin\clang-format.exe --dry-run -Werror %FILES% || set FAIL=1
for /r src %%f in (*.c) do (tools\llvm\bin\clang-tidy.exe -p "%OUT%" --quiet "%%f" || set FAIL=1)
for /r tests %%f in (*.c) do (tools\llvm\bin\clang-tidy.exe -p "%OUT%" --quiet "%%f" || set FAIL=1)
tools\cppcheck\PFiles\Cppcheck\cppcheck.exe --std=c23 --enable=warning,style,performance,portability --inline-suppr --error-exitcode=1 --quiet -Itests\models -Itests\unit -Isrc src tests || set FAIL=1
if "%1"=="fix" (python -m ruff format . & python -m ruff check --fix .)
python -m ruff format --check . || set FAIL=1
python -m ruff check . || set FAIL=1
if !FAIL!==1 (echo FAIL: lint findings above & exit /b 1)
echo OK: lint clean
