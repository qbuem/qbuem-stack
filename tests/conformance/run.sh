#!/usr/bin/env bash
# Other people's HTTP clients against our server: h2spec, curl and h2load.
#
#   tests/conformance/run.sh path/to/qbuem_conformance_server [uring]
#
# h2spec has one case we fail on purpose: an invalid connection preface is no HTTP/2, so it is
# answered as the HTTP/1 request it looks like, with 400 or 505, and not with a GOAWAY frame.
set -uo pipefail
SERVER="$1"
PORT="${PORT:-18080}"
URL="http://127.0.0.1:$PORT"
OUT="$(mktemp -d)"
"$SERVER" "$PORT" 2 "${2:-}" > "$OUT/server.log" 2>&1 &
PID=$!
trap 'kill "$PID" 2>/dev/null; rm -rf "$OUT"' EXIT
for _ in $(seq 100); do curl -s -o /dev/null "$URL/" && break; sleep 0.1; done

failed=0
check() { # name, expected, actual
  if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected '$2', got '$3'"; failed=1; fi
}

if command -v h2spec > /dev/null; then
  h2spec -h 127.0.0.1 -p "$PORT" -o 5 > "$OUT/h2spec" 2>&1
  tail -2 "$OUT/h2spec"
  check "h2spec: failures" "Sends invalid connection preface" \
    "$(sed 's/\x1b\[[0-9;]*m//g' "$OUT/h2spec" | sed -n '/^Failures/,$d;s/.*× [0-9]*: //p' | sort -u | paste -sd, -)"
else
  echo "skipped: h2spec is not installed"
fi

head -c 700000 /dev/urandom > "$OUT/up"
SUM="$(cksum < "$OUT/up")"
for v in --http1.1 --http2-prior-knowledge; do
  C="curl -s -m 20 $v"
  check "$v get" "Hello, World!" "$($C "$URL/")"
  check "$v echo of 700 kB" "$SUM" "$($C --data-binary @"$OUT/up" "$URL/echo" | cksum)"
  check "$v upload that is read while it arrives" "700000 complete" "$($C --data-binary @"$OUT/up" "$URL/count")"
  # Some versions of curl put the chunks into the frames of HTTP/2.
  [ "$v" = --http1.1 ] && check "$v the same in chunks" "700000 complete" "$($C -H 'Transfer-Encoding: chunked' --data-binary @"$OUT/up" "$URL/count")"
  check "$v 3 MB" 3000000 "$($C "$URL/big" | wc -c | tr -d ' ')"
  check "$v range" "xxxxx" "$($C -r 5-9 "$URL/big")"
  check "$v file" "$(cksum < "$SERVER")" "$($C "$URL/file" | cksum)"
  check "$v response in parts" "5" "$($C "$URL/parts" | grep -c part)"
  check "$v no such path" 404 "$($C -o /dev/null -w '%{http_code}' "$URL/none")"
done

if command -v h2load > /dev/null; then
  load() { h2load "$@" | sed -n 's/^requests: .* \([0-9]*\) succeeded, \([0-9]*\) failed, \([0-9]*\) errored.*/\1 \2 \3/p'; }
  check "h2load, 500 at once" "50000 0 0" "$(load -c 10 -m 50 -n 50000 "$URL/")"
  check "h2load, suspended handlers" "4000 0 0" "$(load -c 10 -m 20 -n 4000 "$URL/slow")"
  check "h2load, large responses" "400 0 0" "$(load -c 4 -m 10 -n 400 "$URL/big")"
  check "h2load, uploads" "400 0 0" "$(load -c 4 -m 10 -n 400 -d "$OUT/up" "$URL/count")"
  check "h2load, HTTP/1" "50000 0 0" "$(load --h1 -c 10 -n 50000 "$URL/")"
else
  echo "skipped: h2load is not installed"
fi

kill -TERM "$PID"
wait "$PID"
check "exit code of the server" 0 "$?"
grep -E "ERROR|SUMMARY|runtime error" -A8 "$OUT/server.log" && failed=1
exit "$failed"
