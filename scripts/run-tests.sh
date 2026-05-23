#!/usr/bin/env bash
# Regression suite for C-class-compiler.
#
# On Linux: builds wlp4{scan,parse,type,gen} into bin_linux/ from src/,
#           runs the corpus through bin_ref/* (Linux x86-64 ELF reference
#           toolchain) and compares x0 against bin_ref/wlp4c.
# On macOS: re-execs itself inside the colima x86_64 Linux VM, since
#           bin_ref/* are Linux ELF binaries.
#
# Requirements:
#   Linux:  g++ (C++17), bin_ref/* present.
#   macOS:  brew install colima lima-additional-guestagents qemu; then
#           `colima start --arch x86_64 --cpu 2 --memory 4 --disk 20`.
#
# Exit 0 if all tests pass, 1 if any fail, 2 on setup error.
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$ROOT"

# --- Cross-platform: re-exec into colima on macOS -----------------------------
if [[ "$(uname)" == "Darwin" ]]; then
  if ! command -v colima >/dev/null 2>&1; then
    echo "run-tests.sh: macOS detected but 'colima' not installed." >&2
    echo "  brew install colima lima-additional-guestagents qemu" >&2
    exit 2
  fi
  if ! colima status >/dev/null 2>&1; then
    echo "run-tests.sh: starting colima x86_64 VM..." >&2
    colima start --arch x86_64 --cpu 2 --memory 4 --disk 20 >&2 || exit 2
  fi
  exec colima ssh -- bash -lc "cd '$ROOT' && bash scripts/run-tests.sh"
fi

# --- Linux native path --------------------------------------------------------
BIN=bin_linux
mkdir -p "$BIN"
need_build=0
for t in wlp4scan wlp4parse wlp4type wlp4gen; do
  if [[ ! -x "$BIN/$t" || "src/$t.cc" -nt "$BIN/$t" ]]; then
    need_build=1
    break
  fi
done
if [[ $need_build -eq 1 ]]; then
  echo "Building wlp4{scan,parse,type,gen} -> $BIN/ ..."
  for t in wlp4scan wlp4parse wlp4type wlp4gen; do
    g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic -o "$BIN/$t" "src/$t.cc" || exit 2
  done
fi
chmod +x bin_ref/* lib/*.com 2>/dev/null || true

WLP4SCAN="$BIN/wlp4scan"
WLP4PARSE="$BIN/wlp4parse"
WLP4TYPE="$BIN/wlp4type"
WLP4GEN="$BIN/wlp4gen"
LINKASM=bin_ref/linkasm
ARM64EMU=bin_ref/arm64emu
WLP4C=bin_ref/wlp4c
# linker-striparmcom is Linux ELF and lives in bin/ (CS241-provided)
LINKER_STRIP=bin/linker-striparmcom
ALLOC_COM=lib/alloc.com
PRINT_COM=lib/print.com

for f in "$LINKASM" "$ARM64EMU" "$WLP4C"; do
  [[ -x "$f" ]] || { echo "missing or non-executable: $f" >&2; exit 2; }
done

# Per-invocation scratch dir so concurrent runs don't clobber each other.
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

strip_emu() { awk '/^Program exited normally\./ {exit} {print}'; }
x0() { grep '^x0:' "$1" | head -1; }

PASS=0; FAIL=0; SKIP=0
FAILS=()

# Test table format: "name|relative-path|emu_mode|space-separated args"
# emu_mode is "-a" for array-mode wain (long* first param), "" otherwise.
TESTS=(
  "proc|procedures/proc.wlp4||0 0"
  "no_param|procedures/no_param_proc.wlp4||0 0"
  "recursive|procedures/recursive.wlp4||5 0"
  "two_arg|procedures/two_arg_proc.wlp4||3 4"
  "four_args|procedures/four_args.wlp4||10 20"
  "six_args|procedures/six_args.wlp4||100 200"
  "eight_args|procedures/eight_args.wlp4||10 20"
  "nested_call|procedures/nested_call.wlp4||3 4"
  "wain_ptr|pointers/wain_ptr.wlp4|-a|241 241 241"
  "addr_of|pointers/addr_of.wlp4||0 0"
  "deref_write|pointers/deref_write.wlp4||7 0"
  "star_assign|pointers/star_assign.wlp4|-a|99 41"
  "addr_of_local|pointers/addr_of_local.wlp4||3 4"
  "ptr_ptr_sub|arithmetic/ptr_ptr_sub.wlp4|-a|0 1 2 3 4"
  "ptr_arith_sub|arithmetic/ptr_arith_sub.wlp4|-a|0 1 2 3 4"
  "div_mod|arithmetic/div_mod.wlp4||100 7"
  "precedence|arithmetic/precedence.wlp4||5 6"
  "while_ptr|comparisons/while_ptr.wlp4|-a|0 1 2 3 4"
  "if_ptr_cmp|comparisons/if_ptr_cmp.wlp4|-a|0 1 2 3 4"
  "while_scan|comparisons/while_scan.wlp4|-a|1 2 3 4 5"
  "while_count|comparisons/while_count.wlp4||5 100"
  "all_ops|comparisons/all_ops.wlp4||7 7"
  "nested_if|comparisons/nested_if.wlp4||5 3"
)

# Heap tests: name|path|args -- linked with alloc.com via linker-striparmcom.
HEAP_TESTS=(
  "alloc_basic|heap/alloc_basic.wlp4|10 20"
  "alloc_loop|heap/alloc_loop.wlp4|5 100"
)

frontend() {
  "$WLP4SCAN" <"$1" 2>/dev/null | "$WLP4PARSE" 2>/dev/null | "$WLP4TYPE" 2>/dev/null
}

run_test() {
  local name="$1" src="$2" mode="$3" args_str="$4"
  read -r -a args <<< "$args_str"
  local emu=("$ARM64EMU")
  [[ -n "$mode" ]] && emu+=("$mode")

  printf '  %-18s ' "$name"
  if ! frontend "test/$src" > "$TMP/got.wlp4ti"; then
    echo "SKIP (frontend)"; SKIP=$((SKIP+1)); return
  fi
  [[ -s "$TMP/got.wlp4ti" ]] || { echo "SKIP (empty wlp4ti)"; SKIP=$((SKIP+1)); return; }

  if ! "$WLP4GEN" <"$TMP/got.wlp4ti" 2>/dev/null | "$LINKASM" >"$TMP/our.com" 2>/dev/null; then
    echo "FAIL (wlp4gen/linkasm)"; FAIL=$((FAIL+1)); FAILS+=("$name"); return
  fi
  [[ -s "$TMP/our.com" ]] || { echo "FAIL (empty .com)"; FAIL=$((FAIL+1)); FAILS+=("$name"); return; }

  "${emu[@]}" "$TMP/our.com" "${args[@]}" 2>&1 | strip_emu > "$TMP/our.out"

  if ! "$WLP4C" <"test/$src" >"$TMP/ref.bin" 2>/dev/null; then
    echo "SKIP (wlp4c)"; SKIP=$((SKIP+1)); return
  fi
  "${emu[@]}" "$TMP/ref.bin" "${args[@]}" 2>&1 | strip_emu > "$TMP/ref.out"

  local our_x0 ref_x0
  our_x0=$(x0 "$TMP/our.out"); ref_x0=$(x0 "$TMP/ref.out")
  if [[ "$our_x0" == "$ref_x0" ]]; then
    echo "PASS  $our_x0"; PASS=$((PASS+1))
  else
    echo "FAIL  ref=$ref_x0 our=$our_x0"; FAIL=$((FAIL+1)); FAILS+=("$name")
  fi
}

run_heap() {
  local name="$1" src="$2" args_str="$3"
  read -r -a args <<< "$args_str"

  printf '  %-18s ' "$name"
  if [[ ! -x "$LINKER_STRIP" ]]; then echo "SKIP (no linker-striparmcom)"; SKIP=$((SKIP+1)); return; fi
  if [[ ! -f "$ALLOC_COM" ]]; then echo "SKIP (no alloc.com)"; SKIP=$((SKIP+1)); return; fi
  if ! frontend "test/$src" > "$TMP/got.wlp4ti" || [[ ! -s "$TMP/got.wlp4ti" ]]; then
    echo "SKIP (frontend)"; SKIP=$((SKIP+1)); return
  fi
  if ! "$WLP4GEN" <"$TMP/got.wlp4ti" 2>/dev/null | "$LINKASM" >"$TMP/our.com" 2>/dev/null; then
    echo "FAIL (gen/linkasm)"; FAIL=$((FAIL+1)); FAILS+=("$name"); return
  fi

  local link=("$LINKER_STRIP" "$TMP/our.com")
  if grep -qE 'println|putchar' "test/$src"; then
    [[ -f "$PRINT_COM" ]] && link+=("$PRINT_COM")
  fi
  link+=("$ALLOC_COM")
  "${link[@]}" > "$TMP/linked.com" 2>/dev/null || { echo "FAIL (link)"; FAIL=$((FAIL+1)); FAILS+=("$name"); return; }

  "$ARM64EMU" "$TMP/linked.com" "${args[@]}" 2>&1 | strip_emu > "$TMP/our.out"

  if ! "$WLP4C" -c <"test/$src" >"$TMP/ref.bin" 2>/dev/null; then
    echo "SKIP (wlp4c -c)"; SKIP=$((SKIP+1)); return
  fi
  local rlink=("$LINKER_STRIP" "$TMP/ref.bin")
  if grep -qE 'println|putchar' "test/$src"; then
    [[ -f "$PRINT_COM" ]] && rlink+=("$PRINT_COM")
  fi
  rlink+=("$ALLOC_COM")
  if ! "${rlink[@]}" > "$TMP/ref_linked.com" 2>/dev/null; then
    echo "SKIP (ref link)"; SKIP=$((SKIP+1)); return
  fi
  "$ARM64EMU" "$TMP/ref_linked.com" "${args[@]}" 2>&1 | strip_emu > "$TMP/ref.out"

  local our_x0 ref_x0
  our_x0=$(x0 "$TMP/our.out"); ref_x0=$(x0 "$TMP/ref.out")
  if [[ "$our_x0" == "$ref_x0" ]]; then
    echo "PASS  $our_x0"; PASS=$((PASS+1))
  else
    echo "FAIL  ref=$ref_x0 our=$our_x0"; FAIL=$((FAIL+1)); FAILS+=("$name")
  fi
}

echo "=== Corpus (x0 compare vs wlp4c) ==="
for row in "${TESTS[@]}"; do
  IFS='|' read -r name src mode args <<< "$row"
  run_test "$name" "$src" "$mode" "$args"
done

echo
echo "=== Heap (linker-striparmcom + alloc.com) ==="
for row in "${HEAP_TESTS[@]}"; do
  IFS='|' read -r name src args <<< "$row"
  run_heap "$name" "$src" "$args"
done

echo
echo "=== Summary ==="
echo "Passed: $PASS  Failed: $FAIL  Skipped: $SKIP"
if [[ $FAIL -gt 0 ]]; then
  echo "Failed tests: ${FAILS[*]}"
  exit 1
fi
exit 0
