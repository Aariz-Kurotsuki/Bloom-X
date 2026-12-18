# 3. Quick Start

## Build

BloomX is a C99 program. You need `gcc`, `make` and `libm` (standard on
Linux/macOS).

```bash
cd bloomx
make
```

This produces two binaries in `bloomx/`:

- `bloomx` — the interpreter (also includes the REPL)
- `bloomx-lsp` — the language server for editor integration

Other build targets:

```bash
make debug    # debug build with AddressSanitizer + UBSan
make test     # run every example script in examples/
make bench    # run benchmark scripts
make clean    # remove build artifacts
```

## Run

```bash
./bloomx                                  # start the REPL
./bloomx examples/01-basic/hello.bx       # run a script file
./bloomx -e 'write(6 * 7)'                # evaluate an expression and print it
./bloomx --check script.bx                # parse/compile only, run nothing
./bloomx --profile script.bx              # print opcode/function/JIT counts to stderr
```

`--check`, `--debug` and `--profile` go before the script path. Use
`./bloomx --help` for the complete flag list.

## Your first script

Create `hello.bx`:

```bloomx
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
```

Run it with `./bloomx hello.bx`:

```
Hello, World!
sum 0..99 = 4950
```

A few syntax essentials you can see above:

- `letx name: value` declares a variable; assignment is `name = value`.
  Variables must be declared before use.
- Blocks use square brackets with a colon: `if cond: [ ... ]`,
  `cycle while cond: [ ... ]`, function bodies `func f() -> int: [ ... ]`.
- Comparisons are `<|` (less than) and `|>` (greater than); `<=` and `>=` are
  the same as usual. Equality is `==` / `!=`.
- `write(...)` prints its arguments followed by a newline.
- `<~ expr` returns a value from a function.

## Tour of the examples

| Folder | Start with | Shows |
|---|---|---|
| `examples/01-basic/` | `hello.bx` | Variables, `if`/`elif`/`else`, `cycle while`, `switch`/`case`, functions, closures, `try`/`catch` |
| `examples/02-data/` | string/list/map examples | Indexing, slicing, maps, `:>` smart push, multi-line literals |
| `examples/03-stdlib/` | `test_stdlib.bx` | `math`, `str`, `list`, `map`, `json`, `io`, `time`, `net` modules loaded with `resonate` |
| `examples/04-bench/` | `bench_all.bx` | Performance scripts you can time with `sys.time_ms()` |
| `examples/05-torture/` | — | Edge cases and regression tests; files named `error_*` fail by design |

Run any example directly: `./bloomx examples/01-basic/hello.bx`.

## Tests and benchmarks

```bash
cd bloomx
make test          # every example runs (error_* files must fail cleanly)
make bench         # benchmark scripts
```

From the repository root, `bloomx/benchmarks/run.py` compares BloomX against C,
Rust, JavaScript, Python and Perl on the same programs:

```bash
python3 bloomx/benchmarks/run.py
```

## Standard library and modules

The stdlib lives in `bloomx/stdlib/*.bx` and is written in BloomX itself. Load
modules with `resonate`:

```bloomx
resonate "stdlib/math.bx"
resonate "stdlib/json.bx" as json_mod

write(str(math.gcd(48, 18)))
write(json_mod.stringify(#{ "ok": true }))
```

The installed binary looks for the stdlib under `/usr/local/lib/bloomx/stdlib/`
(see `install.sh`). See the [Language Reference](../LANGUAGE.md) for every
module and builtin.

## Installing system-wide

From the repository root:

```bash
./install.sh      # builds, installs the binary, stdlib, examples, assets, MIME data
./uninstall.sh    # removes everything it installed
```

## Where to next

- Full syntax and API → [Language Reference](../LANGUAGE.md)
- Complete guide with examples → [Full Guide](../bloomx_docs.md)
- How the implementation works → [Architecture](02-architecture.md)
- All docs → [Docs hub](../README.md)

---

**Prev:** [Architecture](02-architecture.md)
