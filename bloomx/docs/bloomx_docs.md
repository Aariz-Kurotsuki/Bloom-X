# BloomX Language Documentation
### v1.5.1.0 — Complete Reference

---

## Table of Contents

1. [What is BloomX](#1-what-is-bloomx)
2. [Architecture](#2-architecture)
3. [Quick Start](#3-quick-start)
4. [Syntax Rules](#4-syntax-rules)
5. [Types & Values](#5-types--values)
6. [Variables & Scope](#6-variables--scope)
7. [Operators](#7-operators)
8. [Strings](#8-strings)
9. [Lists](#9-lists)
10. [Maps](#10-maps)
11. [Control Flow](#11-control-flow)
12. [Functions](#12-functions)
13. [Error Handling](#13-error-handling)
14. [Built-in Functions](#14-built-in-functions)
15. [Standard Library](#15-standard-library)
16. [Modules](#16-modules)
17. [REPL](#17-repl)
18. [Performance Guide](#18-performance-guide)
19. [VM Internals](#19-vm-internals)
20. [Foreign Function Interface (FFI)](#20-foreign-function-interface-ffi)

---

## 1. What is BloomX

BloomX is a statically-compiled, dynamically-typed scripting language built from scratch in C. Its primary goal is to run complex, heavy workloads on old and resource-constrained hardware — fast, efficiently, and without crashing under load.

> **v1.3.0.0** — adds a whole-loop native JIT for `cycle while` loops (native int/float arithmetic, `break`/`continue`, numeric conversions). Earlier: **v1.1/v1.2** added `switch`/`case`, default parameters, multi-line strings and maps, `eval`, JSON, networking, and `--debug`/`--check`/`--profile`; **v1.0.1.0** added `letx` scoped bindings, `:>` smart push operator, computed goto VM dispatch (~8% faster), string interning, scientific notation support, and 5 bug fixes.

It is not trying to be Python. It is not trying to be Lua. It has its own syntax, its own philosophy, and its own way of doing things. Every design decision — from the `<|`/`|>` comparison operators to the `<~` return arrow — exists to keep the language unambiguous, readable at a glance, and free of the parser headaches that come with angle brackets or semicolons.

BloomX compiles source code to bytecode at runtime and executes it on a purpose-built stack-based virtual machine. The entire implementation — lexer, parser, compiler, VM, standard library — lives in a single small binary that starts instantly and stays out of the way.

---

## 2. Architecture

Understanding how BloomX works internally makes everything else click. Source code passes through four stages before anything executes.

```
Source (.bx file)
      │
      ▼
  [ Lexer ]          lexer.c
  Converts raw text to a flat stream of tokens.
  Tracks line/column for precise error reporting.
      │
      ▼
  [ Parser ]         parser.c
  Consumes tokens and builds an Abstract Syntax Tree (AST).
  Handles precedence, block structure, and all language constructs.
      │
      ▼
  [ Compiler ]       vm.c (compile_node)
  Walks the AST and emits bytecode instructions into a Chunk.
  Performs constant folding, name pool deduplication, and
  resolves all builtin dispatch at compile time — not runtime.
      │
      ▼
  [ Virtual Machine ]  vm.c (vm_run)
  Executes bytecode on a stack-based VM.
  Manages a scope chain of hash-table environments (Env).
  Handles I/O, error recovery, and stdlib calls.
```

### Key Data Structures

**BloomValue** (`value.h`) — a tagged union representing any value in the language. Every variable, argument, return value, and stack slot is a `BloomValue`. The tag field identifies the type; the union holds the actual data. Strings are heap-allocated and reference-counted. Lists store values in a flat contiguous array for cache locality.

**Chunk** — a compiled function or script body. Contains the bytecode array, a constant pool (for literal values and name strings), and line number information for error reporting.

**Env** (`env.c`) — a variable scope implemented as an open-addressing hash table. Each function call or block creates a child Env that chains to its parent. Variable lookup walks up the chain. Because it's a hash table, lookup is O(1) average — critical for tight loops.

**VM** (`vm.h`) — the execution engine. Holds the instruction pointer, a value stack, the current Env chain, a try-frame stack for error recovery, and metadata like script arguments.

**Error system** (`error.c`) — all errors go through a single path. The error function fills a message buffer, prints a Rust-style source snippet with a caret indicator, and calls `longjmp` to unwind to either the nearest try-frame or the top-level `setjmp` in `main.c`. No exceptions, no heap allocation on the error path.

---

## 3. Quick Start

```bash
# Build
make

# Run a file
./bloomx hello.bx

# Start the REPL
./bloomx

# Pass arguments to a script
./bloomx script.bx arg1 arg2

# Evaluate an expression
./bloomx -e 'write("hello")'

# Version and help
./bloomx --version
./bloomx --help

# Developer flags (may be combined before the script path)
./bloomx --check script.bx      # parse and compile only; prints "script.bx: ok"
./bloomx --debug script.bx      # dump compiled bytecode chunks to stderr, then run (-d works too)
./bloomx --profile script.bx    # profile report (opcodes, calls, timings) to stderr on exit
./bloomx --no-cache script.bx   # bypass the compiled-program cache (.bxc)

# Status / constellation interface (no script)
./bloomx --status               # version + state; publishes status.json (see below)
./bloomx --status --json        # same, as one machine-readable JSON line
```

**Status file.** `bloomx --status` writes a small schema-1 JSON file naming
the project, version, `ok` status, platform, pid and update time:
`$BLOOMX_STATE_DIR/status.json`, else `$XDG_STATE_HOME/bloomx/status.json`,
else `$HOME/.local/state/bloomx/status.json`. It is written through a temp
file and atomic rename. The command also lists any neighbour directory next
to it (and under `~/.cache-mango`) that contains a `status.json`; neighbours
are optional and a missing state location is reported, not fatal.

**Graphics (SDL shim).** `examples/06-ffi/gfx_*.bx` use `shim/libbxgfx.so`,
an optional software renderer on the CPU: one core, no GPU path, no vsync.
AURORA's full-detail render grid is explicit (`--quality high|balanced|fast`
or `--step N`, nothing lowers resolution silently); with the native JIT
handle-call lift the pure 20-frame render loop runs at roughly 3.2-3.5
ms/frame (~300 FPS) headless on the sandbox, while the interactive demo
paces itself with a 12 ms sleep per frame. See `docs/GFX_LIMITS.md` and the
FFI chapter below.

**Compiled-program cache (`.bxc`).** Parsed programs are cached so later runs
skip lexing and parsing. The cache stores the parsed AST (not raw bytecode),
validated against the source length + FNV-1a hash, the format version and the
compiler signature; on a hit the AST is re-compiled as usual, so bytecode, JIT
behaviour, errors, `--debug` output and `--profile` results are identical to an
uncached run. Main scripts and imported modules are cached separately (`-e`,
the REPL and `eval()` are not). Location: `$BLOOMX_CACHE_DIR`, else
`$XDG_CACHE_HOME/bloomx`, else `$HOME/.cache/bloomx`. Disable with `--no-cache`
or `BLOOMX_NO_CACHE=1`; set `BLOOMX_CACHE_DEBUG=1` to print `hit`/`miss`/`saved`
lines to stderr. Corrupt or stale entries fall back silently to a normal parse
and are rewritten.

**hello.bx**
```
letx name: "Kuro"
write("Hello", name)
```

Output:
```
Hello Kuro
```

BloomX files use the `.bx` extension. There are no required imports, no main function, no ceremony. Code at the top level runs immediately.

---

## 4. Syntax Rules

### Comments

```
// Single-line comment

/// This is a
    multi-line comment
    spanning several lines ///
```

### Blocks

Blocks use square brackets. There are no curly braces, no `begin`/`end`, no indentation requirement.

```
if x == 1: [
    write("one")
]
```

### Newlines

Statements are separated by newlines. There are no semicolons. Blank lines are ignored. A statement must fit on one logical line — continuations are not supported.

### Identifiers

Names start with a letter or `_` and may contain letters, digits, and underscores. Names are case-sensitive.

```
my_var    result2    _private    MAX
```

### Keywords

Reserved words (cannot be used as variable or function names):

```
func  if  elif  else  switch  case  cycle  each  while  in
true  false  none  and  or  not  break  continue
resonate  foreign  as  try  catch  probe  pulse  letx
int  float  str  bool  void
```

Notes:

- `int`, `float`, `str`, `bool` are type keywords and are also accepted as conversion call names (`int("42")`, `str(5)`); `void` is reserved for FFI declarations only.
- `from` is not reserved — it is recognised only in a `resonate ... from ...` line, so it can be used as a variable name.
- `match` is not a keyword either.
- `write`, `read`, `len`, `type`, `assert`, `swap`, `exit`, `eval`, `help` and the `num.` / `str.` / `list.` / `map.` / `io.` / `sys.` / `net.` / `proc.` / `json.` / `ffi.` names are built-ins, not keywords.

### Syntax at a Glance

Every form in the language; details for each are in the sections that follow.

```bloomx
// ── Literals ────────────────────────────────────────────────────────────────
42   -7   0                      // int (signed 64-bit)
3.14   1e10   2e-3              // float
"text\n\t\"\\"                   // str (escapes: \n \t \\ \")
"""multi
line"""                          // str across several lines
</"x = {x + 1}"/>                // interpolated str (any expression in { })
true   false   none              // bool, none
/[1, 2, 3]                       // list
#{"name": "Kuro", "n": 1}        // map (string keys)

// ── Variables ───────────────────────────────────────────────────────────────
letx x: 10                       // declare (new binding in this scope; before use)
x = 11                           // update an existing binding
xs[0] = 99                       // list index assign
m["k"] = 1                       // map key assign / add

// ── Operators (loosest → tightest) ──────────────────────────────────────────
// or → ?? → and → not → comparisons / in → + - → * / % → unary - → postfix
a + b   a - b   a * b   a / b   a % b   -a
a <| b   a |> b   a <= b   a >= b   a == b   a != b
a and b   a or b   not a         // short-circuit; return the deciding operand
x ?? fallback                    // fallback when x is none
v in list                        // membership (list or map)
(4) :> xs                        // push into list: append
(0, 99) :> xs                    // push into list: insert at index
("k", v) :> m                    // push into map: set key (statement form)

// ── if / elif / else ────────────────────────────────────────────────────────
if cond: [ ... ] elif cond: [ ... ] else: [ ... ]

// ── switch / case ───────────────────────────────────────────────────────────
switch value: [
    case 1: [ ... ]
    case "a": [ ... ]
    else: [ ... ]                // optional, must be last
]

// ── Loops ───────────────────────────────────────────────────────────────────
cycle 5: [ ... ]                          // repeat 5 times
cycle while cond: [ ... ]                 // while condition
cycle each item in list: [ ... ]          // list, string or map keys
cycle each i, item in list: [ ... ]       // index, item
cycle each key, val in map: [ ... ]       // key, value
cycle each ch in "text": [ ... ]          // characters of a string
cycle each @throttle item in list: [ ... ]// yield 1 ms per iteration
break                                     // leave the innermost loop
continue                                  // skip to the next iteration

// ── Functions ───────────────────────────────────────────────────────────────
func add(a: int, b: int = 2) -> int: [    // trailing parameters may have defaults
    <~ a + b                              // <~ returns a value
]
letx double: func(x) -> any: [ <~ x * 2 ] // anonymous function (lambda)

// ── Errors ──────────────────────────────────────────────────────────────────
try: [ ... ] catch err: [ write("caught:", err) ]
assert(cond, "message")
assert(cond)

// ── Statements and helpers ──────────────────────────────────────────────────
pulse: [ ... <~ value ]                   // run this block now as an anonymous function
probe x     probe x, y     probe *        // debug: value and type, or whole scope
swap(a, b)                                // swap two variables in place
eval("1 + 2")                             // run source in the current scope → 3
exit()   exit(1)                          // terminate with exit code 0 / 1
</>                                       // terminate the program (statement)

// ── Modules ─────────────────────────────────────────────────────────────────
resonate math                             // short stdlib name
resonate "stdlib/math.bx"                 // full form (path relative to this file)
resonate "stdlib/math.bx" as math         // namespace map: math.PI, math.sq(5)
resonate sq, dot from "stdlib/math.bx"    // selected names only

// ── Foreign functions (FFI, top level only) ─────────────────────────────────
foreign "libm.so": [
    func cos(x: float64) -> float64
]
```

---

## 5. Types & Values

BloomX has eight types. The `type()` builtin returns the type name as a string.

| Type   | Literal                  | `type()` returns |
|--------|--------------------------|------------------|
| `int`  | `42`, `-7`, `0`          | `"int"`          |
| `float`| `3.14`, `-0.5`, `1.5e10`, `2e-3`, `1.0` | `"float"`        |
| `str`  | `"hello"`, `""`          | `"str"`          |
| `bool` | `true`, `false`          | `"bool"`         |
| `none` | `none`                   | `"none"`         |
| `list` | `/[1, 2, 3]`             | `"list"`         |
| `map`  | `#{"key": val}`          | `"map"`          |
| `func` | defined with `func`      | `"func"`         |

### Type Conversions

Explicit conversion is done with builtin functions:

```
num.int("42")       // → 42
num.float("3.14")   // → 3.14
str.from(99)        // → "99"
```

Arithmetic between `int` and `float` automatically promotes to `float`:

```
write(1 + 2.0)   // 3.0
```

### The `none` value

`none` is BloomX's null. It is a real value — it can be stored, passed, and returned. Use `??` to provide a fallback when a value might be `none`:

```
val = map.get(m, "key") ?? "default"
```

---

## 6. Variables & Scope

Variables must be declared before use. `letx` declares a name in the current scope; assignment (`=`) updates an existing binding and never creates one.

```
letx x: 10
x = x + 1    // updates the same x
```

Declarations are checked top to bottom. Reading or assigning a name that has not been declared yet is a compile-time error (`E200`); the program does not start, and every undeclared occurrence in the file is reported:

```
write(x)     // error[E200] undeclared variable 'x' (declare it first with 'letx x: ...')
letx x: 10
```

Function parameters, `cycle each` variables, and `catch` variables count as declarations for their scope. Declaring the same name twice in one scope is allowed — the latest declaration wins.

### Scope Rules

Each function call and each block creates a new scope. Functions are lexically scoped: a function's parent scope is the scope where it was defined, not the scope where it is called. Inner scopes can read and write variables from outer scopes once they are declared. Variables declared inside a block are visible only within it.

```
letx total: 0
cycle each n in /[1, 2, 3]: [
    total = total + n    // writes to outer 'total'
    letx inner: n * 2    // 'inner' only exists here
]
write(total)    // 6
```

### Scoped Binding (`letx`)

`letx` declares a new binding in the current scope, shadowing any outer variable with the same name:

```
letx x: 10
if true: [
    letx x: 20   // new local, outer x untouched
    write(x)     // 20
]
write(x)          // 10
```

Assignment (`=`) walks up the scope chain and updates an existing variable if found; it never creates a binding.

> Note: some older illustrative snippets in this reference omit `letx`. Under the current compiler every first use needs a declaration — write `letx name: value` before `name = value`.

### Debugging Scope

```
probe x         // prints [x : int] = 10
probe *         // dumps all variables in current + parent scopes
```

`probe` is a development tool. It prints to stdout and has no effect on program execution. Remove it before production use.

---

## 7. Operators

### Arithmetic

```
x + y    // addition (also string concatenation)
x - y    // subtraction
x * y    // multiplication
x / y    // division (int / int → int, any float → float)
x % y    // modulo
```

### Comparison

BloomX uses `<|` and `|>` instead of `<` and `>`. This eliminates ambiguity with angle-bracket constructs in the lexer and makes comparisons scannable at a glance.

| Operator | Meaning               |
|----------|-----------------------|
| `<|`     | less than             |
| `|>`     | greater than          |
| `<=`     | less than or equal    |
| `>=`     | greater than or equal |
| `==`     | equal                 |
| `!=`     | not equal             |

```
if score |> 90: [ write("A") ]
cycle while i <| list.len(items): [ ... ]
```

**Equality across types.** `==` and `!=` never raise on mismatched types: values
of different types are simply not equal (`1 == "1"` and `true == 1` are `false`,
`none == 0` is `false`, `none != 0` is `true`). `switch`/`case` uses the same
rule. Ordering comparisons (`<|`, `|>`, `<=`, `>=`) still raise a catchable type
mismatch for unrelated types. `int` and `float` compare numerically (`1 == 1.0`
is `true`).

**No chained comparisons.** `a <| b <| c` is a compile error (E200); write
`a <| b and b <| c`, or parenthesize a comparison whose boolean result you want
to compare (`(a <| b) == false`).

**Floats print with a decimal point.** `write(10.0)` prints `10.0` and
`write(-0.0)` prints `-0.0`; `str.from` and string interpolation use the same
form. Integers print without a decimal point.

**Integer literals** must fit in a signed 64-bit integer (`-9223372036854775808`
to `9223372036854775807`); a larger source literal is a parse error (E100). Use
a float literal such as `1e19` for larger approximate values.

### Logical

```
x and y    // both truthy
x or y     // either truthy
not x      // invert
```

Short-circuit evaluation applies: `and` stops at the first falsy value, `or` stops at the first truthy value. The result is the deciding operand (as in Python): `0 or "x"` is `"x"`, `"a" and "b"` is `"b"`, `0 and "x"` is `0`, `none or 42` is `42`.

`not` binds looser than comparisons: `not 2 == 1` parses as `not (2 == 1)` → `true`. Precedence is `or` → `??` → `and` → `not` → comparisons → `+ -` → `* / %` → unary `-` → postfix.

### Nullish Coalescing

```
result = value ?? fallback
```

Returns `value` if it is not `none`, otherwise returns `fallback`. Does not trigger on `false` or `0` — only on `none`.

### Push Into (`:>`)

The `:>` operator (smart push) inserts a value into a list or map. The target is always a variable — the operator acts on the value *in place*.

**List append** — one argument:
```
nums = /[1, 2, 3]
(4) :> nums     // nums → [1, 2, 3, 4]
```

**List insert** — two arguments (index, value):
```
nums = /[1, 2, 3]
(0, 99) :> nums // nums → [99, 1, 2, 3]
```

**Map key-value set** — two arguments:
```
m = #{}
("name", "Kuro") :> m   // m → #{"name": "Kuro"}
```

Parentheses around the value(s) are required. `:>` checks the target type at runtime:
- List + 1 val → `append`
- List + 2 val → `insert` at index
- Map + 2 val → `set` key-value (key must be string)
- Anything else → runtime error

### Negation

```
y = -x
```

---

## 8. Strings

### Literals

```
greeting = "Hello, world"
empty    = ""
path     = "stdlib/math.bx"
```

Escape sequences: `\n` (newline), `\t` (tab), `\\` (backslash), `\"` (quote).

### Multi-line Strings

Write a string across several lines with triple double quotes `"""..."""`:

```
letx message: """Hello
World"""
write(message)
```

Real newlines and blank lines are preserved exactly as written. Escape
sequences work the same as in normal strings. At the end of a string, the last
three quotes of a run close it, so raw quote characters can end the content:
`"""a""""` equals `a"`. An unterminated `"""` reports a lexer error.

### Interpolated Strings

Embed expressions directly inside a string with `</" ... "/>`:

```
letx name: "Kuro"
letx age: 3
write(</"Hello {name}, you are {age} years old"/>)
```

Any expression can appear inside `{ }` — not just variable names:

```
write(</"Result: {x * 2 + 1}"/>)
write(</"Type: {type(val)}"/>)
```

### String Built-ins

All string operations are called via the `str` namespace:

```
str.len(s)              // length in characters (UTF-8 code points)
str.bytes(s)            // length in bytes (binary/network data)
str.upper(s)            // uppercase copy
str.lower(s)            // lowercase copy
str.char(s, i)          // single character (UTF-8 code point) at index i; negative counts from the end
str.split(s, delim)     // split by delimiter → list
str.join(lst, sep)      // join list with separator → string
str.trim(s)             // remove leading/trailing whitespace
str.replace(s, old, new)// replace all occurrences
str.starts_with(s, pre) // bool
str.ends_with(s, suf)   // bool
str.index(s, sub)       // character index of first occurrence, or -1
str.has(s, sub)         // bool — contains substring
str.from(val)           // convert any value to string
str.repeat(s, n)        // repeat string n times (results over 64 MB raise a runtime error)
str.fmt(tpl, args)      // fill {} / {N} placeholders from a list of values
str.sprintf(tpl, args)  // alias of str.fmt
```

`str.fmt(template, args)` is a builtin (no `resonate str` needed; the stdlib
`fmt`/`sprintf` functions wrap it). `{}` consumes the next positional argument,
`{N}` picks argument `N` (zero-based), `{{` and `}}` emit literal braces, and
any other brace sequence is copied literally. Values convert like `str.from`.
A missing argument raises a catchable
`str.fmt(): missing argument at index N (got M argument(s))`.

```
write(str.fmt("Hello, {}! You have {} new messages.", /["Kuro", 3]))
// Hello, Kuro! You have 3 new messages.
```

Strings are UTF-8. Character-based operations (`str.len`, `str.char`,
`str.index`, `s[i]`) count Unicode code points: `str.len("héllo")` is 5 and
`str.char("héllo", 1)` is `"é"`. For raw byte lengths (network/binary data) use
`str.bytes(s)`. Invalid UTF-8 bytes decode leniently as one character per byte.

### String Concatenation

```
full = "Hello" + " " + "world"
```

`+` between two strings concatenates them. Between a string and a number, convert first with `str.from()`.

---

## 9. Lists

Lists are ordered, mutable, and can hold values of any type including other lists.

### Creating Lists

```
nums   = /[1, 2, 3, 4, 5]
mixed  = /["hello", 42, true, none]
empty  = /[]
nested = /[/[1, 2], /[3, 4]]
```

The `/[` prefix distinguishes list literals from block `[` — it means "this is a list, not a block."

### Accessing Elements

```
first = nums[0]       // 1
last  = nums[4]       // 5
```

Indices start at 0. Out-of-range access raises a runtime error.

### List Built-ins

```
list.len(lst)           // number of items
list.push(lst, val)     // append val in-place
list.pop(lst)           // remove and return last item
list.first(lst)         // peek first item (no removal)
list.last(lst)          // peek last item (no removal)
list.sort(lst)          // sort in-place (numbers, then strings)
list.slice(lst, s, e)   // new list from index s to e (exclusive)
list.merge(a, b)        // new list combining a and b
list.at(lst, i)         // item at i, or none when out of range (negative i = from end)
list.type(lst)          // "empty", the shared item type ("int", "float", "str", ...), or "mixed"
list.typed(lst, t)      // error unless every item is type t; returns the list
```

`list.at` never raises on a bad index: out of range gives `none`. `list.type` reports `"empty"` for `[]`, the common `type()` name when every item has the same type, and `"mixed"` otherwise. `list.typed(lst, t)` raises a catchable error naming the first wrong item (`list.typed(): expected int, got str at index 1`); `t` is one of `any`, `empty`, `int`, `float`, `str`, `bool`, `none`, `list`, `map`, `func`, `mixed`, and an empty list passes every type. It checks at that call only — it does not lock the list. A type name containing a NUL byte is rejected.

`list.sort` sorts numerically for numbers, lexicographically for strings. Mixed-type lists sort numbers first. Only ints, floats and strings can be sorted: any other item type raises a catchable `list.sort(): only int/float/str supported` error and leaves the list unchanged. Ints compare exactly as 64-bit integers.

### Common Patterns

```
// Build a list from a loop
letx result: /[]
cycle each n in /[1, 2, 3, 4, 5]: [
    if n % 2 == 0: [
        list.push(result, n)
    ]
]
write(result)   // [2, 4]

// Indexed iteration (Stage 16)
cycle each i, val in result: [
    write(</"[{i}] = {val}"/>)
]
```

### `in` Operator

```
if "hello" in words: [ write("found") ]
```

Tests membership. Works on lists. Uses reference equality for non-primitive types.

---

## 10. Maps

Maps are ordered hash tables that associate string keys with any value.

### Creating Maps

```
config = #{"host": "localhost", "port": 8080, "debug": true}
empty  = #{}
```

Keys must be strings. Values can be any type.

### Accessing and Modifying

```
host = config["host"]          // read
config["port"] = 9000          // update existing key
config["timeout"] = 30         // add new key
```

### Map Built-ins

```
map.get(m, key)        // get value or none if missing
map.has(m, key)        // bool — key exists?
map.del(m, key)        // delete key in-place
map.keys(m)            // list of all keys (insertion order)
map.vals(m)            // list of all values (insertion order)
map.len(m)             // number of key-value pairs
map.merge(a, b)        // new map: all of a, then b (b wins on conflict)
```

`map.get` is the safe accessor — it returns `none` instead of erroring when a key is missing. Combine with `??` for a clean default:

```
timeout = map.get(config, "timeout") ?? 30
```

### Iterating Maps

```
cycle each key, val in config: [
    write(</"  {key}: {val}"/>)
]
```

Iteration order matches insertion order.

Adding or deleting keys during iteration raises a catchable runtime error:
`map modified during iteration`. Updating the value of an existing key does not
count as a structural change and is allowed.

### Maps as Dispatch Tables

Because functions are first-class values, maps can act as dispatch tables — a clean alternative to long `if/else` chains:

```
letx ops: #{
    "add": func(a, b) -> any: [ <~ a + b ],
    "sub": func(a, b) -> any: [ <~ a - b ],
    "mul": func(a, b) -> any: [ <~ a * b ]
}

letx fn: map.get(ops, "add")
write(fn(10, 5))   // 15
```

---

## 11. Control Flow

### If / Else

```
if x == 0: [
    write("zero")
] else: [
    write("nonzero")
]
```

Else-if is written by chaining:

```
if grade |> 90: [
    write("A")
] else: [
    if grade |> 80: [
        write("B")
    ] else: [
        write("C")
    ]
]
```

The condition can be any expression. `0`, `0.0`, `false`, `none`, `""`, `[]` (empty list), and `#{}` (empty map) are falsy. Everything else is truthy.

### Switch / Case

```
switch value: [
    case 1: [ write("one") ]
    case "a": [ write("letter a") ]
    else: [ write("other") ]
]
```

- The subject after `switch` is evaluated exactly once.
- Cases are tested top to bottom with normal `==` equality; first match wins.
- Different types never match and never raise a type-mismatch error (`case 1` against subject `"a"` just falls through), so cases can mix types.
- Duplicate case values are allowed; the first one wins.
- No fallthrough — only the matching case block runs.
- `else:` is optional and must be last.
- Empty switch or else-only switch is a parser error.
- Each case block gets its own scope; `return` works in a case.
- `break`/`continue` in a case inside a loop affect that loop.
- `match` is not reserved, so existing variables named `match` still work.

### Cycle While

```
letx i: 0
cycle while i <| 10: [
    write(i)
    i = i + 1
]
```

`cycle while` is the primary loop construct. The `cycle` keyword prefixes all loop forms — it signals "this block repeats."

### Cycle Each (List)

```
cycle each item in /[10, 20, 30]: [
    write(item)
]
```

With index:

```
cycle each i, item in /[10, 20, 30]: [
    write(</"[{i}] {item}"/>)
]
```

To keep a tight loop from hogging the CPU, put `@throttle` after `each`
(`cycle each @throttle item in list:`). It sleeps 1 ms per iteration and the
JIT declines throttled loops.

The JIT is strictly an optimisation: whatever it cannot compile natively runs on
the bytecode VM with identical results and identical error messages. `cycle each`
loops, `cycle N` loops, and function bodies that end in a `switch` or
`if`/`else` where every branch returns are compiled natively. Throttled loops,
string-returning arithmetic-heavy callees and functions with more than 31 locals
are declined. `--profile` lists declined sites and reasons.

### Cycle Each (Map)

```
cycle each key, val in mymap: [
    write(</"  {key} → {val}"/>)
]
```

### Break and Continue

```
cycle while true: [
    input = read("Enter: ")
    if input == "quit": [ break ]
    if str.len(input) == 0: [ continue ]
    write("You said:", input)
]
```

`break` exits the innermost loop immediately. `continue` skips to the next iteration.

---

## 12. Functions

### Definition

```
func add(a: int, b: int) -> int: [
    <~ a + b
]
```

Type annotations on parameters and return type are optional but recommended. They serve as documentation and improve error messages — BloomX does not enforce them at runtime in Phase 2.

### Calling

```
result = add(10, 20)
```

### Return

```
<~          // return none (early exit)
<~ value    // return a value
```

`<~` is the return arrow. A function that falls off the end returns `none` implicitly.

**Parameters receive a copy.** Mutating a list, map or string parameter inside a
function (`m["k"] = v`, `list.push(l, x)`) does not affect the caller's
original — pass state back through the return value. This is the anti-aliasing
value semantics: the only shared mutable state is a variable captured by a
closure.

### Anonymous Functions

```
letx double: func(x) -> any: [ <~ x * 2 ]
write(double(5))   // 10
```

Anonymous functions are values. They can be stored in variables, passed as arguments, and stored in maps.

### Functions as Arguments

```
func apply(lst: list, f: func) -> list: [
    result = /[]
    cycle each x in lst: [
        list.push(result, f(x))
    ]
    <~ result
]

squares = apply(/[1, 2, 3, 4], func(x) -> any: [ <~ x * x ])
write(squares)   // [1, 4, 9, 16]
```

### Recursion

```
func fib(n: int) -> int: [
    if n <= 1: [ <~ n ]
    <~ fib(n - 1) + fib(n - 2)
]

write(fib(10))   // 55
```

Calls nested deeper than 4096 frames raise a catchable `call stack overflow`
runtime error instead of crashing the interpreter; prefer iteration beyond that.

### Closures

A function value captures the environment where it was defined. Returned
functions keep their captured variables alive, and multiple closures over the
same scope share those variables by reference:

```
func make_counter(start: int) -> func: [
    letx n: start
    func inc() -> int: [
        n = n + 1
        <~ n
    ]
    <~ inc
]

letx c: make_counter(10)
write(c())     // 11
write(c())     // 12
```

Use `letx` when you want a new local binding that shadows a captured variable
without modifying it. A function's own name is declared in the enclosing scope
before its body is compiled, so recursion works. Mutual recursion needs a forward
declaration first (for example `letx is_odd: none` before defining `is_even` and
`is_odd`).

### Default Parameters

Trailing parameters can declare default values, evaluated at call time in the
function's scope (in order, so a default can reference earlier parameters):

```
func greet(name: str, prefix: str = "Hello") -> str: [
    <~ prefix + ", " + name
]

write(greet("Kuro"))          // Hello, Kuro
write(greet("Kuro", "Hi"))    // Hi, Kuro
```

Explicit `none` is a real argument and does not trigger the default. Requiring a
parameter after a defaulted one is a compile error.

---

## 13. Error Handling

### Try / Catch

```
try: [
    result = num.int("not_a_number")
] catch err: [
    write("Failed:", err)
]

write("program continues")
```

When an error occurs inside a `try` block, the error message is bound to the catch variable and execution continues from the `catch` block. The program does not crash.

`catch` captures the error as a string — the same message that would have been printed to stderr. Use it for logging, recovery, or user-facing error display.

`try`/`catch` also catches runtime memory errors. A single allocation request is
capped at 512 MB by default (override with the `BLOOMX_MAX_ALLOC_MB` environment
variable, 1–65536); this is a per-request ceiling, not a total-memory limit, so a
program can hold many allocations each under the cap. Failed allocations raise a
normal runtime error instead of terminating the interpreter — for example
`str.repeat("x", 999999999)` exceeds the fixed 64 MB `str.repeat` ceiling and can
be caught and handled without crashing the program.

### Nested Try

Try blocks can be nested. Each level catches only errors from its own block:

```
try: [
    try: [
        x = 1 / 0
    ] catch inner: [
        write("inner:", inner)
        // handle or re-raise by triggering another error
    ]
] catch outer: [
    write("outer:", outer)
]
```

### Assert

```
assert(x |> 0, "x must be positive")
assert(list.len(items) == 2, "expected exactly 2 items")
```

`assert` takes a condition and a message. If the condition is falsy, it raises a runtime error with that message. Use it to catch programming mistakes early.

Without a message:

```
assert(x != none)   // raises "assertion failed" if x is none
```

### Error Messages

### New in v1.0.1.0 — `:>` Operator Errors

The `:>` operator introduces new runtime errors:

```
error[E300] ':>' target variable 'mylist' not defined
  --> runtime:3:1

error[E300] ':'> operator not supported for this type
  --> runtime:5:1
      = hint: ':'> works with lists (append/insert) and maps (key-value set)

error[E300] map key must be a string for ':>'
error[E300] list insert index out of range
error[E300] ':>' operator requires 1 or 2 values
```

### Error Format

BloomX error output is modeled after Rust — it includes the error code, the source file, line and column, the offending source line, and a caret pointing at the problem. Runtime errors include contextual hints:

```
error[E200] undeclared variable 'x' (declare it first with 'letx x: ...')
  --> compiler:1:1
      |
    1 | write(x)
      | ^
      |
```

```
error[E300] undefined variable 'namme'
  --> runtime:12:5
      |
  12  |     write(namme)
      |           ^
      |
      = hint: check spelling, or define the variable before this line
```

---

## 14. Built-in Functions

These are always available without any `resonate` statement.

Namespaced built-ins (`num.*`, `str.*`, `list.*`, `map.*`, `io.*`, `sys.*`) are
checked at compile time: unknown names and wrong argument counts are compile
errors (for example `unknown builtin 'str.nope'`). Built-ins compile to direct
instructions and cannot be used as first-class function values.

### Output & Input

```
write(val)               // print value + newline
write(a, b, c)           // print multiple values separated by spaces
read(prompt)             // print prompt, read line from stdin → str
```

### Type & Inspection

```
type(val)                // → str: "int", "float", "str", etc.
probe name               // print [name : type] = value
probe *                  // dump entire scope to stdout
```

### Control

```
exit()                   // terminate immediately
exit(1)                  // terminate with exit code
swap(a, b)               // swap two variable values in-place
```

`swap` is a statement, not an expression:

```
letx a: 1
letx b: 2
swap(a, b)
write(a, b)   // 2 1
```

### Evaluation

```
eval(source)             // parse and run source in caller's scope → value
```

`eval` takes a source string and runs it in the caller's current scope, so
assignments and function definitions persist and caller-local variables are
visible:

```
letx x: 1
eval("x = 5")
write(x)                 // 5
write(eval("1 + 2"))     // 3
eval("letx y: 2")        // declares y in the caller's scope (persists after eval)
write(eval("y"))         // 2 — read via eval; direct write(y) needs y declared in this code
```

It returns the value of the last statement or expression; assignment-only code
returns `none`. Syntax, compile and runtime errors in the evaluated string are
catchable with `try`/`catch`. Nesting is capped at 256 levels (reported as
`E200`); a non-string argument raises a runtime error.

`eval` follows declare-before-use: names already declared in the caller's scope
can be read and assigned, `letx` inside the string declares in the caller's scope
and persists afterwards, and reading or assigning an undeclared name inside the
string is an `E200` compile error for that string, raised when `eval` runs and
catchable with `try`/`catch`.

### net.* (Linux/POSIX only)

Blocking TCP sockets with a framed packet layer (src/net.c). No TLS, UDP, HTTP or async.

    srv = net.bind("127.0.0.1", 0)   port = net.local_port(srv)   net.listen(srv, 4)
    cli = net.connect("127.0.0.1", port)            # or net.connect(host, port, 512) = FORCE
    acc = net.accept(srv)                          # does the CONNECT/CONNECT_OK handshake
    net.send(cli, "hi")   net.flush(cli)           net.recv(acc, 100)   # "" timeout, none EOF
    net.send_file(cli, path)   net.recv_file(acc, path)   # -> #{"name": str, "bytes": int}
    net.close(cli)                                 # auto-flushes a pending transfer, DISCONNECT, frees the handle

Also: `net.tcp()`, `net.bind(sock, host, port)`, `net.settimeout(sock, seconds)` (default 5; 0 = don't wait),
`net.setheartbeat(sock, seconds)` (0 = off), `net.chunk(sock)`, `net.negotiate(list_a, list_b)`.
Handles are opaque ints 1..256 (connection cap); any failure is a catchable runtime error.

Wire format (big-endian): `[type:1][tag:4][next_tag:4][length:4][payload]` (13-byte header).
Types (numeric codes never change): 1 CONNECT, 2 CONNECT_OK, 3 PING, 4 PONG, 5 DATA, 6 DATA_ACK,
7 FILE_START, 8 FILE_START_OK, 9 FILE_END, 10 FILE_END_OK, 11 DISCONNECT, 12 DISCONNECT_OK, 13 ERROR,
14 PACKAGE ('P'), 15 PACKAGE_LIST ('L'), 16 MISSING_LIST ('M'), 17 DONE, 18 TRANSFER_OK, 19 PKG_ACK.

Package ACK protocol (the normal `net.send()` / `net.flush()` path): `net.send()` splits data into
PACKAGE frames (payload `'P'[tid:4][pkg_id:4][data]`, each carrying at most chunk − 9 bytes) and queues
them without per-package ACKs. `net.flush()` closes the transfer with DONE (`[flags:1][tid:4][total:4]`)
plus PACKAGE_LIST parts (`'L'[tid:4][part:2][parts:2][total:4][count:2][id:4 × count]`, at most 16380 ids
per part). A transfer of zero or one package sets DONE flag bit 0 = SINGLE and sends no list. The receiver
stores packages by (tid, pkg_id), hands the contiguous prefix to `net.recv()` in order, ignores duplicates,
verifies against the list, and for anything absent sends one batched MISSING_LIST
(`'M'[tid:4][part:2][parts:2][count:2][id:4 × count]`, at most 16381 ids per part). Each package resent
after a MISSING_LIST is answered with PKG_ACK (`[tid:4][pkg_id:4]`); when everything is present the
receiver sends TRANSFER_OK (`[tid:4][total:4]`) and retires the transfer (a duplicate DONE is answered
from a tombstone). `net.flush()` answers MISSING_LIST from its retained copies and waits for TRANSFER_OK;
if that wait times out it re-sends DONE + the full list (after 3 retries the socket is force-closed with
TIMEOUT_FORCED_DISCONNECT). `net.flush()` is required after `net.send()` for a transfer to be confirmed and
retried on loss. `net.close()` now attempts this automatically as a fallback: if a transfer is still pending or
unconfirmed on the socket, close() runs one flush() cycle first (same bounded retry/timeout rules as a manual
flush() — it is not an infinite wait; the socket timeout and the 3-retry force-close still apply). If the
transfer cannot be confirmed, close() still frees the handle and raises a catchable error
(`net.close: auto-flush failed: ...`) instead of leaking the retained package memory. Header tags never gate
dispatch in package mode (no TAG_GAP): a missing tag
never causes later frames to be dropped — packages are identified only by (tid, pkg_id). Transfer ids start at 1 and increase by exactly 1 per completed
transfer. `net.flush()` with nothing queued returns immediately (zero-package transfer).
File transfers carry the body as PACKAGE frames, send FILE_START_OK immediately, and replace DONE with
FILE_END(byte_count) plus a PACKAGE_LIST; FILE_END_OK is the final confirmation.
Pending `net.send()` data that arrives while no file transfer is active is buffered in the receive queue (and
ACKed), not rejected, so a message sent just before `net.send_file()` stays readable with `net.recv()`.
`net.recv_file()` refuses to overtake unread buffered data: it raises
`net.recv_file: unread data pending; call net.recv() first` (no error frame; the connection stays usable).
A transfer whose packages were already consumed from the receive buffer is allowed to complete first.
Limits: 131072 packages, 64 MiB per transfer, 16380 ids per PACKAGE_LIST part, 16381 per MISSING_LIST part.

Chunk sizes: 512, 1024, 4096, 16384, 65536. 512 is the mandatory minimum; 65536 is a hard ceiling enforced
in C before any allocation (`packet length N exceeds hard ceiling 65536`). Normal CONNECT carries a list and
the SERVER picks the largest common size. FORCE (connect with a size) sends one size; the server accepts it
verbatim or replies ERROR SIZE_MISMATCH (no fallback). `net.connect` validates a forced size up front: a
size outside 512..65536 raises `forced chunk size N out of range (512..65536)`, and a size in range that is
not one of the standard sizes (512, 1024, 4096, 16384, 65536) raises `forced chunk size N is not a supported
standard size (512, 1024, 4096, 16384, 65536) (SIZE_MISMATCH)` before any handshake bytes are sent. ERROR codes: 1 SIZE_MISMATCH,
2 TIMEOUT_FORCED_DISCONNECT, 3 CAPACITY_MISMATCH, 4 TAG_GAP, 5 PROTOCOL, 6 UNKNOWN_TRANSFER,
7 UNKNOWN_PACKAGE, 8 LIST_INVALID, 9 TRANSFER_TOO_LARGE. After 3 unanswered resends the
socket is force-closed with TIMEOUT_FORCED_DISCONNECT. File cap 64 MiB; unread buffer 1 MiB.
Legacy mode: `net.test_legacy(sock, 1)` (test hook, set on both ends before the handshake) switches a
socket back to per-chunk DATA/DATA_ACK with sequence-tag checks, TAG_GAP and per-chunk resends — used only
by the raw-frame compatibility tests.
Test hooks: `net.test_drop`, `net.test_dup`, `net.test_fd`, `net.test_raw`, `net.test_legacy`.

### proc.* (Linux/POSIX only)

Run a program once, wait for it to exit, and collect its output (src/proc.c). "Run and wait" only —
no background jobs, no streaming, and no way to write to the child's stdin.

    r = proc.run("echo", ["hello", "world"])
    r["stdout"]      // "hello world\n"   (str)
    r["stderr"]      // ""                (str)
    r["exit_code"]   // 0                 (int)

`proc.run(program, args)` takes the program name and a list of string arguments — never a single
command-line string — and starts the program directly (posix_spawnp). No shell is involved: `|`, `;`,
`&`, `*`, `$HOME`, backticks and quotes in the arguments are passed to the program as ordinary
characters; nothing is expanded, split or globbed. A program with no arguments is
`proc.run("true", [])`. `program` is looked up in `PATH` unless it contains a `/`. If you actually
need shell features, run a shell explicitly — `proc.run("sh", ["-c", "echo $((6*7)) | tr 4 X"])` — and
quote carefully yourself; there is deliberately no convenience wrapper for that.

The result is a map with exactly three keys: `stdout` (str), `stderr` (str) and `exit_code` (int).
The child's stdin is `/dev/null`. stdout and stderr are captured in full while the child runs (both
pipes are drained together, so a child writing heavily to both streams cannot deadlock) and copied
into ordinary BloomX strings; the call returns only after the child has exited and been reaped. No OS
handle is ever exposed to BloomX code.

`exit_code` is the program's exit status. A non-zero exit is a normal result, not an error — check
`r["exit_code"]` yourself. A child killed by signal N reports `128 + N` (SIGTERM → 143, SIGKILL →
137). Failing to start the program (not found, not executable, a directory, ...) raises a catchable
runtime error such as `proc.run(): cannot run 'nosuch': No such file or directory`, and the
interpreter keeps running afterwards. Wrong argument types (`program` not a str, `args` not a list,
or a list element that is not a str) are catchable runtime errors too.

Limits: 65536 arguments, and 64 MiB of captured output per stream (exceeding it kills the child and
raises a catchable error). Program names and arguments must not contain NUL bytes: a BloomX string
can hold one (captured binary output), and instead of letting the C string truncate silently
(`"ls\0-junk"` would run `ls`) the call raises a catchable error (`proc.run(): program name
contains a NUL byte` / `proc.run(): argument N contains a NUL byte`). Captured output is raw bytes: NUL bytes and non-UTF-8 bytes are kept and
`str.bytes()` reports the true byte length, but BloomX's text operations see a string up to its first
NUL byte — redirect binary output to a file if you need to process it further.

What the child is guaranteed to get — and not get:

- **Arguments**: each list item is one argv element, byte for byte. Shell metacharacters (`;`, `|`,
  `&&`, `$()`, backticks, globs, quotes), newlines, `%s`/`%n`, ANSI escapes and unicode are ordinary
  characters; nothing is ever interpreted.
- **Environment and working directory**: inherited unchanged. A program name without `/` is looked up
  through `PATH` from that environment; a name with `/` is run as given (relative to the working
  directory). There is no shell, so no tilde/glob/variable expansion.
- **Descriptors**: stdin is `/dev/null`, stdout and stderr are the capture pipes, and every other
  descriptor above 2 is closed before exec — an open `io.append_file` handle, a `net.*` socket or a
  descriptor the interpreter itself inherited never reach the child.
- **Signals**: an empty signal mask, and `SIGPIPE`, `SIGXFZ` and `SIGXFSZ` are reset to their default
  actions even when the interpreter runs with them ignored. Other inherited *ignored* signals stay
  ignored, as with any `exec`.
- **Errors are single-line**: a program name containing control bytes or non-ASCII is shown with
  `\xNN` escapes in error messages, so `proc.run("bad\nname", [])` reports
  `proc.run(): cannot run 'bad\x0aname': No such file or directory` on one line.

`proc.run` is a built-in and is always available; `stdlib/proc.bx` (`resonate proc`) only adds small
convenience wrappers.

### JSON

```text
json.parse(text)            // parse one JSON document → value
json.parse(text, true)      // strict mode: duplicate keys raise an error
json.stringify(value)       // serialize → compact JSON string
```

JSON support is built in (portable scalar C99 parser/stringifier in
`src/json.c`; `src/json_backend.h` defines the backend interface for a possible
future SIMD backend). Both functions are always available; `resonate json`
additionally provides the thin wrappers listed under `stdlib/json.bx`.

```text
doc = json.parse(" {\"a\":[1,true,null],\"b\":2.5} ")
write(doc["a"][1])                 // true
write(json.stringify(doc))         // {"a":[1,true,null],"b":2.5}
```

**Mapping:** object → map, array → list, string → str, number → int when it is
integer-looking and fits in `int` (otherwise float), `true`/`false` → bool,
`null` → `none`. `json.stringify(2.0)` writes `2.0`; floats use round-trip
precision; non-finite floats and functions/internal values are rejected with a
catchable runtime error. Map insertion order is preserved.

**Validation:** the input must contain exactly one JSON value with only
whitespace around it. The number grammar is strict (no `NaN`, `Infinity`,
leading zeros, or incomplete fractions/exponents). Strings decode the standard
escapes (`\"`, `\\`, `\/`, `\b`, `\f`, `\n`, `\r`, `\t`, `\uXXXX` including
surrogate pairs → UTF-8) and reject raw control characters, bad escapes, and
lone surrogates. `\u0000` is rejected because BloomX strings are
NUL-terminated. Nesting is capped at 256 levels. Every failure (including
non-string input to `json.parse`, a non-bool strict flag, and the depth limit)
is a normal catchable runtime error, so `try`/`catch` works. The full list of
conditions and results:

| Condition | Result |
|---|---|
| Wrong argument type (non-string text, non-bool strict) | catchable error |
| Wrong number of arguments | compile-time error |
| Empty input, trailing data, bad grammar (`{bad`, `01`, `+1`, `1.`, `NaN`, `Infinity`, trailing comma, …) | catchable error |
| Bad string escape, raw control character (< 0x20), lone/misplaced surrogate | catchable error |
| `\u0000` | catchable error (BloomX strings are NUL-terminated) |
| Number too large (`1e309`, non-finite) | catchable error |
| Integer outside 64-bit range (`2^63`, `-2^63-1`) | parsed as `float` (not an error, in JSON text; a BloomX source literal that large is a parse error) |
| Nesting deeper than 256 levels | catchable error |
| Input or output larger than 64 MB | catchable error |
| `json.stringify` of a function/internal value or a non-finite float | catchable error |
| Duplicate key, permissive mode | warning on stderr, tagged key, parsing continues |
| Duplicate key, `strict = true` | catchable error, no warning |

After a caught error the interpreter can keep parsing/stringifying. Non-UTF-8
bytes inside a quoted string are passed through unchanged (not validated).

**Duplicate object keys — BloomX extension.** The default parser is permissive
and keeps every occurrence instead of overwriting:

- First occurrence: stored under the original key.
- Repeated occurrences: stored under `~bx_json_dup_<n>_<key>` (`n` = 2, 3, …),
  so all values remain separately addressable
  (`doc["~bx_json_dup_2_name"]`).
- A warning is printed to stderr (`warning: duplicate key 'name' in object,
  stored separately as '~bx_json_dup_2_name'`); parsing continues — it is not
  an error and needs no `try`/`catch`.
- The `~bx_json_` prefix is reserved. Real keys that start with it are stored
  as `~bx_json_esc_<key>` to avoid collisions with tags.
- `json.stringify` reverses the tagging and emits literal duplicate keys in
  insertion order, so `{"k":1,"k":2}` round-trips unchanged.
- `json.parse(text, true)` is the opt-in strict mode: any duplicate key raises
  a catchable runtime error, with no tagging and no warning. `strict` is the
  optional second positional argument (BloomX has no named call arguments).

Code that reads parsed maps directly (not via `json.stringify`) must know
about the `~bx_json_dup_` and `~bx_json_esc_` keys.

```text
doc = json.parse("{\"k\":1,\"k\":2}")
write(doc["k"])                       // 1
write(doc["~bx_json_dup_2_k"])        // 2
write(json.stringify(doc))            // {"k":1,"k":2}
try: [ json.parse("{\"k\":1,\"k\":2}", true) ] catch e: [ write(e) ]
```

### Help

```
help()           // show overview
help("list")     // list built-ins reference
help("map")      // map built-ins reference
help("str")      // string built-ins reference
help("num")      // numeric built-ins reference
help("io")       // file I/O reference
help("sys")      // system built-ins reference
help("net")      // TCP sockets, Package ACK, file transfer, test hooks
help("syntax")   // language syntax cheatsheet
```

---

## 15. Standard Library

Standard library files are loaded with `resonate`. They extend the language with commonly needed functions implemented in BloomX itself — no magic, just code you could write yourself.

> Note: the function snippets below omit the `resonate` line and assume
> variables were declared with `letx`. Load the module first (e.g.
> `resonate math`).

---

### `stdlib/math.bx`

```
resonate "stdlib/math.bx"
```

**Constants**

```
PI          // 3.14159265358979
```

**Functions**

```
degrees(r)              // radians to degrees
clamp(x, lo, hi)        // clamp x within [lo, hi]
min(a, b)               // smaller of two values
max(a, b)               // larger of two values
sq(x)                   // x²
cube(x)                 // x³
sign(x)                 // -1, 0, or 1
gcd(a, b)               // greatest common divisor
lcm(a, b)               // least common multiple
factorial(n)            // n!
sigmoid(x)              // 1 / (1 + e^-x)
relu(x)                 // max(0, x)
tanh_fn(x)              // hyperbolic tangent
leaky_relu(x, alpha)    // x if x > 0, else alpha*x
softmax(lst)            // list → list of probabilities summing to 1
dot(a, b)               // dot product of two equal-length lists
```

**Built-in num.* (always available, no resonate needed)**

```
num.abs(x)              // absolute value
num.sqrt(x)             // square root
num.pow(base, exp)      // exponentiation
num.floor(x)            // round down
num.ceil(x)             // round up
num.round(x)            // round to nearest int
num.rand()              // random float 0.0–1.0
num.int(x)              // convert to int ("42" → 42; invalid strings raise a runtime error)
num.float(x)            // convert to float ("3.14" → 3.14; invalid strings raise a runtime error)
num.log(x)              // natural log
num.exp(x)              // e^x
num.sigmoid(x)          // sigmoid
num.tanh(x)             // tanh
num.relu(x)             // relu
```

---

### `stdlib/list.bx`

```
resonate "stdlib/list.bx"    // optional: these helpers load on first use
```

> The 14 helpers below load lazily: `stdlib/list.bx` is loaded the first time a
> script, module, REPL session or `-e` expression actually reads one of these
> names, so they work without any `resonate list` line and programs that never
> use them pay no extra startup cost. Existing `resonate list` statements are
> still accepted and are no-ops for names loaded with the same definition. A
> user definition of one of these names shadows the helper.

```
sum(lst)                // sum all numeric items
reverse(lst)            // new reversed list
range(start, stop)      // list of ints from start to stop (exclusive)
has_deep(lst, val)      // value-equality membership check
map(lst, f)             // apply f to every item → new list
filter(lst, f)          // keep items where f(item) is true → new list
reduce(lst, f, init)    // fold list into single value
any(lst, f)             // true if f(item) is true for at least one
all(lst, f)             // true if f(item) is true for all
min_val(lst)            // smallest value in list
max_val(lst)            // largest value in list
zip(a, b)               // list of [a[i], b[i]] pairs
flatten(lst)            // flatten one level of nested lists
walk(lst, f)            // call f(cur, next, i) for each item; next is none on the last item
```

`walk(lst, f)` requires a list and a function (`walk() requires a list`, `walk() requires a function`). `f`'s argument count is checked when it is first called, so walking an empty list never reports a wrong-arity callback. It is the "what comes after what" loop:

```
walk(/["1", "+", "1", "+"], func(cur, nxt, i): [
    if nxt == none and cur == "+": [ write("syntax error: operator at end") ]
])
```

`map`, `filter`, and `reduce` are the foundation of functional-style list processing in BloomX:

```
letx nums: /[1, 2, 3, 4, 5, 6]
letx evens: filter(nums, func(x) -> any: [ <~ x % 2 == 0 ])
letx doubled: map(evens, func(x) -> any: [ <~ x * 2 ])
letx total: reduce(doubled, func(a, b) -> any: [ <~ a + b ], 0)
write(total)   // 24
```

---

### `stdlib/str.bx`

```
resonate "stdlib/str.bx"
```

```
pad_left(s, n, ch)      // pad string to length n from the left
pad_right(s, n, ch)     // pad string to length n from the right
is_digit(s)             // true if s is a single digit character
is_alpha(s)             // true if s is a single letter
count(s, sub)           // count occurrences of substring
parse_int(s)            // safe int parse → int or none
parse_float(s)          // safe float parse → float or none
chr(code)               // Unicode code point → single-character string, or none
ord(s)                  // Unicode code point of the first character, or none
fmt(template, args)     // fill {} / {N} placeholders from a list (wraps str.fmt)
sprintf(template, args) // alias of fmt
```

`chr` and `ord` convert between code points and characters (`chr(65)` is
`"A"`, `ord("é")` is 233). Invalid code points (negative, above `0x10FFFF`,
surrogate range, NUL) and `ord("")` return `none`. `ord` returns the code point
of the first character only.

`parse_int` and `parse_float` are the safe alternative to `num.int()`/`num.float()` — they return `none` instead of raising a runtime error on bad input:

```
val = parse_int(user_input) ?? 0
```

---

### `stdlib/time.bx`

```
resonate "stdlib/time.bx"
```

```
now()                   // current monotonic timestamp in ms → int
elapsed(start)          // ms since a timestamp → int
bench(f)                // call f(), return duration in ms → int
fmt(ms)                 // human-readable duration → str ("42ms", "1.3s")
sleep(ms)               // pause execution for N milliseconds
```

Typical usage:

```
resonate "stdlib/time.bx"

t = now()

// ... do work ...

write(fmt(elapsed(t)))   // "312ms"
```

Benchmarking:

```
resonate time
letx ms: bench(func() -> any: [
    i = 0
    cycle while i <| 1000000: [ i = i + 1 ]
])
write(</"Loop: {fmt(ms)}"/>)
```

---

### `stdlib/io.bx`

```
resonate "stdlib/io.bx"
```

```
read_lines(path)        // read file → list of lines
read_int(prompt)        // prompt + read → int
read_float(prompt)      // prompt + read → float
clear_screen()          // ANSI clear terminal
```

**Built-in io.* (always available)**

```
io.read_file(path)      // read entire file → str
io.write_file(path, s)  // write string to file (overwrites)
io.append_file(path, s) // append string to file (cached handle per path; flushed before read/write/delete of the same path and at exit)
io.exists(path)         // bool — file/dir exists
io.delete_file(path)    // delete file → bool (true = success)
io.time()               // wall clock time as float (Unix epoch seconds)
```

---

### `stdlib/os.bx`

```
resonate "stdlib/os.bx"
```

Path manipulation and environment utilities:

```
join(a, b)              // join two path segments with /
basename(path)          // last component of path
dirname(path)           // path without final component
exists(path)            // wraps io.exists
args()                  // wraps sys.args()
```

---

### `stdlib/json.bx`

```text
resonate json
```

Thin wrappers over the built-in JSON engine (`json.parse` / `json.stringify`
are always available, even without `resonate`):

```text
json_parse(text)            // json.parse(text)
json_parse_strict(text)     // json.parse(text, true) — duplicates raise an error
json_stringify(value)       // json.stringify(value)
json_roundtrip(value)       // json.parse(json.stringify(value))
```

See "JSON" in section 14 for value mapping, duplicate-key tagging
(`~bx_json_dup_<n>_<key>`), strict mode, and catchable error behavior.

---

### `stdlib/proc.bx`

```text
resonate proc
```

Thin wrappers over the built-in `proc.run` (always available, even without `resonate`):

```text
proc_run(program, args)     // proc.run(program, args)
proc_ok(result)             // result["exit_code"] == 0
proc_signal(result)         // signal number that killed the child (0 if it exited normally)
proc_output(result)         // result["stdout"]; a non-zero exit_code raises a catchable error
proc_check(result, label)   // result if exit_code == 0, else raises "<label> failed (exit code N): <stderr>"
proc_lines(result)          // stdout split into a list of lines (one trailing newline dropped)
```

Example:

```
resonate proc
letx r: proc_check(proc_run("git", /["status", "--short"]), "git status")
letx changed: proc_lines(r)
write(str.fmt("{} changed file(s)", /[list.len(changed)]))
```

See "proc.*" in section 14 for the safety rules (never a shell, run-and-wait only) and limits.

---

### `stdlib/sigil.bx`

Pure-BloomX cryptography experiment: SHA-256, HMAC-SHA256, HKDF-SHA256,
HChaCha20, ChaCha20, Poly1305, ChaCha20-Poly1305 and XChaCha20-Poly1305,
all implemented in BloomX and operating on byte lists (`list` of ints 0..255).

> **Status: educational / experimental.** BloomX has no bitwise operators, so
> this module implements them through a 65,536-entry XOR table and arithmetic
> helpers. It is **not constant-time, not audited, and must not protect real
> secrets** — use a vetted native crypto library for that. The XOR table costs
> roughly 0.05 s and ~1 MiB at import.

```text
resonate sigil          // installed on the stdlib path
resonate "sigil.bx"     // from a checkout with BLOOMX_STDLIB=bloomx/stdlib
```

```text
sigil_sha256(msg)                              // → 32-byte list
sigil_hmac_sha256(key, msg)                    // → 32-byte list
sigil_hkdf_sha256(salt, ikm, info, length)     // → list (length 0..8160) or none
sigil_hchacha20(key, nonce16)                  // key 32 B, nonce 16 B → 32-byte list or none
sigil_chacha20_block(key, counter, nonce12)    // → 64-byte list or none
sigil_chacha20_xor(key, counter, nonce12, data)// → list or none
sigil_poly1305(key, msg)                       // key 32 B → 16-byte tag list or none
sigil_poly1305_verify(key, msg, tag)           // → bool
sigil_chacha20_poly1305_seal(key, nonce12, aad, pt)
sigil_chacha20_poly1305_open(key, nonce12, aad, ct, tag)
sigil_xchacha20_poly1305_seal(key, nonce24, aad, pt)
sigil_xchacha20_poly1305_open(key, nonce24, aad, ct, tag)
sigil_hex(bytes)                               // → lowercase hex str
sigil_unhex(text)                              // hex str (either case) → list or none
sigil_text_bytes(text)                         // UTF-8 string → byte list or none
```

`seal` returns a map `#{"ciphertext": [...], "tag": [...]}`. `open` returns
the plaintext byte list, or `none` for a wrong key/nonce/AAD, tampered or
truncated ciphertext, or wrong tag/length; it verifies the tag before
decrypting. Public key/nonce/tag length checks return `none` on mismatch.
`sigil_chacha20_xor` accepts counters `0..4294967295` and refuses to wrap the
32-bit block counter. `sigil_sha256` and `sigil_hmac_sha256` return `/[]` if
given a non-byte list.

```bloomx
resonate "sigil.bx"

letx key: sigil_unhex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f")
letx nonce: sigil_unhex("000102030405060708090a0b0c0d0e0f1011121314151617")
letx msg: sigil_text_bytes("attack at dawn")
letx sealed: sigil_xchacha20_poly1305_seal(key, nonce, /[], msg)

write(sigil_hex(sealed["ciphertext"]))
letx opened: sigil_xchacha20_poly1305_open(
    key, nonce, /[], sealed["ciphertext"], sealed["tag"])
write(opened == msg)   // true
```

Tests live in `examples/03-stdlib/test_sigil.bx` and use FIPS 180-4 SHA-256
examples, RFC 4231 HMAC-SHA256, RFC 5869 HKDF-SHA256, RFC 8439 ChaCha20 /
Poly1305 / AEAD vectors, and draft-irtf-cfrg-xchacha-03 HChaCha20 and A.1
vectors, plus tamper, truncation, wrong-key and round-trip checks:

```sh
BLOOMX_STDLIB=bloomx/stdlib bloomx --no-cache bloomx/examples/03-stdlib/test_sigil.bx
```

---

### `sys.*` Built-ins (always available)

```
sys.mem_free()          // free RAM in MB → int
sys.sleep(ms)           // sleep for N milliseconds
sys.cpu_count()         // number of logical CPU cores → int
sys.time_ms()           // monotonic time in milliseconds → int
sys.args()              // command-line arguments → list of str
```

`sys.args()` returns the arguments passed after the script name:

```bash
./bloomx script.bx foo bar
```

```
letx args: sys.args()
write(args[0])   // "foo"
write(args[1])   // "bar"
```

---

## 16. Modules

### Full Resonate

`resonate` loads and executes a BloomX file, making all its functions and variables available in the current scope:

```
resonate "stdlib/math.bx"
resonate "stdlib/time.bx"
resonate "mylib/utils.bx"
```

Resonate is resolved at runtime. The file is compiled and executed once per canonical path; subsequent `resonate` calls to the same file (including via different relative spellings) are no-ops.

**Name collisions.** Plain `resonate` merges a module's exported names into the current scope. If a name is already defined there with a *different* value, the second `resonate` fails with a catchable `resonate conflict` error naming the symbol and writes nothing from that module (no partial merge). For example `resonate io` then `resonate time` stops at `sleep`, because `io.sleep(seconds)` and `time.sleep(ms)` differ. Re-resonating the same module is a no-op. To use modules that share a name, use the namespaced form (`resonate "stdlib/io.bx" as io_mod`, then `io_mod.sleep(0.02)`) or the selective form (`resonate sleep from "stdlib/io.bx"`).

**Declare-before-use exception.** A plain `resonate` (no `as`, no `from`) merges the module's names into scope only at runtime, and the compiler cannot know what a module exports. A plain `resonate` therefore leaves its scope *open* for the rest of the unit: unresolved names are still allowed there and are looked up by name at runtime. A misspelled name after a plain `resonate` is reported only when that line runs, as a runtime `error[E300] undefined variable` — the one case where declare-before-use is not enforced at compile time. The namespaced form (`resonate ... as name`) and the selective form (`resonate a, b from ...`) declare their names at compile time, so the normal check applies after them.

### Namespaced Resonate

`resonate "path" as name` binds a snapshot map of the module's globals under `name`. Access values with `name.field` and call functions with `name.fn(...)`; `name["field"]` also works:

```
resonate "stdlib/math.bx" as math
write(math.sq(5))      // 25
write(math.PI)         // 3.14159265358979
```

### Selective Resonate

When you only need specific names from a file, selective resonate loads only those names — nothing else from the file enters scope. On weak hardware, this directly reduces memory usage and env lookup time.

```
resonate softmax, dot from "stdlib/math.bx"
resonate now, fmt from "stdlib/time.bx"
```

Functions imported this way keep access to their module's globals through their captured closure. Variables and constants from the module can also be imported selectively (their values are copied into the importing scope). Requesting a symbol that does not exist raises an error.

### Compiled-Program Cache

Imported modules also use the compiled-program cache described in the Quick
Start section: each module file has its own `.bxc` entry keyed by its canonical
path and source bytes. Editing one module invalidates only that module's
entry; unchanged scripts and modules still hit.

### Cycles and Failed Imports

If a module imports itself directly or indirectly, the loader raises a catchable `cyclic import detected` error instead of recursing. A module that fails while loading (for example due to a missing dependency) is removed from the cache, so a later `resonate` attempt runs it again rather than reusing a broken entry.

### Module Files

Any `.bx` file can act as a module. The convention is to put reusable code in a `lib/` or `stdlib/` directory:

```
// lib/config.bx
default_host = "localhost"
default_port = 8080

func make_config(host: str, port: int) -> map: [
    <~ #{"host": host, "port": port}
]
```

```
// main.bx
resonate make_config from "lib/config.bx"
cfg = make_config("0.0.0.0", 9000)
```

---

## Runtime Limits

| Limit | Value | Behaviour when exceeded |
|---|---|---|
| Call depth | 4096 nested calls | catchable runtime error `call stack overflow` |
| Source integer literal | signed 64-bit (`-2^63` .. `2^63-1`) | parse error (E100) |
| Single allocation request (`malloc`/`calloc`/`realloc`) | 512 MB by default | catchable runtime error `memory request too large ... (limit is N MB)` |
| `str.repeat` result | 64 MB (fixed) | catchable runtime error |
| `json.parse` / `json.stringify` input or output | 64 MB | catchable runtime error |
| Constants per function chunk | 65536 entries (16-bit index) | compile error (E200) |
| Names per function chunk | 256 entries (8-bit index) | compile error (E200) |

**Constants** are deduplicated per function chunk: equal literals (ints,
floats, bools, `none`, strings by value, functions by identity) share one pool
entry, so the limit counts distinct literals, not occurrences. The first 256
pool entries use a 1-byte index (`OP_CONST`); entries 256 and above use a
2-byte index (`OP_CONST16`), so a single function can hold up to 65536
distinct literals (the same ceiling applies to function definitions in one
chunk via `OP_CLOSURE16`). Code that defines more than 256 *names* in one
chunk (variables, functions, parameters) hits the separate 256-name limit.

The 512 MB ceiling is **per allocation request, not a total-memory limit**: it
caps how large a single `malloc`/`calloc`/`realloc` call may be, so a program
can still hold many allocations each under the cap and use more than 512 MB in
total. It is a guard against runaway single allocations, not a memory budget.

The default can be changed with the `BLOOMX_MAX_ALLOC_MB` environment
variable, an integer from 1 to 65536 (for example `BLOOMX_MAX_ALLOC_MB=2048
./bloomx script.bx` for 2 GB). Unset, malformed or out-of-range values keep the
512 MB default. `str.repeat` has its own fixed 64 MB result ceiling that does
not change with `BLOOMX_MAX_ALLOC_MB` (a lower general limit still applies to
the actual allocation).

---

## 17. REPL

Start the REPL by running `./bloomx` with no arguments:

```
$ ./bloomx
BloomX v1.5.1.0 — type 'help()' or 'exit()'
>>
```

The REPL maintains state across inputs. Variables, functions, and resonated modules persist across prompts. Input follows declare-before-use: declare a name with `letx` before assigning to it.

```
>> letx x: 10
>> func double(n) -> any: [ <~ n * 2 ]
>> write(double(x))
20
>> 
```

Multi-line input is supported by ending a line with `[`:

```
>> func greet(name) -> any: [
..     write("Hello", name)
.. ]
>> greet("Kuro")
Hello Kuro
```

Runtime errors in the REPL recover gracefully — the error is displayed and the prompt returns. The environment is preserved:

```
>> letx x: 42
>> x = x / 0
error[E300] division by zero
  --> runtime:1:5
>> write(x)    // x still holds 42
42
```

Use `exit()` or Ctrl+D on an empty line to quit (Ctrl+C cancels the current line instead).

### History and line editing

When stdin and stdout are both a terminal, the REPL remembers commands across
sessions. History is saved on exit to `~/.bloomx_history` (override with the
`BLOOMX_HISTORY_FILE` environment variable). Up to 500 lines are kept, each up
to 4096 bytes; blank lines and consecutive duplicates are skipped, and an older
duplicate moves to the newest position. The file is written atomically via a
temporary file and rename. Piped or redirected stdin keeps the plain line
reader and never reads or writes the history file.

| Key | Action |
|---|---|
| Up / Down | older / newer history entry (Down past the newest restores the draft) |
| Left / Right | move cursor one character (UTF-8 aware) |
| Home / End, Ctrl+A / Ctrl+E | start / end of line |
| Backspace / Delete | delete character before / at cursor (Ctrl+D does the same on a non-empty line) |
| Ctrl+K / Ctrl+U | kill to end / to start of line |
| Ctrl+L | clear screen and redraw the line |
| Ctrl+C | cancel the current line (`^C`), keep the session |
| Ctrl+D on an empty line | exit the REPL |

History is stored by Bloom-X's own structure — a fixed slot pool, a FIFO order
ring for arrow navigation, and an FNV-1a open-addressing hash index with
backward-shift deletion so duplicate removal stays O(1) on average — with no
readline dependency.

---

## 18. Performance Guide

BloomX is designed for weak hardware. Here is how to get the most out of it.

### Use `letx` for Hot Loops

`letx` guarantees a local binding — the compiler can optimize access since it never walks the scope chain. Use it inside tight loops instead of plain assignment:

```
cycle while i <| 1000000: [
    letx acc: 0       // local to this iteration
    // ... work with acc ...
]
```

### Use Selective Resonate

Loading all of `math.bx` when you only need `dot` wastes env space and adds names to every subsequent scope lookup.

```
// Don't
resonate "stdlib/math.bx"

// Do
resonate dot, softmax from "stdlib/math.bx"
```

### Minimize Allocations in Hot Loops

Avoid creating new lists or maps inside tight loops — each allocation is a `malloc`. Pre-allocate outside the loop and reuse:

```
// Slower
cycle while running: [
    buf = /[]
    // fill and process buf
]

// Faster
buf = /[]
cycle while running: [
    // clear and reuse buf
    cycle while list.len(buf) |> 0: [ list.pop(buf) ]
    // fill and process buf
]
```

### Use `throttle` for Background Work

If a BloomX script runs heavy computation alongside other processes, add `sys.sleep(0)` (a 0ms sleep) in the loop body to yield the CPU periodically. On constrained hardware this keeps the system responsive.

### Profile with `bench`

```
resonate bench, fmt from "stdlib/time.bx"

letx ms: bench(func() -> any: [
    // your hot section
])
write(</"Hot section: {fmt(ms)}"/>)
```

### Prefer Built-ins Over Stdlib

Built-in functions (everything in `num.*`, `list.*`, `str.*`, `io.*`, `sys.*`, `map.*`) are compiled to single opcodes and execute without function call overhead. Stdlib functions (defined in `.bx` files) go through the full function call mechanism. For tight loops, prefer builtins.

### Check Available Memory

On constrained hardware, check headroom before large allocations:

```
letx mb: sys.mem_free()
if mb <| 10: [
    write("Warning: low memory")
    exit(1)
]
```

---

## 19. VM Internals

This section is for contributors and the curious.

### Bytecode

BloomX compiles directly to a flat byte array. Each instruction is one byte (the opcode), optionally followed by one or two argument bytes. The full instruction set is defined in `vm.h`.

Representative opcodes:

| Opcode        | Args       | Effect                                       |
|---------------|------------|----------------------------------------------|
| `OP_CONST`    | `u8: idx`  | Push constant pool entry                     |
| `OP_GET`      | `u8: idx`  | Push variable value (walks scope chain)      |
| `OP_SET`      | `u8: idx`  | Pop and write to nearest scope that has name |
| `OP_DEFINE`   | `u8: idx`  | Pop and define in current scope              |
| `OP_ADD`      | —          | Pop two, push sum                            |
| `OP_CALL`     | `u8: argc` | Pop argc args + func, push return value      |
| `OP_JMP`      | `u16: off` | Unconditional forward jump                   |
| `OP_LOOP`     | `u16: off` | Unconditional backward jump                  |
| `OP_JMP_FALSE`| `u16: off` | Pop, jump if falsy                           |
| `OP_TRY`      | `u16: off` | Push try frame, set catch ip                 |
| `OP_IMPORT`   | `u8: idx`  | Load and exec module file                    |
| `OP_PUSH_INTO`| —          | Pop 1 or 2 vals, push into list or map       |
| `OP_LETX`     | `u8: idx`  | Define new local in current scope only        |
| `OP_GET_SLOT` | `d: u8, o: u8, idx: u8` | Fast local read: scope depth, creation ordinal, name index |
| `OP_SET_SLOT` | `d: u8, o: u8, idx: u8` | Fast local write: same operands                  |

### The Scope Chain

Every function call and every `[ ]` block creates a new `Env`. Each `Env` is an open-addressing hash table (FNV-1a, power-of-2 capacity, 75% load factor, tombstone delete). Variable lookup probes the current table, then walks parent pointers until found or the chain ends.

This means:

- Reading a global from inside a deeply nested function is slightly slower than reading a local
- Deeply nested loops with many variables in scope are fast because the innermost scope's table stays small
- `probe *` shows the full chain, parent by parent

Because the compiler now knows every declaration, a reference to a variable in the
same function body compiles to `OP_GET_SLOT`/`OP_SET_SLOT` carrying `(scope depth,
creation ordinal, name index)` and skips the hash lookup. The runtime validates the
slot on every access (scope depth, ordinal still holds that name) and falls back to
a name lookup if the live environment does not match — for example after a plain
`resonate` merged names in, or for closures, `eval` and REPL units, which use the
name path. `env.c`'s hash table remains authoritative. Build with
`-DBLOOMX_SLOT_FASTPATH=0` to compile the slot path out (declare-before-use checks
remain in force); `make test-slot-diff` runs the differential check between the two.

### Value Representation

`BloomValue` is a tagged union:

```c
typedef struct {
    ValueType type;      // VAL_INT, VAL_FLOAT, VAL_STR, ...
    union {
        long        i;   // VAL_INT
        double      f;   // VAL_FLOAT
        char       *s;   // VAL_STR (heap-allocated)
        BloomList  *lst; // VAL_LIST
        BloomMap   *map; // VAL_MAP
        BloomFunc  *fn;  // VAL_FUNC
    };
} BloomValue;
```

Lists use a flat `BloomValue *items` array — all values are stored inline, adjacent in memory. This gives the CPU cache a straight shot through the data during iteration, which matters for the AI math workloads.

Maps store keys and values in parallel flat arrays with a separate `uint8_t *states` array marking each slot as `EMPTY`, `LIVE`, or `DEAD` (tombstone). A separate `order[]` index array preserves insertion order for deterministic iteration.

### Error Recovery

All errors funnel through `error_runtime()` in `error.c`. Before jumping, the function saves the error message to `g_bx_last_error`. It then checks `g_bx_try_depth` — if positive, it jumps to the innermost try frame's `jmp_buf`. Otherwise it jumps to the top-level `setjmp` in `main.c`, which in file mode calls `exit(1)` and in REPL mode resets the prompt.

This means try/catch adds zero overhead to the happy path — there is no stack unwinding, no object construction. It is a plain C `setjmp`/`longjmp` with a small bookkeeping struct.

### String Interning (v1.0.1.0)

String literals in the compiled bytecode are interned — every unique string constant is stored exactly once in an intern table. This saves memory and enables pointer-equality checks. The intern table lives in `value.c` and is a dynamic array of `char*` entries. Cleanup at shutdown frees non-interned strings; interned strings are immortal.

### Computed Goto Dispatch (v1.0.1.0)

The VM uses GCC's computed goto extension for threaded code dispatch — each opcode is a label in a `dispatch_table[]` array, and the main loop dispatches via `goto *dispatch_table[op]`. This eliminates the conventional `switch`/`while` overhead, yielding ~8% faster execution across most workloads.

### Constant Folding

The compiler folds arithmetic on literal values at compile time. `2 * 1024` emits a single `OP_CONST 2048` rather than two pushes and a multiply. This is done in `compile_node` for `NODE_BINOP` when both children are `NODE_INT_LIT` or `NODE_FLOAT_LIT`. String concatenation on two string literals is also folded.

### Debugging the VM

Pass `-d` (or `--debug`) to dump the bytecode disassembly to stderr before execution, then run normally. The disassembler in `vm.c` prints each chunk (the top level followed by every nested function chunk, named `script.bx :: func`), one instruction per line with its byte offset, source line, opcode name and decoded operands: constants are shown with their values (`K[1] 20`), names with the variable name (`n[0] fib`), and jump operands with their target address (`off=9 ; -> 0017`). `--debug` also works with `-e` (the chunk is labelled `<eval>`).

`--profile` (and `--check`, which parses and compiles without running) are described in the CLI section near the top of this document.

### Language server (`bloomx-lsp`)

`make` also builds `bloomx-lsp`, a small editor-independent Language Server Protocol server that speaks JSON-RPC 2.0 over stdin/stdout with `Content-Length` framing. It links the real lexer, parser and compiler, so its diagnostics are the same errors the interpreter reports — without executing the script.

| Message | Behaviour |
|---|---|
| `initialize` / `initialized` | textDocumentSync = 1 (full text), hover, completion with `.` trigger |
| `textDocument/didOpen`, `didChange`, `didSave` | compile the document and publish diagnostics (`textDocument/publishDiagnostics`): at most the first compile error, with its code, line/column, severity 1 and the plain message |
| `textDocument/didClose` | forget the document and clear its diagnostics |
| `textDocument/hover` | markdown docs for keywords and builtins (dotted names such as `str.upper` resolve as a whole), otherwise the trimmed `func ...` or variable-binding line from the document |
| `textDocument/completion` | keywords, builtins, and identifiers found in the document |
| `shutdown` / `exit` | standard handshake (exit code 0 after shutdown, 1 otherwise) |

Diagnostics are compile-only: nothing runs, imports are not loaded, and the coloured error text the CLI prints is suppressed, so stdout carries only protocol frames and stderr stays quiet. Unknown requests receive JSON-RPC error `-32601`. The test client is `tools/test_lsp.py` (`make test-lsp`, needs `python3`).


---

## 20. Foreign Function Interface (FFI)

BloomX can call C functions from shared libraries (`dlopen`/`dlsym`) through a
small typed `foreign` declaration. FFI is opt-in, zero-dependency, and has a
native x86-64 code path in the loop/function JIT; the bytecode VM is the
correctness oracle for every call shape.

### 20.1 Declaring foreign functions

Inline form (top of a script or module):

```bloomx
foreign "libm.so": [
    func cos(x: float64) -> float64
    func pow(x: float64, y: float64) -> float64
]
write(cos(0.0))        // 1.0
```

Bridge-module form (reusable, and load errors can be caught around `resonate`):

```bloomx
// libm_bridge.bx
foreign "libm.so": [
    func cos(x: float64) -> float64
    func sqrt(x: float64) -> float64
]

// main.bx
resonate "libm_bridge.bx"            // also: resonate cos, sqrt from "..."  /  as m
write(sqrt(16.0))
```

Rules and syntax:

* `foreign "<library>": [ ... ]` is top-level only; it is rejected inside
  functions/nested blocks and in `eval()`/the REPL.
* Every function needs an explicit `-> type`, has no body and no defaults,
  max **6 parameters** (`FFI_MAX_ARGS`), at least one function per block, and
  no duplicate names. `-> void` is rejected with a hint to use `none`.
* The library string goes to `dlopen`. A bare name ending in `.so` with no
  slash (`libm.so`) also retries `.so.6`, `.so.1`, `.so.0` (on Debian/Ubuntu
  `libm.so` is a linker script, not an ELF object).
* `struct` and `callback` are contextual keywords inside a `foreign` block.

### 20.2 Types and conversions

| FFI type | BloomX value | C type | Notes |
|---|---|---|---|
| `int32` | `int` | `int32_t` | range-checked `INT32_MIN..INT32_MAX`; out-of-range is a catchable error before C runs |
| `int64` | `int` | `int64_t` | passed bit-for-bit (`INT64_MIN/MAX` round-trip) |
| `float32` | `float` | `float` | narrowed to 32 bits and widened back; NaN/±Inf/bits preserved |
| `float64` | `float` | `double` | passed bit-for-bit |
| `bool` | `bool` | `bool` (low byte) | normalized to `0`/`1` on return |
| `str` | `str` (or `none` return) | `const char *` | argument copied in; return copied out, `NULL` → `none`, ends at first NUL |
| `handle` | `handle` / `none` | `void *` | opaque pointer; `NULL` ⇄ `none`; never dereferenced |
| `none` | `none` | `void` | return type only |

Parameter modifiers: `out T` (C `T *`, call with `&variable`), `handle
consumes` (retire the handle after the call), `in T` (BloomX list copied into
a contiguous C array), plus `struct` and `callback` declarations.

**Strings** are copy-in/copy-out only: BloomX copies a `str` argument into a
private buffer for the call (C cannot mutate BloomX data); a C `char *` return
is copied into a fresh BloomX string (`NULL` → `none`) before argument buffers
are freed, so a result may point into a `str` argument (`strchr`, `s+off`).
BloomX never `free`s a returned C buffer.

### 20.3 Opaque handles and `consumes`

`handle` is a C pointer held between calls as an opaque token
(`generation << 32 | slot`) in a process-global handle table:

```bloomx
foreign "libc.so.6": [
    func fopen(path: str, mode: str) -> handle
    func fputs(s: str, f: handle) -> int32
    func fclose(f: handle consumes) -> int32
]
letx f: fopen("out.txt", "w")
if f == none: [ write("could not open"); exit(1) ]
fputs("hello\n", f)
fclose(f)
```

* `-> handle`: non-NULL pointer registered in the table; `NULL` → `none`.
  A live handle is never `none`.
* As a value: `type(h) == "handle"`, `str(h)`/`write(h)` prints `handle`
  (never an address), `h == h2` compares tokens (identity), `h == none` is
  false, truthy; storable in variables/lists/maps/closures; no int→handle cast.
* `handle` argument accepts a handle or `none` (`none` passes `NULL`); a
  retired token is a catchable error before C is called.
* `consumes`: after a call that entered C the entry is retired (dead flag,
  bumped generation, destroyer name recorded). Any later use — including
  copies or a reused slot — fails with
  `foreign '<f>': argument N ('<name>') handle is no longer valid (destroyed
  by '<destroyer>')`. Retirement is conservative: it happens even if the
  function returns an error, because C may have freed before failing.
  Passing `none` is a no-op; the same handle twice retires once.
* Limit: BloomX only knows about retirement through a declared `consumes`
  call. A pointer freed another way (`SDL_Quit`, a destroy declared without
  `consumes`, a wrong declaration) is a C-side use-after-free; BloomX never
  frees a C pointer itself.

### 20.4 Out-parameters (`out T`)

```bloomx
foreign "libshim.so": [
    func window_size(win: handle, w: out int32, h: out int32) -> none
]
letx w: 0
letx h: 0
window_size(win, &w, &h)      // w and h hold the size afterwards
```

* Call site passes `&variable` (`&` is only valid as a call argument and only
  for `out` parameters; it works for locals, module globals and captured
  variables).
* Each `out` gets a private zeroed 8-byte-aligned cell; the variable's value
  is not read (only its type is checked), so C reading `*out` before writing
  sees `0`.
* After C returns, the result is converted first, then cells are copied back
  left to right (`f(&x, &x)` lets the later parameter win). `out handle`
  registers a non-NULL pointer (`NULL` → `none`); handle-table capacity is
  reserved before C runs.
* All validation happens before C is entered; a pre-call error leaves every
  variable unchanged. `out` is valid on `int32`, `int64`, `float32`,
  `float64`, `bool`, `handle` (and structs), not on `str`/`list`/`map`/`func`.
  `out` is write-only (no read-modify-write).
* Engine: `out`/`&variable` calls run on the VM (native JIT declines them).

### 20.5 `in T` pointer lists

`name: in T` (`T` = `int32`, `int64`, `float32`, `float64`) passes a BloomX
list as a pointer to a private contiguous C array; the caller passes the
length separately. Every element is type/range-checked before C runs (a wrong
element names the index). C may write through the pointer, but writes are
discarded; the BloomX list is never mutated. An empty list passes a static
zeroed dummy, never `NULL`. The buffer is freed on every exit path.

### 20.6 Structs

```bloomx
foreign "libgeom.so": [
    struct Point: [ x: int32, y: float64 ]
    func make_point(x: int32, y: float64) -> Point
    func add_point(a: Point, b: Point) -> Point
    func norm2(p: in Point) -> float64
    func fill(p: out Point) -> int32
]
```

* Fields: `int32`, `int64`, `float32`, `float64`, `bool`; 1..8 fields, max 64
  bytes, natural x86-64 SysV layout; no pointers/strings/handles/nested structs.
* Values are maps with exactly the declared keys and exact field types;
  wrong/missing/extra field or range errors are raised before C runs.
* By value: passed/returned in registers per SysV eightbyte classification
  (mixed int/SSE supported), limited to ≤16 bytes / two eightbytes; larger
  structs are rejected when the bridge binds.
* `in Struct`: const pointer to a private copy (writes discarded).
* `out Struct`: zeroed private buffer; after the call the map in `&variable`
  is replaced with a fresh map (shape checked before the call).
* Integer+XMM register budget validated at bind time; stack arguments are not
  implemented. Struct calls run on the VM (JIT declines).

### 20.7 Callbacks

```bloomx
foreign "libiter.so": [
    callback Bin: (int32, int32) -> int32
    func apply(x: int32, y: int32, f: Bin) -> int32
]
func add(a, b) -> int32: [ <~ a + b ]
apply(10, 20, add)
```

* Callback parameters/returns are numeric (`int32`, `int64`, `float32`,
  `float64`, `bool`) or `none` return; max 6 parameters; callbacks cannot be
  returned and take no modifiers.
* Argument must be a BloomX function (not foreign) with compatible arity
  (`pcount >= argc >= min_args`), checked before C runs.
* A W^X stub per distinct function/signature jumps to a common trampoline;
  the BloomX function runs on a private nested VM invocation (deduplicated,
  capped at 256 slots, process lifetime).
* A BloomX error inside a callback does not unwind through C: it is caught,
  the callback returns a zero default so C finishes, and the original error is
  re-raised as a catchable BloomX error after the foreign call returns (before
  result conversion and `out` copy-back).

### 20.8 `ffi.errno()`

`ffi.errno()` returns the C `errno` left by the most recent foreign call as a
BloomX `int`. The runtime clears `errno` to `0` immediately before each call
and snapshots it immediately after, so old values never leak into a call that
does not set `errno`. Because `bloomx` is normally static while foreign
libraries are shared objects linked to system libc, `__errno_location` is
resolved through the loaded library's own handle, so BloomX reads the same
`errno` the C library wrote. Native JIT calls do the clear/snapshot with
direct memory operations (scalar path) or inside `ffi_jit_call` (helper path).

### 20.9 Memory model and safety

* Copy-in/copy-out only: scalars by value in SysV registers, `str` copied,
  `in` lists and structs copied, `out` written into private cells and copied
  back. No pointer into BloomX memory is passed to C or retained by BloomX.
  The only C pointers BloomX keeps are C-returned `handle`/`out handle`
  pointers, stored only in handle-table slots, never inside a `BloomValue`.
* `BloomValue` stays 72 bytes; a compile-time guard pins the layout. The
  `FfiFunc*` lives in `func.meta.foreign` (union arm selected by
  `chunk == NULL`).
* **C code runs in-process.** If a foreign function segfaults, aborts or
  corrupts memory, the whole BloomX process goes down. BloomX guarantees only
  its own side: type/range checks, copy-in/copy-out strings, catchable load
  and argument errors. Bind only trusted libraries and declare the exact C
  signature; a wrong declaration is passed straight through to C.

### 20.10 Native JIT FFI

Loop sites and straight-line function-body sites compile foreign calls to
native x86-64 code; unsupported shapes make the site decline and run on the
VM with byte-identical results and errors. `ffi_native_signature()` allows:

| Signature | Loop site | Function body |
|---|---|---|
| scalars only (`int32`/`int64`/`float32`/`float64`/`bool`) | direct inline SysV call | direct inline SysV call |
| any `str` arg, `str` return, or `none` return | native via `ffi_jit_call` helper | native via helper (function-body limits apply) |
| plain `handle` args/return, no `str` | native (inline handle validation/resolution) | declines to VM |
| `out`/`&`, `consumes`, `in`, struct, callback, `handle`+`str`, wrong shape | declines to VM | declines to VM |

Key properties of the native path:

* Integer-class args fill `rdi,rsi,rdx,rcx,r8,r9`; float-class fill `xmm0..`;
  `float32` uses `cvtsd2ss`/`cvtss2sd`, `int32` return sign-extends with
  `movsxd`, `bool` normalizes to 0/1.
* One-argument calls keep the value already in `rax`/`xmm0` (no staging).
  Multi-argument calls whose arguments are pure scalar expressions stage in the
  frame's outgoing argument area; nested-call arguments fall back to aligned
  stack push/pop.
* `int32` range check is `movsxd` + compare against the original value; the
  cold block formats the exact VM error.
* Handle tokens: `0` = `none`/`NULL`; live tokens resolved after all arguments
  are evaluated (VM error order). The inline fast path checks index <
  capacity, nonzero index, `live` flag and generation, then loads the C
  pointer; mismatches use a helper that formats the exact VM message. Handle
  returns reserve a table slot before C runs so registration cannot fail after
  the call.
* `errno` cell located at compile time; direct store 0 before and load/snapshot
  after the call (no helper calls).
* In a site containing a foreign call, float locals stay in frame memory
  rather than caller-saved `xmm` hot-local registers (no spill/reload ring).
* The `str`/`none`/`handle`+`none` helper `ffi_jit_call` performs the same
  copy-in/copy-out as the VM: `str` args use a 128-byte stack buffer for
  ≤127-byte strings or `malloc` for longer ones, `errno` is cleared and
  snapshotted, owned `str` results are refcounted and released on reassignment
  and loop/function exit. In loop sites handle tokens are already resolved
  inline before the helper call, so `fill_rect`/`clear`/`draw_pixel`/`present`
  run in native JIT-compiled loops.
* `BLOOMX_JIT_FLOAT=0` declines float FFI calls to the VM; integer calls stay
  native. Rebinding a foreign name invalidates cached native sites.

Measured on this 2-core sandbox (headless, SDL dummy, release `-O3 -flto`,
December 2026, noisy ±5–10%):

* AURORA sky+water benchmark (20 frames, 16,000 `fill_rect`/frame): C
  `-O2 -ffp-contract=off` 0.91 ms/frame, Bun `bun:ffi` 2.73 ms/frame, BloomX
  native JIT loops 2.18 ms/frame (2.4× C; was 44–49 ms/frame on the VM), Python
  ctypes 29.27 ms/frame. Checksum `17506202` and full-framebuffer hash
  `207297509` agree across all drivers.
* Microbenchmark (best of 2): `fill_rect` 86 ns, `draw_pixel` 23 ns,
  `get_pixel` 10 ns vs VM-path ~558/472/445 ns; `present` 0.52 ms (shim blit).
* Full AURORA pure 20-frame render loop: high ~3.2–3.5 ms/frame (~290–310
  FPS), balanced ~2.45–2.63 ms/frame, fast ~2.34–2.47 ms/frame, `--step 3`
  ~2.3–2.8 ms/frame; the interactive demo adds a 12 ms/frame pacing sleep.

### 20.11 Errors

Load errors surface when the bridge is loaded/`resonate`d and are catchable
there:

```bloomx
try: [ resonate "bad_bridge.bx" ] catch e: [ write(e) ]
```

| Situation | Error (catchable unless noted) |
|---|---|
| library cannot be loaded | `foreign: cannot load library '<lib>': <dlerror>` |
| symbol missing | `foreign: function '<name>' not found in library '<lib>'` |
| wrong arg count | ordinary `wrong number of arguments` |
| wrong arg type | `foreign '<name>': argument N ('argN') expects <type>, got <type>` |
| `out` position gets a value / `&` on non-`out` | `... is an out parameter and expects '&variable'` / `... is not an out parameter` |
| `&var` to a non-foreign function | `'&variable' is only allowed in a call to a foreign function` |
| retired handle | `foreign '<name>': argument N ('argN') handle is no longer valid (destroyed by '<destroyer>')` |
| `in` list not a list / wrong element / range | `... expects list, got <type>` / `... element K expects <type>, got <type>` / `... element K value V is out of range for int32` |
| struct map shape/type/range errors | `... expects struct S, got <type>` / `missing field` / `unexpected field` / `field '<f>' expects ...` / range error |
| callback not a function / foreign / wrong arity / wrong return | `... expects callback C, got ...` / `... callback C expects a function with N parameter(s)` / `callback '<fn>': return value expects ...` (errors inside callbacks re-raise after C returns) |
| `int32` argument out of range | `... value V is out of range for int32` |
| declaration mistakes (`out str`, `consumes` non-handle, `void` return, >6 params, bad type, body/defaults, duplicate, `foreign` not top-level or in `eval()`/REPL) | compiler error `E200`/`E100` |
| unknown builtin | compiler error `E200`: `unknown builtin 'ffi.<name>'` |
| non-x86-64 target | clean runtime error |

### 20.12 Not supported

More than 6 parameters; structs >16 bytes by value, >8 fields, >64 bytes,
nested structs, pointer/string/handle fields, struct arrays; buffer-out lists
and `inout` (read-modify-write) pointers; `const T *` for structs/non-`str`
handles; callbacks returning/accepting structs/str/handle; variadic C functions
and stack-passed arguments; `out str/list/map/func`; use-after-free detection
outside declared `consumes`; typed handles, automatic destruction/refcounting,
pointer arithmetic or printing; freeing C-owned returned buffers; automatic
header reading (an optional helper exists:
`python3 tools/ffi_header.py HEADER --lib LIB` prints a `foreign` block and
skips unsupported forms); non-x86-64 call targets.

### 20.13 Graphics shim (`shim/libbxgfx.so`)

`examples/06-ffi/gfx_*.bx` use an optional SDL2-backed software framebuffer
shim declared with ordinary FFI in `examples/06-ffi/gfx_bridge.bx`
(`create_window`, `draw_pixel`, `fill_rect`, `clear`, `present`, `poll_event`,
`destroy_window consumes`, `get_pixel`, `inject_event`). Colours are
`0xRRGGBB` ints; events are flattened to `(kind, a, b)` ints; there is no
GPU/OpenGL/renderer path, no fonts/audio/3D, and all calls run on one thread.
`poll_event` (`out` params), `destroy_window` (`consumes`) and `create_window`
(`handle`+`str`) stay on the VM; the draw/read calls are native in JIT loop
sites when the loop has no VM-only call. Full details:
[`FFI_STAGE1.md`](FFI_STAGE1.md), [`FFI_GFX_SHIM.md`](FFI_GFX_SHIM.md),
[`GFX_LIMITS.md`](GFX_LIMITS.md).

### 20.14 Tests and examples

* `make test-ffi-stage1` (36), `make test-jit-ffi` (33, includes a
  `-DBLOOMX_JIT_FLOAT=0` build), `make test-ffi-gate3a` (29),
  `make test-ffi-gate3bc` (37, ASan/UBSan lane), `make test-ffi-stage4`
  (5), `make test-ffi-fuzz`
  (default + VM-only + ASan lanes).
* Graphics: `make test-ffi-gfx` (C selftest 113 checks + `bxgfx_test.py`
  18 checks; the suite needs SDL2 development files to rebuild the shim; on
  this cloud workspace the prebuilt shim runs 17/0 end-to-end checks and
  selftest 113/113), `make bench-gfx`, `make bench-gfx-aurora`.
* Examples live in `examples/06-ffi/` (`libm`, `str`, `errno`, handles,
  structs, callbacks, `gfx_*`). `tools/ffi_header.py` prints declarations
  from simple C headers.

---

*BloomX — built from scratch, built to last.*
