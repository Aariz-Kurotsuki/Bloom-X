# BloomX

A bytecode-compiled, dynamically-typed scripting language built from scratch in C.
BloomX has its own syntax identity — structured, symbol-driven, and purposeful —
and is designed to run heavy workloads fast on old, weak hardware. It compiles
source to bytecode at runtime and executes it on a purpose-built stack VM with a
whole-loop native JIT for `cycle while` loops.

> **Goal:** run complex computation on weak hardware.

**Version:** 1.3.0.0 · **Platforms:** Linux, macOS, Windows · **License:** placeholder — no rights granted yet (see [LICENSE](LICENSE))

---

## Features

- **One small, fast binary** — lexer, parser, compiler, VM, standard library and JIT
  in C99 with no external dependencies beyond `libm`.
- **Distinctive, unambiguous syntax** — `<|` / `|>` comparisons, `<~` return,
  `:>` smart push, `/[...]` lists, `#{...}` maps, `[...]` blocks, no semicolons.
- **Scoped `letx` bindings** that shadow without mutating, declare-before-use
  checking with clear compile errors, and default function parameters.
- **Control flow** — `if` / `elif` / `else`, `switch` / `case`, `cycle while`,
  `cycle each`, `break` / `continue`, `try` / `catch`, `</>` and `exit(code)`.
- **Data types** — ints, floats, bools, strings, lists, maps, `none`, functions
  and closures, with reference-counted strings and copy-on-write containers.
- **Standard library** written in BloomX (`stdlib/`) plus built-ins: strings,
  lists, maps, JSON, `eval`, file I/O, `sys.*`, `net.*` sockets, time and math.
- **Whole-loop native JIT** for `cycle while` loops: int/float/bool arithmetic,
  comparisons, `if`/`elif`/`else`, `break`/`continue`, list indexing, loop-body
  `letx` locals, `exit` in loops, and `switch` in loop bodies. It never changes
  language semantics or error messages; anything unsupported simply runs on the
  bytecode VM.
- **Tooling** — REPL, `--check`, `--debug`, `--profile`, a language server
  (`bloomx-lsp`), and benchmarks against C, Rust, JS, Python and Perl.

---

## Quick start

Requires `gcc`, `make` and `libm` (standard on Linux/macOS).

```bash
git clone https://github.com/<your-account>/Bloom-X.git
cd Bloom-X/bloomx
make
./bloomx examples/01-basic/hello.bx
```

Run a script, an inline expression, or start the REPL:

```bash
./bloomx script.bx                 # run a file
./bloomx -e 'write(6 * 7)'         # evaluate an expression
./bloomx                           # interactive REPL
./bloomx --check script.bx         # parse/compile only
```

System-wide install from the repo root: `./install.sh` (remove with `./uninstall.sh`).

**Next:** [Quick Start guide](docs/handbook/03-quick-start.md) →
[Language Reference](docs/LANGUAGE.md)

---

## A taste of BloomX

```bloomx
// hello.bx
letx name: "World"
write("Hello, " + name + "!")

func sum_to(n: int) -> int: [
    letx i: 0
    letx s: 0
    cycle while i <| n: [
        s = s + i
        i = i + 1
    ]
    <~ s
]

write("sum 0..99 = " + str(sum_to(100)))

switch sum_to(4): [
    case 6: [ write("six") ]
    else: [ write("not six") ]
]
```

```
Hello, World!
sum 0..99 = 4950
six
```

---

## Documentation

All documentation starts at the [docs hub](docs/README.md):

| Document | What it covers |
|---|---|
| [1. Introduction](docs/handbook/01-introduction.md) | What BloomX is and the ideas behind it |
| [2. Architecture](docs/handbook/02-architecture.md) | How the lexer, parser, compiler, VM and runtime fit together |
| [3. Quick Start](docs/handbook/03-quick-start.md) | Build, run, REPL, examples tour, source layout, tests |
| [Language Reference](docs/LANGUAGE.md) | Concise reference: syntax, types, operators, builtins, stdlib, modules |
| [Full Guide](docs/bloomx_docs.md) | Complete language guide with examples and VM internals |
| [Examples](bloomx/examples) | Runnable `.bx` programs, grouped by topic |

---

## Repository layout

| Path | Contents |
|---|---|
| `bloomx/src/` | C source — lexer, parser, compiler, VM, environment, stdlib built-ins, JIT |
| `bloomx/stdlib/` | Standard library written in BloomX (`.bx` files) |
| `bloomx/examples/` | Example and regression scripts, grouped by topic |
| `bloomx/benchmarks/` | Cross-language benchmarks (BloomX, C, Rust, JS, Python, Perl) |
| `bloomx/assets/` | Icons, MIME definitions and branding |
| `bloomx/Makefile` | Build, test and benchmark targets |
| `docs/` | Handbook, language reference and full guide |
| `install.sh` / `uninstall.sh` | System-wide install and clean removal |

Build targets (run inside `bloomx/`): `make`, `make debug`, `make test`, `make bench`, `make clean`.
See [CONTRIBUTING.md](CONTRIBUTING.md) for details.

---

## Contributing

Issues and pull requests are welcome — see [CONTRIBUTING.md](CONTRIBUTING.md).

## License

**No license has been chosen yet.** The `LICENSE` file is a temporary
placeholder kept for display only; it grants no rights to use, copy, modify
or distribute this software. It will be replaced with the real license once
the project author decides. See [LICENSE](LICENSE).
