#!/usr/bin/env bash
# Benchmark: our wlp4{scan,parse,type,gen}|linkasm vs bin_ref/wlp4c, across test/**/*.wlp4.
#
# Emits CSV to stdout:
#   name,our_bytes,ref_bytes,delta_bytes,delta_pct,our_pool,ref_pool
#
# On macOS, re-execs inside colima to use the Linux bin_ref/* binaries.
# Run from repo root: `bash tools/bench.sh > docs/benchmark.csv`
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

if [[ "$(uname -s)" == "Darwin" ]]; then
  exec colima ssh -- bash -lc "cd '$ROOT' && bash tools/bench.sh"
fi

BIN_DIR="bin_linux"
if [[ ! -x "$BIN_DIR/wlp4scan" ]]; then
  mkdir -p "$BIN_DIR"
  for t in wlp4scan wlp4parse wlp4type wlp4gen; do
    g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic -o "$BIN_DIR/$t" "src/$t.cc"
  done
fi
chmod +x bin_ref/* lib/*.com 2>/dev/null || true

# Optional: generate a synthetic corpus into test/_gen if Python is available.
# Adds ~40 templated programs to the benchmark; deterministic via fixed seed.
if command -v python3 >/dev/null 2>&1 && [[ -f tools/gen_random_wlp4.py ]]; then
  python3 tools/gen_random_wlp4.py --out test/_gen --count 40 --seed 42 >/dev/null 2>&1 || true
fi

LINKASM="bin_ref/linkasm"
WLP4C="bin_ref/wlp4c"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

printf 'name,our_bytes,ref_bytes,delta_bytes,delta_pct,our_pool,ref_pool\n'

count_pool() {
  # Count .8byte directives in our generated asm (pool bytes = N*8).
  local asm="$1"
  local n
  n=$(grep -c '^\.8byte\|^  \.8byte' "$asm" 2>/dev/null || true)
  echo $((n * 8))
}

# Ref .com has a footer; size of program section ≈ EndCode - 0x14 (header). For a
# fair static comparison we use the whole .com byte count for both sides.

total_ours=0; total_ref=0; nfiles=0
while IFS= read -r -d '' src; do
  name=$(basename "$src" .wlp4)
  asm="$TMP/$name.asm"

  if ! "$BIN_DIR/wlp4scan" <"$src" \
     | "$BIN_DIR/wlp4parse" \
     | "$BIN_DIR/wlp4type" \
     | "$BIN_DIR/wlp4gen" > "$asm" 2>/dev/null; then
    continue
  fi
  [[ -s "$asm" ]] || continue

  our_com="$TMP/$name.our.com"
  if ! "$LINKASM" < "$asm" > "$our_com" 2>/dev/null; then continue; fi
  [[ -s "$our_com" ]] || continue

  ref_com="$TMP/$name.ref.com"
  if ! "$WLP4C" < "$src" > "$ref_com" 2>/dev/null; then continue; fi
  [[ -s "$ref_com" ]] || continue

  our_bytes=$(wc -c < "$our_com" | tr -d ' ')
  ref_bytes=$(wc -c < "$ref_com" | tr -d ' ')
  delta=$((our_bytes - ref_bytes))
  if [[ "$ref_bytes" -gt 0 ]]; then
    pct=$(awk -v d=$delta -v r=$ref_bytes 'BEGIN{printf "%.2f", 100.0*d/r}')
  else
    pct="0.00"
  fi
  our_pool=$(count_pool "$asm")
  # We don't have ref asm; approximate ref_pool as 0 (informational only).
  ref_pool=0

  printf '%s,%d,%d,%d,%s,%d,%d\n' "$name" "$our_bytes" "$ref_bytes" "$delta" "$pct" "$our_pool" "$ref_pool"

  total_ours=$((total_ours + our_bytes))
  total_ref=$((total_ref + ref_bytes))
  nfiles=$((nfiles + 1))
done < <(find test -name '*.wlp4' -print0 | sort -z)

if [[ "$total_ref" -gt 0 ]]; then
  pct=$(awk -v o=$total_ours -v r=$total_ref 'BEGIN{printf "%.2f", 100.0*(o-r)/r}')
else
  pct="0.00"
fi
printf 'TOTAL,%d,%d,%d,%s,,\n' "$total_ours" "$total_ref" "$((total_ours - total_ref))" "$pct" >&2
printf '# files=%d\n' "$nfiles" >&2
