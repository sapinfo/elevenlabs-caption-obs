#!/bin/bash
# Headless regression tests for the plugin (macOS). See README.md in this directory.
# Usage: run.sh [address|thread|none] [scenario...]
# Env:   OUT=<build dir>  PLUGIN_SRC=<other plugin-main.cpp to test>
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SAN="${1:-address}"
[ $# -gt 0 ] && shift
OUT="${OUT:-$ROOT/build_macos/headless}/$SAN"
SRC="${PLUGIN_SRC:-$ROOT/src/plugin-main.cpp}"
OBS_FW="/Applications/OBS.app/Contents/Frameworks"
DEPS="$(ls -d "$ROOT"/.deps/obs-deps-2*-universal | head -1)"
LIBOBS="$(ls -d "$ROOT"/.deps/obs-studio-*/libobs | head -1)"
IX="$ROOT/build_macos/_deps/ixwebsocket-src"
JSON="$ROOT/build_macos/_deps/json-src/include"

[ -d "$OBS_FW/libobs.framework" ] || { echo "OBS.app not found"; exit 1; }
[ -d "$IX" ] || { echo "Run 'cmake --preset macos' first"; exit 1; }
mkdir -p "$OUT"

FLAGS=(-std=c++17 -g -O1 -w -DIXWEBSOCKET_USE_TLS -DIXWEBSOCKET_USE_MBED_TLS
  -DIXWEBSOCKET_USE_MBED_TLS_MIN_VERSION_3 -DIXWEBSOCKET_USE_ZLIB
  -I"$IX" -I"$JSON" -I"$LIBOBS" -I"$ROOT/src" -I"$DEPS/include" -I"$(dirname "$LIBOBS")/build_universal/config")
[ "$SAN" = none ] || FLAGS+=(-fsanitize="$SAN")

# WebSocket library objects (rebuilt only when missing), compiled in parallel
export OUT
if [ ! -f "$OUT/ix.a" ]; then
  mkdir -p "$OUT/ix"
  printf '%s\0' "$IX"/ixwebsocket/*.cpp |
    xargs -0 -P 6 -I{} sh -c 'f="$1"; shift; clang++ "$@" -c "$f" -o "$OUT/ix/$(basename "$f").o"' _ {} "${FLAGS[@]}"
  ar rcs "$OUT/ix.a" "$OUT"/ix/*.o
fi

printf '%s\n' 'const char *PLUGIN_NAME = "elevenlabs-caption-obs";' 'const char *PLUGIN_VERSION = "test";' \
  '#include <stdarg.h>' '#include <stdio.h>' 'extern "C" void blogva(int, const char *, va_list);' \
  'extern "C" void obs_log(int l, const char *f, ...) { char b[4096]; snprintf(b, sizeof b, "[elevenlabs-caption-obs] %s", f); va_list a; va_start(a, f); blogva(l, b, a); va_end(a); }' \
  | sed 's/^const char/extern "C" { extern const char *PLUGIN_NAME, *PLUGIN_VERSION; } const char/' > "$OUT/support.cpp"

link() { # <output> <extra flags...>
  local out="$1"; shift
  clang++ "${FLAGS[@]}" "$@" -DPLUGIN_SOURCE="\"$SRC\"" \
    "$ROOT/tools/headless/headless_test.cpp" "$OUT/support.cpp" "$OUT/ix.a" \
    -F"$OBS_FW" -framework libobs -L"$OBS_FW" -lmbedtls -lmbedx509 -lmbedcrypto -lz \
    -framework Security -framework CoreFoundation -Wl,-rpath,"$OBS_FW" -o "$out"
}

if [ "${1:-}" = live ]; then
  link "$OUT/live"
  exec "$OUT/live" live "${2:?usage: run.sh <san> live <48kHz mono s16 wav>}"
fi

SCENARIOS=("$@")
[ $# -gt 0 ] || SCENARIOS=(speech mute source_stops bad_key rate_limited test_ok test_bad_key
  test_while_captioning destroy_during_test toggle_stress)

link "$OUT/mock" '-DELEVENLABS_WS_URL=getenv("MOCK_WS_URL")'

# One process and port per scenario, all at once: most of the time is spent waiting
BASE=$((20000 + RANDOM % 20000))
i=0
for s in "${SCENARIOS[@]}"; do
  p=$((BASE + i)); i=$((i + 1))
  ( rc=0
    MOCK_PORT=$p MOCK_WS_URL="ws://127.0.0.1:$p/" perl -e 'alarm 90; exec @ARGV' "$OUT/mock" "$s" > "$OUT/$s.log" 2>&1 || rc=$?
    grep -q "^-- $s:" "$OUT/$s.log" || echo "-- $s: CRASHED or timed out (exit $rc)" >> "$OUT/$s.log"
    exit $rc ) &
  pids[i]=$!
done
bad=0
for p in "${pids[@]}"; do wait "$p" || bad=$((bad + 1)); done
for s in "${SCENARIOS[@]}"; do
  grep -E '^(==|  ok|  FAIL|--)|SUMMARY: |error:' "$OUT/$s.log" | head -20 || true
done
echo "logs: $OUT/*.log"
echo "scenarios with problems: $bad / ${#SCENARIOS[@]}"
exit $((bad > 0))
