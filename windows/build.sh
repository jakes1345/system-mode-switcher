#!/bin/bash
# Cross-compile Citadel.exe on Linux: sudo apt install g++-mingw-w64-x86-64-posix
#   ./build.sh         build/Citadel.exe
#   ./build.sh test    also builds the tests and runs them under Wine, in a prefix of their own (build/wine)
#   ./build.sh tests   builds the tests without running them, for a real Windows machine
set -euo pipefail
cd "$(dirname "$0")"
CXX=x86_64-w64-mingw32-g++-posix
FLAGS=(-std=c++17 -Os -Wall -Wextra -Wno-missing-field-initializers -Wno-cast-function-type -DUNICODE -D_UNICODE
       -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DNOMINMAX -ffunction-sections -fdata-sections -Isrc)
LINK=(-static -municode -s -Wl,--gc-sections -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va)
LIBS=(-lcomctl32 -lgdiplus -ldwmapi -luxtheme -ldxgi -lpdh -lpowrprof -lpsapi -lversion -lole32 -lshell32 -ladvapi32 -lgdi32 -luser32 -luuid)
OUT="${OUT:-build/Citadel.exe}"

# Waits for every background job given and fails if any of them failed
all() { local bad=0 p; for p in "$@"; do wait "$p" || bad=1; done; return $bad; }

mkdir -p build
(cd res && x86_64-w64-mingw32-windres app.rc -O coff -o ../build/app.o)
jobs=()
"$CXX" "${FLAGS[@]}" ${EXTRA:-} src/*.cpp build/app.o "${LINK[@]}" -mwindows "${LIBS[@]}" -o "$OUT" & jobs+=($!)
if [[ "${1:-}" = test* ]]; then
    "$CXX" "${FLAGS[@]}" tests/dummy.cpp "${LINK[@]}" -mwindows -o build/dummy.exe & jobs+=($!)
    "$CXX" "${FLAGS[@]}" tests/test_all.cpp src/core.cpp src/os_windows.cpp "${LINK[@]}" "${LIBS[@]}" -o build/tests.exe & jobs+=($!)
fi
all "${jobs[@]}"
ls -l "$OUT"
if [ "$OUT" = build/Citadel.exe ]; then
    sed 's/$/\r/' "res/READ ME FIRST.txt" > "build/READ ME FIRST.txt"  # Windows line endings
    rm -f build/Citadel-for-Windows.zip
    (cd build && zip -q Citadel-for-Windows.zip Citadel.exe "READ ME FIRST.txt")
fi
[ "${1:-}" = test ] || exit 0

export WINEPREFIX="$PWD/build/wine" WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml=" WINEARCH=win64
[ -f "$WINEPREFIX/system.reg" ] || { mkdir -p "$WINEPREFIX"; xvfb-run -a wineboot -i; wineserver -w; }
xvfb-run -a bash -c '
    pids=(); bad=0
    for part in logic apps services power meters; do wine build/tests.exe $part 2>/dev/null & pids+=($!); done
    for p in "${pids[@]}"; do wait "$p" || bad=1; done
    wineserver -k; exit $bad'
echo "All tests passed"
