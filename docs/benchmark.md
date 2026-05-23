# Benchmark: `wlp4gen` vs reference `wlp4c`

Static size comparison on the [test/](../test/) corpus (25 programs). For each program both compilers produce a CS241 `.com` file (header + program + footer); we compare total `.com` bytes.

- Our pipeline: `wlp4scan | wlp4parse | wlp4type | wlp4gen | bin_ref/linkasm`
- Reference: `bin_ref/wlp4c`
- Both linked through the same `bin_ref/linkasm` ARMCOM emitter, so format overhead is equal — the delta is the program section.

Regenerate the CSV with `bash tools/bench.sh > docs/benchmark.csv` (on macOS, transparently re-execs inside colima).

## Summary

| Metric                     | Ours (bytes) | Ref (bytes) | Delta      |
| -------------------------- | -----------: | ----------: | ---------- |
| Hand-written corpus (25)   |        7,212 |      36,668 | **−80.33%** |
| With generated corpus (65) |       19,588 |      95,976 | **−79.59%** |
| Smallest delta             |          548 |       1,572 | −65.14% (alloc_basic) |
| Largest delta              |          140 |       1,240 | −88.71% (wain_ptr)    |

Every test program is smaller; the worst case is the heap-using `alloc_loop` at −63%, where the linker-pulled `alloc.com` accounts for most of our remaining bytes.

The synthetic corpus is produced by [tools/gen_random_wlp4.py](../tools/gen_random_wlp4.py) (8 parametric templates: arithmetic chains, local sums, if-ladders, while-sums, multi-arg procs, nested calls, pointer walks, recursive fib) seeded with `--seed 42` for reproducibility.

## Why we win

- **Per-procedure literal pool with dedup** (`finalizeLiteralPool` in [src/wlp4gen.cc](../src/wlp4gen.cc)): a single `.8byte` slot per unique constant, indexed via PC-relative `ldr`.
- **Trivial-leaf prologue elision** + **parameter promotion to callee-saved registers** (x19–x27) avoids frame allocation for many small procedures.
- **Constant folding** in `isConst` covers `+ − × / %` end-to-end; only the folded value is emitted.
- **Single-frame layout** avoids the double-prologue pattern the reference compiler uses for stack and link saves.
- **8-byte alignment by padding only when needed**, not unconditionally.

## Per-file deltas

See [benchmark.csv](benchmark.csv) for the full table (`name,our_bytes,ref_bytes,delta_bytes,delta_pct,our_pool,ref_pool`).

## Caveats

- Static `.com` byte counts only; dynamic instruction counts (under `arm64emu`) are not yet measured.
- Correctness is enforced by [scripts/run-tests.sh](../scripts/run-tests.sh), which already gates CI at byte-equal `x0` against the reference on every commit. The size win is *not* coming from skipping work.
- The reference `wlp4c` is the unoptimized student-facing build; this delta is the headroom available once a stricter optimizer is applied to the same ARM64 CS241 subset.
- `ref_pool` is left at 0 — we don't have the reference compiler's intermediate `.asm`, so we can't directly count its literal pool entries.

## Reproducing

```
bash tools/bench.sh > docs/benchmark.csv      # CSV + summary on stderr
bash scripts/run-tests.sh                      # verify correctness still 25/25
```
