# BloomX v1.5.1.0

A fast, minimal, and expressive scripting language built from scratch in C.
BloomX has its own syntax identity — structured, symbol-driven, and purposeful.
Designed for general-purpose scripting today, and high-performance compute tomorrow.

> **Goal:** Run complex computation on weak hardware. Eventually — run large AI models on decade-old machines.

---

## Build

```bash
make
```

Requires: `gcc`, `make`, `libm` (standard on Linux/macOS).

---

## Run

```bash
./bloomx                                   # REPL mode
./bloomx examples/01-basic/hello.bx      # Run a script file
./bloomx examples/03-stdlib/test_stdlib.bx  # Run with stdlib
./bloomx -e 'write(42)'                  # Execute inline expression
```

Developer flags (combine them before the script path):

```bash
./bloomx --check script.bx               # parse + compile only, print "script.bx: ok"
./bloomx --debug script.bx               # dump bytecode chunks to stderr, then run (-d also works)
./bloomx --profile script.bx             # print opcode + function timings to stderr on exit
./bloomx --debug --profile script.bx     # both
```

Editors: `make` also builds `./bloomx-lsp`, a small Language Server Protocol
server for `.bx` files (JSON-RPC over stdin/stdout). It publishes compile
errors as diagnostics, shows keyword/builtin docs and declaration lines on
hover, and completes keywords, builtins and document identifiers. Point any
LSP-capable editor at the binary; `make test-lsp` drives it through its
protocol tests (needs `python3`).

---

## Hello World

```
letx name: "Kuro"
write("Hello " + name)
```

---

## Syntax (v1.5.1.0)

### Variables — declare with `letx`

```
letx x: 10
letx name: "BloomX"
letx nums: /[1, 2, 3]

x = 11              // assignment updates the declared variable
```

Every first use must be declared with `letx name: value`. Plain assignment (`=`)
updates an existing binding and never creates one; using an undeclared name is
a compile-time error. `/[...]` is a list literal. The `/` prefix marks
collection types.

### Scoped binding (`letx`)

Create a local variable that shadows any outer variable:

```
letx x: 10
if true: [
    letx x: 20      // new local, outer x untouched
    write(x)         // 20
]
write(x)             // 10
```

`letx` always creates in the current scope — it never walks up.

### Literals and types

```bloomx
42   -7   0                      // int (signed 64-bit)
3.14   1e10   2e-3              // float
"text\n\t\"\\"                   // str (escapes: \n \t \\ \")
"""multi
line"""                          // str across several lines
</"x = {x + 1}"/>                // interpolated str (expression inside { })
true   false   none              // bool, none
/[1, 2, 3]                       // list
#{"name": "Kuro", "n": 1}        // map (string keys)
```

List and map items can be read with `xs[0]` / `m["key"]` (negative list
indices count from the end) and assigned with `xs[0] = 99` / `m["key"] = 1`.

### Operators

| symbol | meaning |
|---|---|
| `\|>` / `<\|` | greater than / less than |
| `>=` / `<=` | greater than or equal / less than or equal |
| `==` / `!=` | equal / not equal |
| `+ - * / %`, `-x` | arithmetic |
| `and`, `or`, `not` | logical (short-circuit; `and`/`or` return the deciding operand) |
| `x ?? fallback` | fallback when `x` is `none` |
| `v in list` | membership test (list or map) |
| `(4) :> xs`, `(0, 99) :> xs`, `("k", v) :> m` | push into a list or map |

Precedence, loosest to tightest: `or` → `??` → `and` → `not` → comparisons /
`in` → `+ -` → `* / %` → unary `-` → postfix. Comparisons do not chain.

---

### Functions

```
func add(a: int, b: int) -> int: [
    <~ a + b
]

write(add(3, 4))
```

`func` defines a function. `[...]` is the body block. `<~` returns a value. `</>` exits the program.

Trailing parameters can have defaults, evaluated per call in the function's scope:

```
func greet(name: str, greeting: str = "Hello") -> str: [
    <~ greeting + ", " + name
]
write(greet("Kuro"))            // Hello, Kuro
write(greet("Kuro", "Hi"))      // Hi, Kuro
```

---

### Smart Push Operator (`:>`)

Append to a list, insert at an index, or set a map key-value pair:

```
letx nums: /[1, 2, 3]
(4) :> nums              // append → [1, 2, 3, 4]
(0, 99) :> nums          // insert at 0 → [99, 1, 2, 3, 4]

letx map: #{}
("name", "Kuro") :> map  // map → #{"name": "Kuro"}
```

---

### Conditionals

```
letx x: 10
if x |> 10: [
    write("big")
] elif x == 10: [
    write("exact")
] else: [
    write("small")
]
```

| symbol | meaning |
|---|---|
| `\|>` | greater than |
| `<\|` | less than |
| `>=` | greater than or equal |
| `<=` | less than or equal |
| `==` | equal |
| `!=` | not equal |

Multi-way branch:
```
switch x: [
    case 1: [ write("one") ]
    case 2: [ write("two") ]
    else: [ write("other") ]
]
```

---

### Loops

```
letx x: 0
letx nums: /[1, 2, 3]

// repeat N times //
cycle 5: [
    write("repeat")
]

// while condition //
cycle while x <| 100: [
    x = x + 1
]

// iterate a list //
cycle each item in nums: [
    write(item)
]

// iterate a string //
cycle each ch in "hello": [
    write(ch)
]

// with index (lists and strings) //
cycle each i, item in nums: [
    write(i, item)
]

// iterate a map (key, value) //
cycle each key, val in #{ "a": 1, "b": 2 }: [
    write(key, val)
]

// yield 1 ms per iteration so a tight loop does not hog the CPU //
cycle each @throttle item in nums: [
    write(item)
]
```

`break` and `continue` work inside all loop types.

### try / catch / assert

```bloomx
try: [
    letx z: 1 / 0
] catch err: [          // err = error message (str)
    write("caught:", err)
]

assert(cond, "message")  // runtime assertion
assert(cond)
```

### Statements and helpers

```bloomx
pulse: [ ... <~ value ]   // run this block now as an anonymous function
probe x   probe *         // debug: print a value and its type / dump the scope
swap(a, b)                // swap two variables in place
eval("1 + 2")             // run source in the current scope (→ 3)
exit()   exit(1)          // terminate with exit code 0 / 1
</>                       // terminate the program (statement)
```

### Foreign declarations (FFI)

Top level of a script or module only:

```bloomx
foreign "libm.so": [
    func cos(x: float64) -> float64
]
write(cos(0.0))    // 1.0
```

### Keywords

Reserved: `func if elif else switch case cycle each while in true false none and
or not break continue resonate foreign as try catch probe pulse letx int float
str bool void`. `from` is only recognised inside a `resonate` line; `match` is
not a keyword.

---

### Comments

```
// this is a comment //

/// this is
    a multi-line comment ///
```

---

### Modules

```
resonate "stdlib/math.bx"

write(PI)
write(max(3, 7))
```

`resonate` loads a `.bx` file once. Re-resonating the same file is a no-op.

```
resonate math                               // short stdlib name
resonate "stdlib/math.bx"                   // full form (relative to this file)
resonate "stdlib/math.bx" as math           // namespace map: math.PI, math.sq(5)
resonate sq, dot from "stdlib/math.bx"      // selected names only
```

---

## Standard Library

Load with `resonate`. All libs live in `stdlib/`.

| module | how to load | what's inside |
|---|---|---|
| math | `resonate math` | `PI`, `degrees`, `clamp`, `max`, `min`, `sq`, `cube`, `sign`, `gcd`, `lcm`, `factorial`, `sigmoid`, `relu`, `tanh_fn`, `leaky_relu`, `softmax`, `dot` |
| list | `resonate list` | `sum`, `reverse`, `range`, `has_deep`, `map`, `filter`, `reduce`, `any`, `all`, `min_val`, `max_val`, `zip`, `flatten` |
| str  | `resonate str`  | `repeat`, `pad_left`, `pad_right`, `is_digit`, `is_alpha`, `count`, `parse_int`, `parse_float`, `chr`, `ord` |
| io   | `resonate io`   | `read_lines`, `read_int`, `read_float`, `clear_screen`, `sleep` |
| json | `resonate json` | `json_parse`, `json_parse_strict`, `json_stringify`, `json_roundtrip` |
| net  | `resonate net`  | `net_send_all`, `net_recv_exact`, `net_recv_until_eof`, `net_send_file`, `net_recv_file`, `net_server` |
| os   | `resonate os`   | `join`, `basename`, `dirname`, `exists`, `args` |
| time | `resonate time` | `now`, `elapsed`, `bench`, `fmt`, `sleep` |
| sigil | `resonate sigil` | pure-language SHA-256, HMAC-SHA256, HKDF-SHA256, HChaCha20, ChaCha20, Poly1305 and XChaCha20-Poly1305 (experimental, not constant-time; see docs) |

Both `resonate math` and the quoted path form `resonate "stdlib/math.bx"`
load a module.

### Built-in functions (no resonate needed)

| function | description |
|---|---|
| `write(x)` | print value to stdout |
| `read()` | read line from stdin |
| `num.int(x)` | convert to integer |
| `num.float(x)` | convert to float |
| `num.abs(x)` | absolute value |
| `num.sqrt(x)` | square root |
| `num.pow(x, y)` | x to the power of y |
| `num.floor(x)` | floor |
| `num.ceil(x)` | ceiling |
| `str.len(x)` | string length in characters (UTF-8 code points) |
| `str.bytes(x)` | string length in bytes |
| `str.upper(x)` | uppercase |
| `str.lower(x)` | lowercase |
| `str.char(s, i)` | character (UTF-8 code point) at index i |
| `str.from(x)` | convert value to string |
| `str.split(s, sep)` | split string into list |
| `str.has(s, sub)` | substring test |
| `str.replace(s, old, new)` | replace substrings |
| `str.trim(s)` | trim whitespace |
| `str.starts_with(s, pre)` / `str.ends_with(s, suf)` | prefix / suffix test |
| `str.join(lst, sep)` | join list of strings |
| `str.repeat(s, n)` | repeat string |
| `list.len(x)` | list length |
| `list.push(lst, x)` | append to list |
| `list.pop(lst)` | remove last item |
| `list.first(lst)` / `list.last(lst)` | peek first / last |
| `list.sort(lst)` | sort in place (numbers then strings) |
| `list.slice(lst, start, end)` | extract sublist |
| `list.merge(a, b)` | combine two lists |
| `map.get(m, key)` | get value from map |
| `map.has(m, key)` | check if key exists |
| `map.del(m, key)` | delete key in place |
| `map.keys(m)` / `map.vals(m)` | list of keys / values |
| `map.merge(a, b)` | combine two maps |
| `json.parse(text)` / `json.stringify(v)` | JSON decode / encode |
| `sys.args()` | get command line arguments |
| `sys.sleep(ms)` | sleep milliseconds |
| `type(x)` / `len(x)` | type name / length |
| `assert(cond, msg?)` | runtime assertion |
| `exit(code?)` | exit with status code |
| `swap(a, b)` | swap variable values |

### Error Handling

```
try: [
    risky_operation()
] catch err: [
    write("Error: " + err)
]
```

### Loop Hints

```
cycle each @throttle item in big_list: [
    process(item)
]
```

`@throttle` goes after `each` and sleeps 1 ms per iteration so a tight loop
does not hog the CPU. Throttled loops always run on the VM (the JIT declines
them).

### Foreign functions (FFI)

Declare C functions from a shared library at the top of a script, or in a
bridge module loaded with `resonate`:

```bloomx
foreign "libm.so": [
    func cos(x: float64) -> float64
    func pow(x: float64, y: float64) -> float64
]
write(cos(0.0))
```

Types: `int32`, `int64`, `float32`, `float64`, `bool`, `str` (copy-in /
copy-out, `NULL` becomes `none`), opaque `handle` values (`NULL` ⇄ `none`),
and `none` (`void`) returns, plus the Gate 3 shapes: `out T` parameters with
`&variable`, `handle consumes` destroyers, `in T` list pointers, `struct`
values and `callback` function pointers. `ffi.errno()` reports the `errno`
left by the last call. At most 6 parameters per function.

Loop and function-body sites compile native x86-64 SysV calls directly for
scalar, `str` and `none` signatures; plain `handle` arguments/returns are
lifted into native loop sites with inline token validation. `out`/`&variable`,
`consumes`, `in` lists, structs and callbacks run on the VM (the JIT declines
those sites, with byte-identical results and errors). With the current
release the AURORA sky+water hot path (`tools/gfxbench/`) runs at 2.18 ms/frame
headless vs 0.91 ms/frame in C (2.4× C; it was 44–49 ms/frame on the VM).
See `examples/06-ffi/`, [docs/FFI_STAGE1.md](docs/FFI_STAGE1.md),
[docs/FFI_GFX_SHIM.md](docs/FFI_GFX_SHIM.md) and the FFI chapter in
[docs/bloomx_docs.md](docs/bloomx_docs.md).

> **Safety:** foreign code runs **in-process**. A buggy or crashing C library
> can crash BloomX — there is no process isolation. Only bind libraries you
> trust, and make sure each declared type matches the real C signature.

---

## Examples

```bash
./bloomx examples/01-basic/hello.bx
./bloomx examples/01-basic/functions.bx
./bloomx examples/01-basic/loops.bx
./bloomx examples/02-data/arrays.bx
./bloomx examples/03-stdlib/test_stdlib.bx
./bloomx examples/04-bench/bench_loop.bx
```

### Networking benchmark

`make bench-net` runs the same loopback TCP protocol (32 MiB streamed, 2000
round trips) in BloomX's framed `net.*` layer and in raw-socket drivers for C,
Python, Node, Go and Ruby (whichever are installed). See `tools/netbench/`.

### Graphics (optional SDL shim)

`examples/06-ffi/gfx_*.bx` draw windows through `shim/libbxgfx.so`, a small
C library loaded with the normal FFI. It is **software-rendered on the CPU on
one core**: no GPU path and no vsync. Hot-loop draw calls are lifted into the
native JIT (only `out`/`consumes`/`str`+handle calls such as `poll_event`,
`destroy_window` and `create_window` stay on the VM). AURORA's full-detail
pure 20-frame render loop now runs at roughly 3.2–3.5 ms/frame (~300 FPS)
headless on the sandbox VM (it was ~53–56 ms/frame before the handle-call JIT
lift); balanced ≈ 2.45–2.63 ms/frame, fast ≈ 2.34–2.47 ms/frame, `--step 3`
≈ 2.3–2.8 ms/frame. The interactive demo sleeps 12 ms per frame, so on-screen
FPS is paced around 60–66. The `--quality high|balanced|fast` switch and
`--step N` (1..20) still let you trade detail for fewer draw calls, and the
HUD shows the render grid and measured FPS; nothing lowers resolution
silently. It is not built by `make` and not needed by other BloomX programs.
Read the honest details in [`docs/GFX_LIMITS.md`](docs/GFX_LIMITS.md) and
[`docs/FFI_GFX_SHIM.md`](docs/FFI_GFX_SHIM.md).

`examples/06-ffi/gfx_bridge_arena.bx` puts the bridge itself on screen: every
frame it runs six FFI lanes (libm floats, libc strings, shim pixel reads and
writes, a pure BloomX baseline and a mixed lane), measures ns/call for each,
and draws the result — lane speed bars, 60-sample sparklines, frame rate,
total calls and a live parity check (bridge `sqrt` vs `num.sqrt`, `strchr`
length, and a pixel written then read back). `Space` pauses, `1`/`2`/`3` pick
a light/standard/heavy per-frame budget, `R` resets and `Esc` quits. On slower
hardware start with `--budget 1200`, and `--save out.ppm` writes a snapshot
headlessly. It needs no OpenGL — the shim is a software framebuffer on SDL2.

---

## Status (constellation hook)

`bloomx --status` prints BloomX's version and state and publishes
`~/.local/state/bloomx/status.json` (override with `BLOOMX_STATE_DIR` or
`XDG_STATE_HOME`). `bloomx --status --json` prints the same as one JSON line,
including any neighbour project that publishes a `status.json` next to it.


## Architecture

See [`docs/handbook/`](docs/handbook/) for the full technical documentation and language reference.
---

## Status

Phase 1 complete — BloomX is a working scripting language with a bytecode VM,
copy-on-write values, computed-goto dispatch, and native JIT for supported loops
and function bodies.
v1.0.1.0 added computed-goto dispatch (~8% faster), string interning, `letx`, `:>` operator, and 5 bug fixes.
v1.1/v1.2 added switch/case, default parameters, multi-line strings and maps, `eval`, JSON, networking, the LSP, `--debug`/`--check`/`--profile`.
v1.3.0.0 adds the whole-loop native JIT for `cycle while` (native int/float math, `break`/`continue`, numeric conversions) and function-body JIT — up to ~90× faster than the bytecode VM on numeric loops.

---
## Version Structure.
```
1.2.3.5
| | | |
| | | └── STAGE (patch fixes)
| | └──── PHASE (feature maturity)
| └────── MINOR (new features)
└──────── MAJOR (breaking changes)
```
---

## License

Bloom-X is source-available under the [Bloom-X Community License (BXL-1.0)](LICENSE).
Personal, educational and research use, internal business use, and building or selling
applications and services with Bloom-X (including commercial ones) are permitted without
charge. Selling or commercially redistributing Bloom-X itself as a standalone language,
runtime, package or developer tool requires the Copyright Holder's prior written permission.
See `LICENSE` for the full terms.
