# FFI Stage 1 — libm proof of concept

Stage 1 adds a small, typed foreign-function interface to BloomX. It is a
proof of concept aimed at C libraries that expose plain scalar functions
(`libm` first). The design goal is that BloomX code never shares memory with
C: arguments are copied in, results are copied out, and every failure mode
that BloomX can detect is an ordinary catchable BloomX error.

## Two ways to declare C functions

### Inline single-file form

Put the declaration at the top of any script or module and call the
declarations like ordinary BloomX functions:

```bloomx
// inline.bx
foreign "libm.so": [
    func cos(x: float64) -> float64
    func sqrt(x: float64) -> float64
]
write(cos(0.0))        // 1.0
write(sqrt(16.0))      // 4.0
```

### The three-file method (bridge module)

A bridge module declares the C functions; the main file resonates the bridge
and calls the declarations like any other BloomX function. This keeps the
declaration reusable and lets the main file catch load errors around the
`resonate` call.

```bloomx
// libm_bridge.bx
foreign "libm.so": [
    func cos(x: float64) -> float64
    func sin(x: float64) -> float64
    func sqrt(x: float64) -> float64
    func pow(x: float64, y: float64) -> float64
]
```

```bloomx
// main.bx
resonate "libm_bridge.bx"
write(cos(0.0))        // 1.0
write(sqrt(16.0))      // 4.0
write(pow(2.0, 10.0))  // 1024.0
```

Plain `resonate`, selective `resonate cos, sqrt from "libm_bridge.bx"`, and
namespaced `resonate "libm_bridge.bx" as m` all work unchanged.

`foreign` declarations are accepted at top level of a script or a resonated
module. They are rejected inside functions and nested blocks (`must be at top
level`), and in `eval()` / the REPL (`not allowed in eval() or the REPL`). In
the inline form a missing library is a clean startup error that stops the
script (exit status non-zero); wrap the declaration in a bridge module behind
`try: [ resonate ... ]` when you need to catch it and continue.

### Syntax

```
foreign "<library>": [
    func <name>(<param>: <type>, ...) -> <type>
    ...
]
```

* Every function needs an explicit `-> type`; no bodies, no default values.
* At most 6 parameters per function (fixed Stage 1 limit: `FFI_MAX_ARGS = 6`,
  matching the x86-64 argument registers; more is a compile error).
* At least one function per block; duplicate names are rejected.
* `<library>` is passed to `dlopen`. For a bare name ending in `.so` with no
  slash (for example `libm.so`), Stage 1 retries `.so.6`, `.so.1`, `.so.0`
  because on Debian/Ubuntu `libm.so` is a linker script, not an ELF object.

### Types

| FFI type  | BloomX value expected / produced | C type              |
|-----------|----------------------------------|---------------------|
| `int32`   | `int`                            | `int32_t`           |
| `int64`   | `int`                            | `int64_t`           |
| `float32` | `float`                          | `float`             |
| `float64` | `float`                          | `double`            |
| `bool`    | `bool`                           | `bool` (low byte)   |
| `str`     | `str`                            | `const char *` (argument: copy-in; return: copy-out) |
| `handle`  | `handle` or `none`               | `void *` (opaque; NULL ⇄ `none`; never dereferenced) |
| `none`    | `none`                           | `void` (return type only) |

Two contextual parameter modifiers (Gate 3a, see below):

| Parameter declaration | Meaning |
|---|---|
| `name: out T` (`T` = `int32`, `int64`, `float32`, `float64`, `bool`, `handle`) | C writes through a pointer: `T *`. Call site passes `&variable`. |
| `name: handle consumes` | The call retires the handle's handle-table entry after it returns. |

Ordinary BloomX values are converted at the call boundary — callers never
work with widths. `int` arguments to `int32` are range-checked
(`INT32_MIN..INT32_MAX`). `int64` and both float types are passed through
bit-for-bit, so `INT64_MIN`/`INT64_MAX`, ±`Inf`, and `NaN` round-trip
unchanged (a `float32` value is narrowed to 32 bits and widened back).

`str` works in both directions:

* **Argument (copy-in):** the BloomX string is copied into a private `malloc`
  buffer for the call; C cannot mutate BloomX data.
* **Return (copy-out):** the C `char *` is copied once into a fresh BloomX
  string. `NULL` becomes `none` (so `-> str` functions can signal absence).
  The string ends at the first NUL byte, as in C. BloomX never stores the C
  pointer. The copy happens **before** the argument buffers are freed, so a C
  function may safely return a pointer into one of its `str` arguments (for
  example `strchr` or `s + offset`). Ownership of a returned buffer stays
  with the C library — BloomX does not `free` it; libraries that return a
  freshly `malloc`'d string must expose their own free function.

`none` is a return type only and maps a C `void` function to BloomX `none`.
Declaring a C `void` function as `-> none` is correct; `-> void` is a compile
error with a hint to use `none` (`void` is not an FFI type name). `none` is
rejected as a parameter type.

### Opaque handles (Gate 3a)

A `handle` is a C pointer BloomX holds between calls and passes back later,
without ever dereferencing it, printing it, comparing it to an integer, or
doing arithmetic on it:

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

* `-> handle`: a non-NULL C pointer is entered into a process-global **handle
  table** and the BloomX value carries only an opaque token
  (`generation << 32 | slot`); `NULL` becomes `none`. A live handle is never
  `none`.
* Argument `handle`: accepts a `handle` or `none` (`none` passes `NULL`).
  A retired token raises a catchable runtime error before C is called.
* As a value: `type(h)` is `"handle"`, `str(h)` / `write(h)` prints the
  placeholder `handle` (never the address), `h == h2` compares tokens
  (identity), `h == none` is `false`, truthiness is true. It can be stored in
  variables, lists, maps and closures and passed to/returned from BloomX
  functions. There is no integer→handle conversion.
* **`consumes`** marks a destroy-style parameter. After a call that actually
  entered C, the handle's table entry is retired: the slot is marked dead, its
  generation is bumped and the destroyer's name is recorded. Any later use of
  that token (including through a copy of the value, or after the slot has
  been reused for a new handle) fails with
  `foreign '<f>': argument N ('<name>') handle is no longer valid (destroyed
  by '<destroyer>')` and C is not called. Retirement is conservative: it
  happens even if the function returns an error code, because C may have
  freed the object before failing. Passing `none` is a no-op; passing the same
  handle twice in one call retires it once.
* **Honest limit:** the check only covers handles retired through a declared
  `consumes` call. If the library frees the object by another path
  (`SDL_Quit`, a borrowed/aliased handle owned by another object, a
  destroy function declared without `consumes`, or a wrong declaration),
  BloomX cannot know, and passing that handle on is a use-after-free in C —
  the same trust boundary as any crashing C library. BloomX never frees a
  C pointer itself.

### Out-parameters (Gate 3a)

`out T` declares a C `T *` output parameter. At the call site the argument
must be `&variable` (`&` is a new token; it is only valid as a call argument):

```bloomx
foreign "libshim.so": [
    func window_size(win: handle, w: out int32, h: out int32) -> none
]
letx w: 0
letx h: 0
window_size(win, &w, &h)      // w and h now hold the size
```

* **Private zeroed scratch cell.** Each `out` argument gets an 8-byte-aligned
  `uint64_t` cell in a private stack array for the call; C receives its
  address. The variable's current value is **not** copied in (only its type is
  checked), so a C function that reads `*out` before writing sees `0`.
* **Copy-back.** After C returns, the return value is converted first, then
  each cell is read according to `T` and assigned to its variable (left to
  right, so `f(&x, &x)` lets the later parameter win). `out handle` registers
  a non-NULL pointer in the handle table (`NULL` → `none`). Handle-table
  capacity is reserved before the C call so registration cannot fail after it.
* The cell dies with the call. A C function that stores the pointer for later
  use creates a dangling pointer C-side; that is C misuse.
* All validation (arity, types, `&` placement, handle liveness) happens before
  C is entered; a pre-call error leaves every variable unchanged and does not
  call C.
* `out` is only valid on `int32`, `int64`, `float32`, `float64`, `bool` and
  `handle`; `out str`, `out list`, `out map`, `out func` are compile errors.
  `out` parameters are write-only in Gate 3a (no read-modify-write).
* `&variable` works for locals, top-level/module variables and captured
  variables; passing `&variable` to a non-foreign function (or through a
  variable holding one) is a catchable error.
* **Engine coverage:** calls with an `out` parameter (`&variable`) **run on
  the VM** — the native JIT declines them. Plain `handle` arguments and
  `handle` returns without `out`/`consumes`/`in`/`str` are lifted into native
  loop JIT sites (Gate 3a handle lift), while the same call in a
  straight-line function body or mixed with `str` still declines to the VM.
  See "Native JIT FFI (performance path)" below.

### In-pointer lists (Gate 3a-2)

`name: in T` (`T` = `int32`, `int64`, `float32`, `float64`) passes a BloomX
**list** to C as a pointer to a private contiguous C array:

```bloomx
foreign "libstats.so": [
    func sum_i32(xs: in int32, n: int32) -> int32   // int32_t sum_i32(const int32_t *, int32_t)
]
letx xs: /[1, 2, 3, 4]
sum_i32(xs, 4)
```

* Every element is type- and range-checked before C is entered (`int32`
  requires `INT32_MIN..INT32_MAX`); a wrong element type or range is a
  catchable error naming the index and no C code runs.
* The list is copied into a fresh `malloc` buffer for the call. C may write
  through the pointer, but the writes are discarded when the call returns; the
  BloomX list is never mutated.
* An empty list passes the address of a static zeroed dummy, never `NULL`.
* Length is passed as a separate ordinary argument by the caller.
* The buffer is freed on every exit path, including errors.

### Structs (Gate 3b)

Structs are declared inside the `foreign` block (`struct` is contextual):

```bloomx
foreign "libgeom.so": [
    struct Point: [ x: int32, y: float64 ]
    func make_point(x: int32, y: float64) -> Point
    func add_point(a: Point, b: Point) -> Point
    func norm2(p: in Point) -> float64
    func fill(p: out Point) -> int32
]
letx p: make_point(3, 4.5)          // #{"x": 3, "y": 4.5}
letx q: add_point(p, #{"x": 1, "y": 0.5})
letx out: #{"x": 0, "y": 0.0}
fill(&out)                           // out is replaced by the C-written map
```

* Fields may be `int32`, `int64`, `float32`, `float64`, `bool`; 1..8 fields,
  max 64 bytes. Layout is natural x86-64 SysV C layout; no pointers, strings,
  handles or nested structs.
* BloomX struct values are maps with **exactly** the declared keys and exact
  field types (wrong type/range/missing/extra field errors are raised before
  C runs).
* **By value**: C struct passed/returned in registers per SysV eightbyte
  classification (mixed integer/SSE fields supported). Limited to <=16 bytes
  and two eightbytes; larger structs are rejected when the bridge binds.
* **`in Struct`**: const pointer to a private copy; C writes are discarded.
* **`out Struct`**: C receives a zeroed private buffer; after the call the map
  in `&variable` is replaced with a fresh map. `&variable` must hold a map
  matching the struct shape, checked before the call.
* Integer + SSE register budget is validated at bind time (max 6 GP, 8 XMM
  argument registers); stack arguments are not implemented.

### Callbacks (Gate 3c)

Callback signatures are declared inside the block (`callback` is contextual):

```bloomx
foreign "libiter.so": [
    callback Bin: (int32, int32) -> int32
    func apply(x: int32, y: int32, f: Bin) -> int32
]
func add(a, b) -> int32: [ <~ a + b ]
apply(10, 20, add)
```

* Callback parameters/returns are numeric (`int32`, `int64`, `float32`,
  `float64`, `bool`) or `none` as return; max 6 parameters. Callbacks cannot
  be returned and cannot take a mode qualifier.
* The call argument must be a BloomX function (not a foreign function) with a
  compatible arity (`pcount >= argc >= min_args`), checked before C runs.
* A small W^X stub per distinct callback/signature jumps to a common
  trampoline; the BloomX function runs on a private nested VM invocation so
  the outer interpreter state is untouched.
* A BloomX error inside a callback does **not** unwind through C. It is
  caught, the callback returns a zero default to C so the foreign call
  finishes its own frames, and the original error is re-raised as an ordinary
  catchable BloomX error as soon as the foreign call returns (before result
  conversion and before any `out` copy-back).
* Callback slots and stubs live for the process lifetime (capped at 256
  distinct slots) and are deduplicated by function/closure/signature.

### C `errno`: `ffi.errno()`

`ffi.errno()` returns the C `errno` value left by the most recent foreign
call (a BloomX `int`). The runtime clears `errno` to `0` immediately before
each foreign call and snapshots it immediately after the call returns, so the
value is deterministic and cannot be clobbered by BloomX's own bookkeeping
between the call and `ffi.errno()`. A call that does not set `errno` reports
`0`; an old value from an earlier call is never carried forward. Passing
`errno` back to C (for example to build an error string with `strerror`)
works like ordinary C.

Note: because `bloomx` is normally linked statically while foreign libraries
are shared objects linked against the system libc, the runtime resolves
`__errno_location` through the loaded library's own handle so `ffi.errno()`
reads the same `errno` the C library wrote.

### Memory model

Copy-in / copy-out only:

* Scalars are passed by value in registers through a small x86-64 SysV
  trampoline on the VM path (at most 6 arguments: integer-class in
  `rdi/rsi/rdx/rcx/r8/r9`, float-class in `xmm0..`).
  In loop and function-body code compiled by the native JIT, the call is
  emitted directly through the resolved symbol (no VM dispatch and no
  trampoline). Scalar calls, `str` arguments/returns, `none` returns and
  `ffi.errno()` are native in both loops and straight-line function bodies
  (Gate 4, Commits 3 and 4). Unsupported shapes (wrong type or arity, a
  nested `str`-returning call as an argument, a captured non-parameter `str`
  read in a function body, assigning a foreign `str` to an outer variable)
  make the loop/function site decline and run on the VM instead, so results
  and errors still match the interpreter. Foreign calls that use `out` /
  `&variable`, `consumes`, `in` lists, structs or callbacks always decline
  to the VM; plain `handle` calls are native in loop sites only (see the next
  section).
* A `str` argument is copied into a private `malloc` buffer before the call
  and freed right after the result is converted; C never receives a BloomX
  string pointer and cannot mutate BloomX data. A `str` result is copied out
  into a BloomX string (`NULL` → `none`) before those buffers are freed.
* No pointer into BloomX memory is passed to C, and none is retained by
  BloomX. The `dlsym` address lives in a refcounted `FfiFunc` owned by the
  function value. The only C pointers BloomX keeps are those C returned as
  `handle`/`out handle`, and they live only in handle-table slots — never in a
  `BloomValue`, which carries an opaque token.
* `BloomValue` stays 72 bytes so the native JIT/SJIT value layout is
  untouched. The foreign function's `FfiFunc*` lives in `func.meta.foreign`,
  the foreign arm of an explicit union that also holds a user function's doc
  string (`chunk == NULL` selects the foreign arm; helpers `ffi_is_foreign()`
  and `ffi_foreign_ptr()` are the only accessors). A compile-time size guard
  in `value.h` pins the 72-byte layout.
* **C code runs in-process — a crashing C library can crash BloomX.** Stage 1
  has no process isolation: if the foreign function segfaults, aborts, or
  corrupts memory, the whole BloomX process goes down with it. BloomX
  guarantees only its own side of the call (type checks, int32 range checks,
  copy-in/copy-out strings, catchable load and argument errors); it cannot
  make third-party native code safe. Only bind libraries you trust, and check
  the declared `->` types and parameter types against the C signature — a
  wrong declaration is passed straight through to C.

## Native JIT FFI (performance path)

Foreign calls are not limited to the bytecode interpreter. Loop sites and
straight-line function-body sites compiled by the native JIT emit code that
calls the resolved C symbol in-process; there is no VM dispatch, no bytecode
round trip and no per-call BloomX call frame. The interpreter remains the
semantic oracle: every shape the JIT does not handle makes the site decline
and run on the VM, with byte-identical results and error messages.

### Which signatures are native?

`ffi_native_signature()` decides eligibility when a loop or function-body
site is prepared:

| Signature shape | Loop site | Function-body site |
|---|---|---|
| scalar arguments/return (`int32`, `int64`, `float32`, `float64`, `bool`) | direct native call | direct native call |
| any `str` argument, a `str` return, or a `none` return | native JIT via the `ffi_jit_call` helper | native JIT via the helper (with the function-body limits below) |
| plain `handle` arguments or a `handle` return, with no `str` in the signature | native JIT (Gate 3a handle lift) | declines to VM |
| `out T` / `&variable`, `handle consumes`, `in T` list, struct, callback | declines to VM | declines to VM |
| `handle` mixed with any `str` argument or a `str` return | declines to VM | declines to VM |
| wrong arity/type or an expression shape the JIT cannot type, or a `-DBLOOMX_JIT_FLOAT=0` build with float FFI types | declines to VM | declines to VM |

For the graphics shim, `fill_rect`, `clear`, `draw_pixel`, `present`,
`get_pixel` and `inject_event` are native inside JIT loop sites, while
`poll_event` (`out` parameters), `destroy_window` (`consumes`) and
`create_window` (`handle` + `str`) run on the VM. A loop site is compiled as
a whole: if any foreign call in the loop body is VM-only, that loop declines
and runs on the interpreter.

### Direct call path (scalar-returning signatures)

For a signature with no `str` argument and no `str`/`none` return, the JIT
emits an inline SysV x86-64 call to the `dlsym` address stored in the
retained `FfiFunc`:

* **Arguments.** Integer-class arguments (`int32`, `int64`, `bool`, `handle`)
  go into `rdi`, `rsi`, `rdx`, `rcx`, `r8`, `r9` in declaration order;
  float-class arguments (`float32`, `float64`) go into `xmm0..` (the
  6-argument declaration limit keeps both sequences in bounds). `float32`
  values are narrowed with `cvtsd2ss`.
* **Single-argument fast path.** A one-argument call already has its value in
  `rax`/`xmm0`, which is also its ABI argument register, so no push/pop
  staging is needed (the common `libm` shape).
* **Multi-argument staging.** When every argument is a pure scalar expression
  with no call inside it, evaluated values are staged in the frame's outgoing
  argument area instead of being pushed/popped on the machine stack. That
  keeps `rsp` at its aligned frame base and removes the padding dance. If an
  argument contains a nested call, the JIT falls back to pushing values on
  the stack (still 16-byte aligned at the call) so evaluation order and error
  order match the VM.
* **`int32` range check.** Before the call, `movsxd rcx, eax` plus
  `cmp rcx, rax` checks that the value equals the sign extension of its low
  32 bits. On mismatch control jumps to a cold block that formats the exact
  VM message (`foreign '<f>': argument N ('argN') value V is out of range
  for int32`) and raises or catches it like any other BloomX error.
* **`handle` arguments (loop sites only).** Token `0` (`none`) passes `NULL`.
  Any other handle argument must be a handle parameter variable (or a `none`
  literal) in a loop site. Tokens are resolved only after every argument has
  been evaluated, matching the VM's argument-before-validation order.
  Resolution validates the token inline against the process-global handle
  table: index `<` capacity, nonzero index, slot `live` flag, generation
  match, then loads the live C pointer. Any mismatch falls into a helper that
  formats the exact VM error (`foreign '<f>': argument N ('argN') handle is
  no longer valid (destroyed by '<destroyer>')`) into the cold block.
* **`handle` returns.** One handle-table slot is reserved before C runs
  (`bx_jit_ffi_handle_reserve`), so registering a non-NULL result afterwards
  (`bx_jit_ffi_handle_register`) cannot fail after the C side effect. `NULL`
  becomes token `0` (`none`); a pre-call reservation failure raises the same
  catchable out-of-memory error as the VM.
* **`errno`.** The library's `errno` cell (`__errno_location` resolved through
  the library handle) is located at compile time. The emitted code stores `0`
  to it immediately before the C call and loads/snapshots it immediately
  after with plain memory operations instead of helper calls, so
  `ffi.errno()` is exact even when the return value is ignored.
* **Return conversion.** `int32` is sign-extended (`movsxd`), `int64` and
  `float64` pass through unchanged, `float32` is widened (`cvtss2sd`), `bool`
  is normalized to `0`/`1`.
* **Registers and float locals.** The frame base (`rdi`), loop slot-pointer
  array (`rsi`) and callee-saved locals survive the call by construction or
  frame reload. In a site that contains a foreign call the JIT keeps float
  locals in their frame slots instead of the caller-saved `xmm` hot-local
  pool, so there is no spill/reload ring around every call; other sites still
  use `xmm` hot locals and spill them around calls.

### Helper path (`str` / `none` signatures, including `-> none` shim calls)

When a call has any `str` argument, a `str` return, or a `none` return, the
JIT does not inline the C call. It evaluates the arguments into the frame's
outgoing argument area and calls `ffi_jit_call(ffi_ptr, argbits, &out_bits,
&out_str)`, which performs the same marshalling as `ffi_invoke`:

* `str` arguments are copied in before the call — a 128-byte stack buffer for
  strings up to 127 bytes, `malloc` for longer ones — so C never sees BloomX
  memory. `ffi_jit_call` copies `char *` results out (`NULL` → `none`) before
  those buffers are freed, so a pointer into a `str` argument remains valid.
* `errno` is cleared before and snapshotted after the call inside the helper.
* In loop sites, `handle` arguments are resolved inline by the JIT exactly as
  on the direct path before values are passed to the helper (the helper
  receives live C pointers). This is why `fill_rect`, `clear`, `draw_pixel`
  and `present` — a window handle and a `none` return — still run inside
  native JIT-compiled loops even though they use the helper path.
* Owned `str` results are refcounted by the JIT (released on reassignment and
  at loop/function exit). Function-body sites additionally decline when a
  nested `str`-returning call appears as an argument, when a captured
  non-parameter `str` is read, or when a foreign `str` is assigned to an outer
  variable; those shapes run on the VM.
* `ffi.errno()` itself compiles to a native read of the snapshot in loops and
  function bodies.

### Measured performance

Reference machine: 2-core Linux cloud sandbox, `SDL_VIDEODRIVER=dummy`,
headless, release build (`-O3 -flto`, static), December 2026. Numbers on this
VM are noisy by roughly ±5–10%; compare medians and interleaved runs, not
single runs.

AURORA sky+water hot-path benchmark (`tools/gfxbench/bench_aurora.bx`: 20
full-detail frames, 16,000 `fill_rect` calls per 640×400 frame; every driver
must agree on checksum `17506202` and full-framebuffer hash `207297509`):

| driver | binding | ms/frame | FPS | vs C |
|---|---|---:|---:|---:|
| C (`-O2 -ffp-contract=off`) | direct link | 0.91 | 1100 | 1.0× |
| Bun 1.4 | `bun:ffi` | 2.73 | 367 | 3.0× |
| BloomX (current release) | `foreign` FFI, native JIT loops | 2.18 | 458 | 2.4× |
| Python 3.11 | `ctypes` | 29.27 | 34 | 32× |

Before the Gate 3a handle lift and JIT FFI work, BloomX ran this hot path on
the VM at roughly 44–49 ms/frame (~20–23 FPS, 63–70× slower than C); the
current build is about 20× faster here. Microbenchmark per-call cost in a hot
JIT loop (best of 2): `fill_rect` 86 ns (VM path ~558 ns), `draw_pixel`
23 ns (VM ~472 ns), `get_pixel` 10 ns (VM ~445 ns), `present` 0.52 ms
(dominated by the shim's software blit). See `docs/GFX_LIMITS.md` for
full-frame numbers and honest limits.

### Verification

* `make test-jit-ffi` (33 checks): native direct calls in loops and function
  bodies, every scalar FFI type, 6-int and mixed float/int arguments,
  float32 narrowing/widening, int32 range errors (caught/uncaught, loop and
  function body), edge-number bit round-trips kept native, `str`/`none` loop
  and function-body paths, `ffi.errno()`, owned-string sweeps, VM fallback
  parity, rebinding invalidation, and the `BLOOMX_JIT_FLOAT=0` build.
* `make test-ffi-stage1` (36), `make test-ffi-gate3a` (29),
  `make test-ffi-gate3bc` (37 including the ASan/UBSan lane),
  `make test-ffi-stage4` (5 plus manifest pin), `make test-jit` (124),
  `make fuzz-jit` (20,000 seeds, 0 mismatches) and the differential suite
  (210 matched, 0 differed) pass on the current tree.
* `tools/bxgfx_test.py` (17 checks without SDL development headers, 18 in the
  full lane) compares the default build with a VM-only build byte-for-byte on
  shim scripts whose loops use the native-lifted `fill_rect`/`get_pixel`/
  `inject_event`, checks AURORA snapshot pixels, and the standalone C shim
  selftest passes 113/113.
* `make test-ffi-gfx`'s full lane (rebuilding the shim under ASan/UBSan)
  needs SDL2 development headers and `pkg-config`, which are not installed
  in this cloud workspace; the prebuilt shim and its selftests are used
  instead.

## Errors (all catchable)

Because declarations bind at runtime, when the bridge module executes, load
errors surface at the `resonate` call and can be caught there:

```bloomx
try: [
    resonate "bad_bridge.bx"
] catch e: [
    write(e)
]
```

| Situation | Error (code) |
|---|---|
| library cannot be loaded | `foreign: cannot load library '<lib>': <dlerror>` (runtime) |
| declared function missing | `foreign: function '<name>' not found in library '<lib>'` (runtime) |
| wrong number of arguments | `wrong number of arguments` (runtime, ordinary `OP_CALL` check) |
| wrong argument type | `foreign '<name>': argument N ('argN') expects <type>, got <type>` (runtime) |
| `out` position gets a plain value | `foreign '<name>': argument N ('argN') is an out parameter and expects '&variable'` (runtime) |
| `&var` for a non-`out` parameter | `foreign '<name>': argument N ('argN') is not an out parameter` (runtime) |
| `&var` to a non-foreign function | `'&variable' is only allowed in a call to a foreign function` (runtime) |
| retired handle | `foreign '<name>': argument N ('argN') handle is no longer valid (destroyed by '<destroyer>')` (runtime) |
| `in` argument is not a list / wrong element / out of range | `foreign '<name>': argument N ('argN') expects list, got <type>` / `... element K expects <type>, got <type>` / `... element K value V is out of range for int32` (runtime, before C) |
| struct argument not a map / missing / extra / wrong field type / int32 range | `foreign '<name>': argument N ('argN') expects struct S, got <type>` / `... struct S is missing field '<f>'` / `... struct S has unexpected field '<f>'` / `... field '<f>' expects <type>, got <type>` / `... field '<f>' value V is out of range for int32` (runtime, before C) |
| `out Struct` without `&variable` / variable not matching shape | `... is an out parameter and expects '&variable'` / shape errors above (runtime, before C) |
| struct by-value >16 bytes / register budget exceeded | catchable bind-time error at declaration execution |
| callback argument not a function / foreign function / wrong arity | `... expects callback C, got <type>` / `... expects callback C, got foreign function` / `... callback C expects a function with N parameter(s)` (runtime, before C) |
| callback returns wrong type / int32 out of range / raises inside callback | `callback '<fn>': return value expects <type>, got <type>` / `... value V is out of range for int32` / original error re-raised after C returns (runtime, catchable) |
| `out` on `str`, `consumes` on non-`handle` | compiler error (`E200`) with the specific message |
| `&` without a variable name / outside a call argument | compiler error (`E100`/`E200`) |
| `int32` argument out of range | `... value V is out of range for int32` (runtime) |
| invalid type name / `none` parameter / `void` return / >6 params / duplicate name / missing `->` / body / defaults | compiler error (`E200`), caught by a `try` around `resonate` when raised while loading a module |
| unknown `ffi.*` builtin | compiler error (`E200`): `unknown builtin 'ffi.<name>'` |
| `foreign` not at top level (inside a function/block) | compiler error (`E200`) |
| `foreign` in `eval()` or the REPL | compiler error (`E200`) |

Note: BloomX's own functions do not type-check their declared parameter
types, so the FFI boundary does the argument type checking explicitly in
`ffi_invoke`. Arity checking comes from the ordinary call path.

## Not yet supported

* More than 6 parameters per function.
* Structs larger than 16 bytes by value, >8 fields, >64 bytes, nested
  structs, pointer/string/handle fields; struct lists (arrays of structs).
* Buffer-out (`-> list`) and `inout` (read-modify-write) pointer parameters;
  `const T *` for structs and non-`str` handles.
* Callbacks returning callbacks/structs/str/handle, callbacks declared with
  struct parameters, variadic C functions, and stack-passed arguments
  (more than 6 GP / 8 XMM registers).
* `out str` / `out list` / `out map` / `out func`.
* Use-after-free detection for C objects freed by any path other than a
  declared `consumes` call (see "Opaque handles" above).
* Typed handles, automatic destruction/refcounting, pointer arithmetic or
  printing.
* Freeing C-owned returned buffers (BloomX copies the string out and leaves
  ownership with the library).
* Reading C headers automatically at build time — a small optional helper
  exists instead: `tools/ffi_header.py HEADER --lib LIB` parses simple
  prototypes and prints a `foreign` block (skips typedefs, struct pointers,
  `const` numeric pointers and variadics with a note).
* Non-x86-64 targets (calls report a clean runtime error).

## Tests

`make test-ffi-stage1` runs `tools/ffi_stage1_test.py` (36 checks), covering
libm results, all FFI types (including a compiled helper library for `str`
arguments, `bool` returns, `int32`/`int64`/`float32`), every catchable error
case, compile-time declaration rejection, inline single-file declarations (all
types, missing library, rejection in functions/`eval()`/REPL), `.bxc` cache
cold/warm parity (bridge and inline), `help()` on a foreign function, storing
foreign functions in lists/maps, repeated calls in a loop, and the Gate 2
suite (`-> str` static/heap/empty/embedded-NUL/NULL/pointer-into-argument
returns, `-> none`, `ffi.errno()` after errno-setting and non-setting calls,
INT64/INT32 limits, NaN/±Inf/float32 bit round-trips) run with the JIT on and
off and compared line for line.

`make bench-gate2` runs `tools/gate2bench/run.sh`: it benchmarks every Gate 2
path (`str` copy-out returns, `none`, `ffi.errno()`, edge numbers) and the
native-JIT reference loops against C direct calls, Python `ctypes` and Bun
`bun:ffi` (same helper library; Python/Bun skipped if not installed), checks
that checksums agree across languages, records native-vs-VM JIT state, re-runs
the stress benchmark, and regenerates `docs/archive/ffi/GATE2_BENCH_REPORT.html` (visual
report) plus `docs/archive/ffi/gate2_bench_results.json`.

`make test-ffi-gate3a` runs `tools/ffi_gate3a_test.py` (29 checks) against a
compiled fixture library (create/size/destroy/out/read-scratch/echo): every
`handle`/`out`/`consumes` declaration rejection, `&` syntax errors, the handle
lifecycle (printing, `type()`, equality, `NULL` ⇄ `none`, retired-handle
error), out parameters of every type with zeroed-scratch and copy-back checks
(closures, out-handle overwrite, `&x, &x` aliasing), a fault corpus with exact
messages proving C is never entered on a pre-call error, conservative
`consumes` retirement (error-returning destroy, aliases, same handle twice),
a 1000-handle stress test with subset destruction and slot reuse, the
VM-only == JIT == JIT+SJIT differential oracle, JIT/SJIT decline stats, `.bxc`
cold/warm parity through a handle/out bridge, and `help()`. `make` also builds
a `-DBLOOMX_JIT_FASTPATH=0` VM-only reference binary for the differential run.
The suite also passes with ASan/UBSan and `detect_leaks=1`. Its decline-stats
check uses the fixture's `out int32` call `g3_size`, so that loop still
declines; plain-handle calls without `out`/`consumes` (the graphics shim's
draw/read calls) are lifted natively in loop sites and verified by
`tools/bxgfx_test.py` and the AURORA checksum/hash parity.

The Gate 3 benchmark is `make bench-ffi3` (`tools/ffi3bench/`); its delivered
report (generated by the benchmark, not shipped in this package), was pinned
by size/sha256 in the project's internal benchmark manifest. `tools/ffi_fuzz.py` now also has a
Gate 3 lane (in-lists, structs, callbacks) on the default, VM-only and
ASan/UBSan binaries.

`make test-ffi-gate3bc` runs `tools/ffi_gate3bc_test.py` (37 checks) plus an
ASan/UBSan leak lane: declaration/compile rejections, bind-time size and
register-budget checks, a C-layout oracle for mixed integer/SSE structs
(`II`, `ID`, `DI`, `FF`, `DD`, `LL`, `I4`, `BI`) as arguments and returns,
`in`/`out` struct copies and `out` replacement, `in` list copies for all four
numeric types, callbacks of every scalar type plus `none`, pre-call fault
corpus proving C is never entered, callback errors returning zero to C and
re-raising after the call, `.bxc` cold/warm and VM-only parity. It builds an
ASan/UBSan VM binary for the leak lane.

`make test-ffi-stage4` runs `tools/ffi_header_test.py` (header mini-parser
emit/skip/CLI/end-to-end checks) and `tools/ffi_jitsite_test.py` (JitSite
FfiFunc retain/release regression: handle-signature JIT decline, 16-round
rebind/allocator-reuse stress, >8-signature LRU eviction, ASan/UBSan lane).

`make test-jit-ffi` runs `tools/jit_ffi_test.py` (33 checks), covering native
direct calls in JIT loops and function bodies, every native FFI type, 6-int
and mixed float/int argument lists, float32 narrowing/widening, int32 bounds
and range errors (caught/uncaught, loop/function), edge-number bit round-trips
kept native (INT64/INT32 limits, NaN/±Inf, float32 bits), wrong-type/arity
VM fallback, Gate 4 native loop and function-body sites for `str` arguments,
`str` returns (literal, borrowed parameter, foreign result, `none`/mixed),
`none` returns, `len(str)`, string equality, `ffi.errno()`, owned-string
reassignment/exit sweeps and caught/uncaught `str`/`none` errors with
VM-identical output, outer `str` reassignment declining to VM identically,
foreign rebinding invalidation, and a `BLOOMX_JIT_FLOAT=0` build. See
`docs/archive/ffi/FFI_IMPLEMENTATION_PLAN.md` for status, benchmarks, and the roadmap for
what comes after Stage 1.

## Files

* `src/ffi.h`, `src/ffi.c` — loader, type validation, marshalling, x86-64
  trampoline, refcount hooks.
* `src/parser.c` — `parse_foreign` (`NODE_FOREIGN`).
* `src/vm.c` — `OP_FOREIGN_FUNC`, `OP_FFI_ERRNO` (`ffi.errno()`), `OP_CALL`
  foreign branch, compiler checks (`allow_foreign`: scripts/bridges allow it
  at top level; `eval()`/REPL pass 0).
* `src/lexer.{h,c}`, `src/parser.h`, `src/bxcache.c`, `src/value.c`,
  `src/help.c`, `src/lsp.c` — keyword, AST cache, refcount, help tag, LSP docs.
* `src/jit/jit_math.c`, `src/jit/jit_site.{c,h}`, `src/jit/jit_callgraph.c` —
  native JIT foreign calls (`JIT_CALL_FOREIGN`) and site/code `FfiFunc`
  retention.
* `tools/ffi_stage1_test.py`, `tools/jit_ffi_test.py`,
  `tools/ffi_gate3a_test.py`, `tools/ffi_gate3bc_test.py`,
  `tools/ffi_header.py`, `tools/ffi_header_test.py`,
  `tools/ffi_jitsite_test.py`, `tools/ffibench/`, `examples/06-ffi/`.
* Gate 3a additions: `src/ffi.c` handle table + `ffi_param_parse` +
  `ffi_invoke` out/handle/consumes handling; `VAL_HANDLE` / `VAL_REF` in
  `src/value.{h,c}`; `TOKEN_AMP` in `src/lexer.{h,c}`; `&variable` in
  `src/parser.c` (`parse_unary`) and `out`/`consumes` in `parse_foreign`;
  `src/vm.c` (`NODE_FOREIGN` validation, `&` marker in `NODE_CALL`, `OP_CALL`
  foreign branch, handle equality); `FFI_HANDLE` and `FFI_ARG_*` in
  `src/ffi.h`; native JIT eligibility in `ffi_native_signature` (scalars,
  `str`/`none` in loops and function bodies; plain handles in loop sites
  only).
* `docs/archive/ffi/FFI_IMPLEMENTATION_PLAN.md` — status, benchmark results, roadmap.
