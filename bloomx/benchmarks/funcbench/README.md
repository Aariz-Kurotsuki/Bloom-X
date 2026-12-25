# JIT item 9c function-body benchmarks

Same benchmark in three languages: `bx/<name>.bx` (BloomX),
`c/<name>.c` (`gcc -O2`), `rs/<name>.rs` (`rustc -O`). `run.py` builds C
and Rust in a temp directory, then runs the engines **interleaved** (every
rep runs every engine once, rotating the order each rep) so host-speed
drift hits all engines equally, checks the checksum matches across engines
and across reps, and prints the median wall time of the whole process,
plus the min–max range and CV of the reps.  On a shared host, ~40–200 ms
CPU-bound runs vary by ~5–10% CV even in pure C (see `JIT_REPORT.md` §3h),
so compare medians against the printed CV and use `--reps 15` before
trusting a small delta.

| benchmark | milestone | what it measures |
|---|---|---|
| `helper_call` | M1 | straight-line leaf helper called from a loop the loop JIT declines (`try/catch` in the loop body): `OP_CALL` hook cost, n = 300000 |
| `fib` | M2 | `fib(32)` direct recursion, entered from a native loop |
| `evenodd` | M2 | mutual recursion `ev`/`od` (forward `letx od: none`), 2000 × 60 |
| `sum` | M2 | two-argument recursion `sum(4000, 0)`, 200 times |
| `gcall` | M2 | native loop calling `f(i)` where `f` calls `g` (callee of a callee), n = 400000 |
| `nest` | M2 | native loop calling `outer(i)`, which nests `inc`/`dbl` calls inside `noinline4`'s argument list, n = 200000 |
| `sum_to` | M3 | function with an inner `cycle while` loop in its native body, called 100000 times from a bytecode loop |
| `listcap` | M4 | function with a list parameter (`cycle each i, x` over it, 20 items) and a captured scalar in its native body, called 20000 times |

```sh
python3 benchmarks/funcbench/run.py --reps 9            # BloomX + C + Rust
python3 benchmarks/funcbench/run.py --vm-bin /path/to/bloomx-vmonly   # + VM-only
python3 benchmarks/funcbench/run.py --only listcap --vm-bin /path/to/bloomx-vmonly
```

The VM-only binary is a build with `-DBLOOMX_JIT_FASTPATH=0` (direct gcc
flags; the Makefile has no `JIT_FASTPATH`/`JIT_FLOAT` hook).

The C and Rust programs are pure computations, so the optimisers may
evaluate or inline a whole benchmark at compile time; their times are then
essentially process start-up (~0.5–1 ms) and a lower bound. BloomX times
include process start, the loop entry, and once per specialization the
call-graph build. Reported numbers (median of 7) are in
`bloomx/FIX_PROGRESS.md` → "JIT item 9c — M2" and in
`docs/JIT_FUNCTION_9C_PROPOSAL.md` §10.
