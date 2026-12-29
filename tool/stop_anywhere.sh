#!/usr/bin/env bash
# Runs all test programs of a build while their threads are stopped at any place, see stop_anywhere.cpp.
#
#   tool/stop_anywhere.sh BUILD [PATTERN]     STOP=150 (microseconds at most), JOBS=4, LIMIT=100 (seconds for each program)
#
# Some tests are about time, processor time or the number of wakeups, or wait with a time limit of the system that begins again after
# each signal. Those can fail here: ReactorTest.ForgetsAnFd, IdleDispatcherSleeps and TimersAroundASlot… do, and Endless.SocketsAndFiles may not end on macOS.
# Look at the others.
set -euo pipefail
if [ "${1:-}" = --one ]; then # called by itself, below
  name=$(basename "$2")
  r=0
  python3 -c '
import os, subprocess, sys
key, lib = os.environ["LOADED"].split("=", 1)
with open(sys.argv[2], "wb") as log:
    try:
        sys.exit(1 if subprocess.run([sys.argv[1]], stdout=log, stderr=log, env={**os.environ, key: lib}, timeout=float(os.environ["LIMIT"])).returncode else 0)
    except subprocess.TimeoutExpired:
        sys.exit(2)
' "$2" "$OUT/$name.log" || r=$?
  [ "$r" = 2 ] && echo "$name does not end: $(grep -a 'RUN' "$OUT/$name.log" | tail -1)"
  [ "$r" = 1 ] && echo "$name: $(grep -a '^\[FAILED\]' "$OUT/$name.log" | sed 's/ (.*//' | sort -u | cut -c10- | tr '\n' ' ')"
  exit 0
fi
build=$(cd "$1" && pwd)
pattern=${2:-.}
here=$(cd "$(dirname "$0")" && pwd)
out=$build/stop_anywhere
mkdir -p "$out"
rm -f "$out"/*.log
if [ "$(uname)" = Darwin ]; then
  lib=$out/stop.dylib
  "${CXX:-c++}" -std=c++20 -O1 -dynamiclib -o "$lib" "$here/stop_anywhere.cpp"
  export LOADED=DYLD_INSERT_LIBRARIES=$lib
else
  lib=$out/stop.so
  "${CXX:-c++}" -std=c++20 -O1 -shared -fPIC -o "$lib" "$here/stop_anywhere.cpp"
  export LOADED=LD_PRELOAD=$lib
fi
export OUT=$out STOP=${STOP:-150} LIMIT=${LIMIT:-100}

# Not no_memory: it counts allocations.
find "$build/tests" -maxdepth 1 -type f -name '*_tests' | grep -v no_memory | grep -E "$pattern" | sort |
  xargs -P "${JOBS:-4}" -I{} bash "$here/stop_anywhere.sh" --one {}
grep -ah '^stopped' "$out"/*.log | awk '{n += $2} END {print NR " programs, their threads were stopped " n " times"}'
