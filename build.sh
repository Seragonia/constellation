#!/bin/sh
# Usage: ./build.sh <preset> [test]   Linux and macOS: configures, builds and optionally tests out/<preset>.
#        ./build.sh lint              clang-tidy over the POSIX OS layer, which the Windows lint cannot compile.
# The compiler is $CC, else the newest clang-NN on PATH, else clang (C23 with #embed: Clang 19 or GCC 15 and later).
set -e
cd "$(dirname "$0")"
if [ -z "$CC" ]; then
  CC=clang
  for v in 30 29 28 27 26 25 24 23 22 21 20 19; do
    if command -v "clang-$v" >/dev/null 2>&1; then CC="clang-$v"; break; fi
  done
  export CC
fi
# CN_BUILD_NAME puts the build under out/<name>/<preset>, so two builds of one tree do not share a directory.
PRESET="$1"
if [ "$1" = "lint" ]; then PRESET=debug; fi
OUT="out/$PRESET"
if [ -n "$CN_BUILD_NAME" ]; then OUT="out/$CN_BUILD_NAME/$PRESET"; fi
if [ "$1" = "lint" ]; then
  cmake --preset posix-debug -B "$OUT" >/dev/null
  TIDY="${CLANG_TIDY:-$(echo "$CC" | sed 's/clang\(-[0-9]*\)\{0,1\}$/clang-tidy\1/')}"
  for f in src/os/posix/*.c; do "$TIDY" -p "$OUT" --quiet --warnings-as-errors='*' "$f"; done
  exit 0
fi
cmake --preset "posix-$PRESET" -B "$OUT" >/dev/null
cmake --build "$OUT" -- -k 0
if [ "$2" = "test" ]; then ctest --test-dir "$OUT" --output-on-failure; fi
