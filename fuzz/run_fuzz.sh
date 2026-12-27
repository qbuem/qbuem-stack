#!/usr/bin/env bash
# ─────────────────────────────────────────────────────────────────────────────
# Build + run every libFuzzer harness in fuzz/ under ASan + UBSan.
#
# Usage:
#   CXX=clang++ TIME=20 fuzz/run_fuzz.sh          # 20s per target (default 20)
#   JOBS=4 ONLY=fuzz/fuzz_url.cpp fuzz/run_fuzz.sh
#   CXX=/opt/homebrew/opt/llvm/bin/clang++ fuzz/run_fuzz.sh   # macOS (brew LLVM)
#
# Requires a clang with libFuzzer (Apple clang does NOT ship it — use Homebrew
# LLVM on macOS; Linux clang has it). Exits non-zero if any target crashes,
# times out (per-input >5s = likely a parser hang), or trips a sanitizer.
# ─────────────────────────────────────────────────────────────────────────────
set -uo pipefail
cd "$(dirname "$0")/.."

CXX="${CXX:-clang++}"
TIME="${TIME:-20}"
SAN="-fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined"
# -D__cpp_concepts=202002L: clang + libstdc++ reports 201907L, but libstdc++'s
# <expected> requires >= 202002L (the C++20 final value). Harmless on libc++.
COMMON="-std=c++23 -g -O1 -Iinclude -D__cpp_concepts=202002L -Wno-builtin-macro-redefined"
OUT="$(mktemp -d)"; trap 'rm -rf "$OUT"' EXIT

# Verify libFuzzer is available before doing anything.
printf 'extern "C" int LLVMFuzzerTestOneInput(const unsigned char*d,unsigned long n){(void)d;(void)n;return 0;}\n' > "$OUT/probe.cpp"
if ! $CXX $COMMON $SAN "$OUT/probe.cpp" -o "$OUT/probe" 2>"$OUT/probe.err"; then
  echo "ERROR: '$CXX' lacks libFuzzer (-fsanitize=fuzzer). On macOS use Homebrew LLVM:"
  echo "  CXX=/opt/homebrew/opt/llvm/bin/clang++ fuzz/run_fuzz.sh"
  exit 2
fi

core_src() {
  local waits="src/core/kqueue_reactor.cpp"
  [ "$(uname)" = Linux ] && waits="src/core/epoll_reactor.cpp src/core/io_uring_reactor.cpp -DQBUEM_HAS_IOURING"
  echo "src/core/reactor.cpp src/core/reactor_base.cpp src/core/dispatcher.cpp src/core/thread.cpp $waits"
}

mac_video() {
  [ "$(uname)" = Darwin ] || return 0
  echo "$(ls src/video/*.mm) -fobjc-arc -Wno-unused-command-line-argument"
  for f in AVFoundation CoreMedia CoreVideo Foundation VideoToolbox; do echo "-framework $f"; done
}

# target name -> extra source files (http parser needs its .cpp implementation).
extra_src() {
  case "$1" in
    fields) echo "src/http/parser.cpp src/http/request.cpp" ;;
    http_framing) echo "src/http/parser.cpp" ;;
    http_parser) echo "src/http/parser.cpp src/http/request.cpp" ;;
    url) echo "src/http/url.cpp" ;;
    response) echo "$(ls src/http/*.cpp) src/qbuem_stack.cpp $(core_src)" ;;
    app) echo "$(ls src/http/*.cpp) src/qbuem_stack.cpp $(core_src)" ;;
    shm_call|shm_rings|msg_link|checkpoint|reactor|channel) echo "$(core_src)" ;;
    hpack) echo "src/http/hpack.cpp" ;;
    http2) echo "src/http/hpack.cpp src/http/http2.cpp" ;;
    grpc) echo "src/qbuem_stack.cpp $(ls src/http/*.cpp) $(core_src)" ;;
    video_*) echo "$(ls src/video/*.cpp | grep -v detect) $(core_src) $(mac_video)" ;;
    *) echo "" ;;
  esac
}

run_one() {
  local h="$1" name bin rc bug cov
  name="$(basename "$h" .cpp | sed 's/^fuzz_//')"
  bin="$OUT/fz_$name"
  if ! $CXX $COMMON $SAN "$h" $(extra_src "$name") -o "$bin" 2>"$OUT/${name}.cc"; then
    echo "  ✗ $name: build failed"; grep -m4 -E 'error:|undefined' "$OUT/${name}.cc" | sed 's/^/      /'
    return 1
  fi
  mkdir -p "$OUT/$name.d"; cd "$OUT/$name.d" || return 1
  "$bin" -max_total_time="$TIME" -timeout=5 -rss_limit_mb=2048 -max_len=8192 -print_final_stats=1 > "$OUT/${name}.run" 2>&1
  rc=$?
  bug="$(grep -oE 'ERROR: (Address|Leak)Sanitizer: [a-z-]+|ERROR: libFuzzer: (timeout|deadly signal|out-of-memory)|runtime error:.*' "$OUT/${name}.run" | head -1)"
  cov="$(grep -oE 'cov: [0-9]+' "$OUT/${name}.run" | tail -1), $(grep -oE 'number_of_executed_units: [0-9]+' "$OUT/${name}.run" | grep -oE '[0-9]+') runs"
  if [ "$rc" = 0 ] && [ -z "$bug" ]; then echo "  ✓ $name  ($cov)"; return 0; fi
  echo "  ✗ $name  rc=$rc  ${bug:-unknown}"
  for art in crash-* timeout-* oom-* leak-*; do
    [ -f "$art" ] && { mkdir -p "$HERE/fuzz/found"; cp "$art" "$HERE/fuzz/found/$name-$art"; echo "      input: fuzz/found/$name-$art"; }
  done
  return 1
}

# As many at a time as JOBS says (default: number of processors).
HERE="$PWD"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN)}"
failed="$(mktemp -d)" # a file for each: not all versions of bash can wait for one that has ended already
for h in ${ONLY:-fuzz/fuzz_*.cpp}; do
  while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do sleep 0.2; done
  { run_one "$h" || touch "$failed/$(basename "$h")"; } &
done
wait
fail="$(ls "$failed" | wc -l | tr -d ' ')"
rm -rf "$failed"

echo "fuzz: $fail target(s) failed."
[ "$fail" -eq 0 ]
