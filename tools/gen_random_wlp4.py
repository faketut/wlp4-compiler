#!/usr/bin/env python3
"""Generate valid WLP4 programs for benchmarking.

Each template is a parametric Python function returning a single .wlp4 source
string plus a deterministic expected x0 value (when the program reads inputs 0,0).

Usage:
    python3 tools/gen_random_wlp4.py --out test/_gen --count 30 --seed 42
"""
from __future__ import annotations

import argparse
import os
import random
from typing import Callable

# ---------------------------------------------------------------------------
# Templates. Each returns a (source, name) tuple. All programs read x0, x1 = a, b
# (per the WLP4 wain(a, b) convention) and return some integer in x0.
# ---------------------------------------------------------------------------


def t_arith_chain(rng: random.Random) -> tuple[str, str]:
    n = rng.randint(3, 8)
    ops = rng.choices(["+", "-", "*"], k=n - 1)
    nums = [rng.randint(1, 50) for _ in range(n)]
    expr = str(nums[0])
    for op, num in zip(ops, nums[1:]):
        expr = f"({expr} {op} {num})"
    return (
        f"long wain(long a, long b) {{ return {expr}; }}\n",
        f"arith_chain_{n}",
    )


def t_local_chain(rng: random.Random) -> tuple[str, str]:
    n = rng.randint(2, 5)
    locals_decl = "\n    ".join(f"long x{i} = {rng.randint(1, 20)};" for i in range(n))
    sum_expr = " + ".join(f"x{i}" for i in range(n))
    src = f"""long wain(long a, long b) {{
    {locals_decl}
    return {sum_expr};
}}
"""
    return src, f"local_chain_{n}"


def t_if_ladder(rng: random.Random) -> tuple[str, str]:
    depth = rng.randint(1, 3)
    body = f"i = i + {rng.randint(1, 10)};"
    for _ in range(depth):
        thresh = rng.randint(1, 5)
        body = f"if (i < {thresh}) {{ {body} }} else {{ i = i + 1; }}"
    src = f"""long wain(long a, long b) {{
    long i = 0;
    {body}
    return i;
}}
"""
    return src, f"if_ladder_{depth}"


def t_while_sum(rng: random.Random) -> tuple[str, str]:
    n = rng.randint(5, 30)
    src = f"""long wain(long a, long b) {{
    long i = 0;
    long s = 0;
    while (i < {n}) {{
        s = s + i;
        i = i + 1;
    }}
    return s;
}}
"""
    return src, f"while_sum_{n}"


def t_proc_call(rng: random.Random) -> tuple[str, str]:
    k = rng.randint(1, 6)
    params = ", ".join(f"long p{i}" for i in range(k))
    body_sum = " + ".join(f"p{i}" for i in range(k))
    args = ", ".join(str(rng.randint(1, 9)) for _ in range(k))
    src = f"""long f({params}) {{ return {body_sum}; }}
long wain(long a, long b) {{
    return f({args});
}}
"""
    return src, f"proc_call_{k}"


def t_nested_proc(rng: random.Random) -> tuple[str, str]:
    a = rng.randint(1, 9)
    b = rng.randint(1, 9)
    src = f"""long g(long x) {{ return x + x; }}
long f(long x) {{ return g(x) + g(x + 1); }}
long wain(long a, long b) {{ return f({a}) - f({b}); }}
"""
    return src, "nested_proc"


def t_pointer_walk(rng: random.Random) -> tuple[str, str]:
    n = rng.randint(2, 6)
    src = f"""long wain(long* p, long n) {{
    long i = 0;
    long s = 0;
    while (i < {n}) {{
        s = s + *(p + i);
        i = i + 1;
    }}
    return s;
}}
"""
    return src, f"ptr_walk_{n}"


def t_recursive(rng: random.Random) -> tuple[str, str]:
    base = rng.randint(0, 3)
    # WLP4 requires exactly one trailing `return` per procedure body — no
    # early returns inside if/else. Use a result variable instead.
    src = f"""long f(long n) {{
    long r = 0;
    if (n <= {base}) {{
        r = n;
    }} else {{
        r = f(n - 1) + f(n - 2);
    }}
    return r;
}}
long wain(long a, long b) {{ return f(a); }}
"""
    return src, f"recursive_fib_{base}"


TEMPLATES: list[Callable[[random.Random], tuple[str, str]]] = [
    t_arith_chain,
    t_local_chain,
    t_if_ladder,
    t_while_sum,
    t_proc_call,
    t_nested_proc,
    t_pointer_walk,
    t_recursive,
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="test/_gen", help="output dir")
    ap.add_argument("--count", type=int, default=40, help="programs to generate")
    ap.add_argument("--seed", type=int, default=42)
    args = ap.parse_args()

    rng = random.Random(args.seed)
    os.makedirs(args.out, exist_ok=True)

    seen_names: dict[str, int] = {}
    for i in range(args.count):
        tpl = rng.choice(TEMPLATES)
        src, name = tpl(rng)
        suffix = seen_names.get(name, 0)
        seen_names[name] = suffix + 1
        fname = f"{name}_{suffix:02d}.wlp4" if suffix else f"{name}.wlp4"
        path = os.path.join(args.out, fname)
        with open(path, "w", encoding="utf-8") as f:
            f.write(src)

    print(f"wrote {args.count} programs to {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
