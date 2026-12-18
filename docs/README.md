# BloomX Documentation

Start here. The docs are split into a short handbook, a concise language
reference, and one complete guide.

## Handbook — read in order

1. [What is BloomX](handbook/01-introduction.md) — what the language is, its goals and philosophy.
2. [Architecture](handbook/02-architecture.md) — how source becomes bytecode and runs on the VM; data structures, errors, JIT.
3. [Quick Start](handbook/03-quick-start.md) — build, run, REPL, examples tour, tests and benchmarks.

## Reference

- [Language Reference](LANGUAGE.md) — syntax, types, variables, operators,
  control flow, functions, error handling, builtins, stdlib, modules, REPL,
  performance notes. **This is the canonical reference.**
- [Full Guide](bloomx_docs.md) — the complete language guide with worked
  examples and VM internals.

## Examples

Runnable scripts in [`../bloomx/examples/`](../bloomx/examples):

| Folder | Contents |
|---|---|
| [`01-basic/`](../bloomx/examples/01-basic) | Hello world, variables, control flow, functions, `switch`, errors |
| [`02-data/`](../bloomx/examples/02-data) | Strings, lists, maps |
| [`03-stdlib/`](../bloomx/examples/03-stdlib) | Standard library modules: math, strings, lists, maps, JSON, I/O, net, time |
| [`04-bench/`](../bloomx/examples/04-bench) | Benchmark scripts |
| [`05-torture/`](../bloomx/examples/05-torture) | Edge cases and regression tests |

## Where to go next

- New to BloomX → [Introduction](handbook/01-introduction.md)
- Want to write code now → [Quick Start](handbook/03-quick-start.md), then the
  [Language Reference](LANGUAGE.md)
- Curious how it works → [Architecture](handbook/02-architecture.md)
- Back to project overview → [README](../README.md)
