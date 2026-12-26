# bxaot — Bloom-X ahead-of-time compiler

`bxaot` compiles a statically typed subset of Bloom-X directly to a
freestanding Linux x86-64 ELF executable.  It is written from scratch in C99:
lexer, parser, type checker, x86-64 machine-code emitter, runtime helpers and
ELF writer.  No assembler, linker, libc, or external binary is involved — the
generated program talks to the kernel through raw syscalls and has no dynamic
dependencies.

> **Status:** experimental and educational.  It has not been audited or
> formally verified.  See [Limits and honest status](#limits-and-honest-status).

## Build and run

```sh
cd bloomx/tools/bxaot
make            # builds ./bxaot with the default C compiler
./bxaot -o hello hello.bx
./hello         # freestanding native executable
```

Usage:

```
bxaot [-o OUTPUT] INPUT.bx     # default output: a.out
bxaot --version
```

Exit codes:

| Code | Meaning |
|------|---------|
| 0    | success |
| 1    | compile error (lexer/parser/type checker/codegen), or output write failure |
| 2    | usage error (bad options, unreadable input) |
| 70   | runtime error in the generated program (sysexits `EX_SOFTWARE`) |

Runtime errors print `bxaot runtime error: ...` to stderr and exit 70.
Nothing is printed to stderr on a clean run.  The output file is written
atomically (temp file in the same directory, fsync, rename) and only created
after a successful compilation.

## Example

```bloomx
func fib(n: int) -> int: [
  if n <| 2: [ <~ n ]
  <~ fib(n - 1) + fib(n - 2)
]

letx l: /[10, 20]
list.push(l, fib(10))
write("l =", l, "sum =", l[0] + l[1])
```

The syntax is Bloom-X's, with the restrictions listed below.

## Supported subset

### Types

* `int` — signed 64-bit integer
* `bool` — `true` / `false`
* `str` — immutable byte string
* `list` — list of `int` only, with value semantics
* `void` — function return type only (no `none` value)

Every variable and expression has a static type; there are no runtime type
tags and no dynamic typing.  Type errors are compile errors.

### Declarations and statements

* `letx name: expr` — declare and initialize a variable (the type is
  inferred from the initializer; a variable can be shadowed in an inner block).
* `name = expr` — assign to an existing variable (same type required).
* `listvar[index] = expr` — assign a list element (int, in range).
* `if cond: [ ... ] elif cond: [ ... ] else: [ ... ]` — condition must be `bool`.
* `cycle while cond: [ ... ]`, `cycle N: [ ... ]`,
  `cycle each [idx,] value in list: [ ... ]` — loops.  `N` is evaluated
  once.  The two-variable form binds the zero-based index and the value.
  `cycle each` iterates over a snapshot copy of the list.
* `break` and `continue` — inside loops only.
* `<~ expr` — return from a function (inside functions only).
* Expression statements (e.g. a bare `list.push(l, 1)`) are allowed; the
  final expression of a script is not printed.
* Comments: `// ...` to the end of the line, and `/// ... ///` multi-line
  block comments (a `///` without a closing `///` is a compile error).

Top-level statements form an implicit `main`.  A script with functions only
is allowed and does nothing when run.

### Functions

```bloomx
func name(a: int, b: str) -> int: [ ... ]
```

* At most **6 parameters**; parameters are passed by value.  An omitted
  `->` means the function returns `void`.
* Functions are hoisted and resolve by name, so definitions may appear in any
  order and mutual recursion works.
* Functions have their own local scope and cannot access script-level
  variables.  Nested function definitions are not supported.
* A single-result non-void function that reaches the end of its body without
  `<~` returns the zero value of its type (`0`, `false`, `""`, empty list).
  This differs from the VM's `none` behaviour and is covered by
  `tests/local/fallthrough_zero_values.bx`.
* `void` calls cannot be used as expressions.

### Expressions and operators

* Integer literals (decimal only), string literals with `\n \t \r \\ \"`
  and `\xNN` / `\uNNNN` escapes.  **NUL escapes (`\0`, `\x00`, `\u0000`)
  are rejected**, matching Bloom-X's rule that strings cannot contain NUL.
  Triple-quoted strings are not supported.
* List literals: `/[1, 2, 3]` (int elements only; each literal is a fresh list).
* Operators, loosest to tightest binding:
  `or`, `and`, `not`, comparisons (`<|`, `|>`, `<=`, `>=`, `==`, `!=`),
  `+` `-`, `*` `/` `%`, unary `-`, indexing `x[i]`, calls.
  Comparisons do not chain: `a <| b <| c` is a compile error.
* `and` / `or` short-circuit and **require `bool` operands**; they evaluate to
  `bool`.  (The VM returns the deciding operand and accepts other types;
  bxaot's typed subset is stricter.)
* `+` is int addition or string concatenation (both operands the same type);
  `-`, `*`, `/`, `%` are integer-only.
* `==` and `!=` require both operands to have the same static type.  Strings
  compare bytewise; lists compare contents; ints/bools compare directly.
* Indexing works on lists (int result) and strings (one-byte string result),
  with negative indices counting from the end.  Out-of-range indices, division
  or modulo by zero, integer overflow (including `INT64_MIN / -1` and
  `INT64_MIN % -1`), `list.pop()` on an empty list, and call-stack overflow
  are runtime traps.
* Integer division truncates toward zero, modulo takes the sign of the
  dividend (`-7 / 2 == -3`, `-7 % 3 == -1`).

### Built-in functions

| Call | Result |
|------|--------|
| `write(a, b, ...)` | prints its arguments separated by spaces and a newline; no arguments prints just a newline; returns void |
| `str.len(s)` | number of bytes in `s` |
| `str.bytes(s)` | byte length of `s` (alias of `str.len` in this subset) |
| `str.char(s, i)` | one-byte string at byte index `i` (negative allowed) |
| `list.len(l)` | number of elements |
| `list.push(l, v)` | appends int `v` to list variable `l`; returns void |
| `list.pop(l)` | removes and returns the last element of list variable `l`; traps on empty |

`write` formats ints in decimal, booleans as `true`/`false`, strings as their
raw bytes, and lists as `[a, b, c]`.  Values are separated by a single space
and the line ends with `\n`.

### Not supported

No maps/dictionaries, floats, nested lists, `none`, `switch`, imports or
standard library (including `sigil.bx`), closures, nested functions, FFI,
threads, garbage collection, or methods other than the built-ins above.
Input is a single `.bx` file of at most 8 MiB.

## Semantics that differ from the Bloom-X VM

These are deliberate, documented differences for the standalone typed subset;
golden tests are generated from the VM only where both agree, and bxaot-only
behaviour lives in `tests/local/`.

1. **Byte-oriented strings.**  `str.len`, `str.bytes`, `str.char` and
   indexing count bytes, not UTF-8 codepoints.  On ASCII input they match the
   VM exactly; on non-ASCII strings the VM reports codepoints.
2. **int-only lists, value semantics.**  Lists may contain only ints.  A list
   is copied when bound by `letx`, assigned, passed as a list parameter, or
   snapshotted for `cycle each`.  `list.push` / `list.pop` and index
   assignment mutate the list held by the named variable in the current scope.
3. **`and` / `or`** require `bool` operands and yield `bool`.
4. **`==` / `!=`** require operands of the same static type.
5. **Functions are hoisted**, so they may be called before their definition and
   may be mutually recursive (the VM is order-sensitive).
6. **Fallthrough** of a non-void function yields the type's zero value instead
   of `none`; `none` does not exist in bxaot.
7. **`write()` with no arguments** is accepted and prints a newline.
8. **Exit codes and stderr.**  Runtime errors exit 70 with a
   `bxaot runtime error: ...` line, while the VM exits 1 with its own
   diagnostic format.  Stdout produced before the error is identical.

## Architecture

The compiler is one-shot and allocates through a checked allocator whose
blocks are tracked and released at process exit (including error paths), so it
is LeakSanitizer-clean.

| File | Role |
|------|------|
| `src/bxaot.h` | shared types, AST, limits and prototypes |
| `src/util.c` | diagnostics, checked allocations with leak tracking |
| `src/lexer.c` | tokens, string escapes, NUL-escape and integer-range checks |
| `src/parser.c` | recursive-descent parser, operator precedence, AST |
| `src/typecheck.c` | name resolution, static types, slots, built-in signatures |
| `src/codegen.c` | direct x86-64 emitter, runtime helpers, static ELF64 writer |
| `src/main.c` | CLI, input cap, atomic executable output |
| `tests/` | golden, local, trap, compile-error suites and differential fuzzer |

Code generation walks the AST once after type checking and emits machine code
straight into an in-memory buffer:

* **ELF layout:** a static ELF64 executable with two `PT_LOAD` segments —
  a read+execute code segment at `0x401000` and a read+write data segment on
  the following page.  `_start` is at code offset 0 and calls the script body.
* **Calling convention:** a small internal convention (arguments in
  `rdi, rsi, rdx, rcx, r8, r9`, result in `rax`, callee-saved `rbp` with a
  frame pointer, 16-byte stack alignment around calls).  Temporaries are
  pushed on the machine stack across sub-expressions.
* **Runtime objects:** strings are `[u64 length][bytes...]` with a NUL pad;
  lists are heap objects `[u64 length][u64 capacity][elements...]`; the heap
  is one `mmap` region of 1 GiB with bump allocation.  `mmap` failure is an
  out-of-memory trap.
* **Stack guard:** a call-depth counter starts at 1 for the script frame and
  traps above 4096, matching the VM's depth limit (so `down(4094)` succeeds
  and `down(4095)` traps).
* **Runtime checks:** every index, division/modulo, integer arithmetic
  operation, list pop, allocation, and call depth is checked on the generated
  code path; checks jump to shared trap stubs that write a diagnostic to stderr
  and exit 70.  There is no stack unwinding on a trap.

## Limits and honest status

* **Platform:** Linux x86-64 only; the output is a static ELF using raw
  syscalls.  Built and tested with gcc on the author's machine; other
  compilers/platforms are untested.
* **No memory reuse:** the heap is a monotonic bump allocator with a 1 GiB
  virtual limit and no garbage collector.  Repeated list copies and string
  concatenations consume heap until the program exits or traps with
  `out of memory`.
* **Data addresses:** generated code uses 32-bit absolute data addresses, which
  is sufficient for the code image and 1 GiB heap under the fixed layout but is
  not a general large-address-space model.
* **W^X:** segments are mapped RX (code) and RW (data); the ELF carries no
  additional self-modifying-code protections, relocation hardening, or stack
  protector in generated code.
* **Compile limits:** 8 MiB source file, 6 parameters per function, loop
  nesting depth 64, single translation unit, no standard library.
* **Not audited:** no formal verification, no security audit, no comparison
  against optimizing compilers, and no test coverage claim beyond the checked-in
  suites.  Use it to learn how compilers work, not for production workloads.

## Testing

```sh
make test        # builds bxaot, runs tests/run_tests.sh
make sanitize    # rebuilds with ASan+UBSan and runs the suite
```

`tests/run_tests.sh` always runs:

* **`tests/cases/`** — golden positive programs; stdout must equal the
  checked-in `.out` exactly.
* **`tests/local/`** — bxaot-only semantics (byte strings, fallthrough zero
  values), not compared against the VM.
* **`tests/traps/`** — runtime traps: exit code 70, exact stderr from
  `.err`, and stdout (if any) equal to `.out`.
* **`tests/cerr/`** — compile errors: exit code 1, expected message substring
  in `.msg`, and no output file created.

If `bloomx` is on `PATH` (or `BLOOMX=/path/to/bloomx` is set) and
`--no-diff` / `BXAOT_NO_DIFF=1` is not given, it also runs differential
checks: every golden and trap case against `bloomx --no-cache`, plus
`tests/gen_fuzz.py`, a deterministic differential fuzzer that generates
random well-typed programs in the supported subset and compares native output
and success/failure against the VM.  Use it directly for longer runs:

```sh
./tests/gen_fuzz.py --bxaot ./bxaot --bloomx /usr/local/bin/bloomx \
    --seed 20261227 --count 100
# options: --seed N  --count N  --keep  --bxaot PATH  --bloomx PATH
```

Each generated program is compiled and run with a 20-second timeout; the same
seed always produces the same programs.  A mismatch prints the failing source
and exits nonzero.  The fuzzer only generates programs inside the documented
subset (ASCII strings, int lists, bool-only logic) so any stdout difference is
a real bug.

Current checked-in suite: 23 golden cases, 2 local cases, 17 trap cases and
25 compile-error cases (67 native checks), plus 40 differential checks and the
fuzzer when a VM is available — 108 checks total.  All pass in release and
ASan/UBSan builds, and a 100-program differential fuzz run with seed base
20261227 passed.  See the repository history for the exact commands and
results; these numbers describe the state at commit time and are not a proof
of correctness.
