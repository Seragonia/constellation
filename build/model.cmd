@echo off
rem Usage: build\model.cmd frame_latch   Builds tests\models\frame_latch.c twice (correct and broken) under ASan+UBSan and runs both.
rem The correct build must exit 0; the broken build must exit non-zero. It builds under out\models, apart from the asan preset.
setlocal
cd /d "%~dp0.."
call "%~dp0vcvars.cmd" || exit /b 1
rem The sanitizer runtime DLLs live with the compiler.
for /d %%d in ("tools\llvm\lib\clang\*") do set "PATH=%CD%\%%d\lib\windows;%PATH%"
if not exist out\models mkdir out\models
set F=-std=c23 -Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wvla -Wframe-larger-than=4096 -fno-strict-aliasing -fno-common -D_CRT_SECURE_NO_WARNINGS -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -fuse-ld=lld
tools\llvm\bin\clang.exe %F% -DCN_MODEL_BROKEN=0 tests\models\%1.c -o out\models\%1.exe || exit /b 1
tools\llvm\bin\clang.exe %F% -DCN_MODEL_BROKEN=1 tests\models\%1.c -o out\models\%1_broken.exe || exit /b 1
echo == %1 correct
out\models\%1.exe || (echo FAIL: correct model failed & exit /b 1)
echo == %1 broken
out\models\%1_broken.exe && (echo FAIL: broken model passed & exit /b 1)
echo OK: %1 passes and its broken twin fails
