# Embedding BloomX in a C program

BloomX ships as a static library, `libbloomx.a`, that lets a C or C++ host
create one or more script instances, load a script once, and then call its
functions and read or write its globals by name. The full API is declared in
[`src/embed.h`](../src/embed.h), which is the source of truth for every rule
summarised here.

An instance is one independent script world: its own globals, loaded modules,
error state, memory budget and running context. One instance must not be used
from two threads at the same time; different instances may live on different
threads.

## Build and link

From the `bloomx/` directory:

```sh
make libbloomx.a
```

That archives the VM (everything except `main.c` and the LSP) into
`libbloomx.a`. Link it with the math, dynamic-loading and pthread libraries:

```sh
cc -std=c99 -O2 -Ibloomx/src host.c bloomx/libbloomx.a -lm -ldl -lpthread -o host
```

A script that uses a standard library module (`resonate math`, `resonate sigil`,
…) needs the directory that **contains** `stdlib/` — that is the `bloomx/`
checkout directory, not `bloomx/stdlib` itself. Pass it to `bloomx_create()`, or
set `BLOOMX_STDLIB` in the environment; `bloomx_create(NULL)` reads that
variable. Without either, only built-ins and explicit file paths resolve.

## Quick start

```c
#include <stdio.h>
#include "embed.h"

/* A C function the script can call like any BloomX function. */
static int host_log(BloomXInstance *in, void *userdata, int argc,
                    const BxValue *argv, BxValue *ret) {
    (void)userdata;
    if (argc != 1 || argv[0].type != BX_STR)
        return bloomx_error(in, "log expects one string");
    printf("[script] %s\n", argv[0].v.s);
    *ret = bxv_none();
    return BX_OK;
}

int main(void) {
    BloomXInstance *in = bloomx_create(NULL);       /* or "/path/to/bloomx" */
    if (!in) return 1;

    /* Deny-by-default: grant only what the script needs. */
    bloomx_set_capabilities(in, BX_CAP_NONE);
    bloomx_register(in, "log", host_log, NULL);

    BxLimits lim = { .time_ms = 2000, .mem_bytes = 0 };  /* 2 s, 64 MiB auto */
    bloomx_set_limits(in, &lim);

    int rc = bloomx_load_source(in,
        "letx hits: 0\n"
        "func on_hit(enemy: str, damage: int) -> int: [\n"
        "    log(\"hit \" + enemy + \" for \" + str.from(damage))\n"
        "    hits = hits + 1\n"
        "    <~ hits\n"
        "]\n", "game.bx");
    if (rc != BX_OK) {
        fprintf(stderr, "load failed: %s\n", bloomx_last_error(in, NULL, NULL));
        bloomx_destroy(in);
        return 1;
    }

    BxValue args[2] = { bxv_str("slime"), bxv_int(10) };
    BxValue ret;
    rc = bloomx_call(in, "on_hit", 2, args, &ret);
    if (rc != BX_OK) {
        int line = 0, col = 0;
        const char *msg = bloomx_last_error(in, &line, &col);
        fprintf(stderr, "call failed (%s %d:%d): %s\n",
                bloomx_error_code(in), line, col, msg);
    } else {
        printf("hits = %lld\n", (long long)ret.v.i);
    }

    bloomx_destroy(in);
    return 0;
}
```

The same steps work for a script file with `bloomx_load_file(in, "game.bx")`.

## API map

| Task | Functions |
|---|---|
| Lifecycle | `bloomx_create(stdlib_dir)`, `bloomx_destroy(in)` |
| Policy | `bloomx_set_capabilities`, `bloomx_capabilities` |
| Limits | `bloomx_set_limits` (`BxLimits { time_ms, mem_bytes }`), `bloomx_set_proc_timeout`, `bloomx_proc_timeout` |
| Load / call | `bloomx_load_file`, `bloomx_load_source`, `bloomx_call` |
| Globals | `bloomx_get`, `bloomx_set` |
| Lists | `bloomx_list_new`, `bloomx_list_push`, `bloomx_list_len`, `bloomx_list_get` |
| Maps | `bloomx_map_new`, `bloomx_map_set`, `bloomx_map_len`, `bloomx_map_get`, `bloomx_map_key_at` |
| Host functions | `bloomx_register(in, name, fn, userdata)`, `bloomx_error` |
| Errors | `bloomx_last_error`, `bloomx_error_code`, `bloomx_last_abort_site`, `bloomx_exit_code` |
| After fork | `bloomx_after_fork` |

Status codes returned by the entry points:

| Code | Meaning |
|---|---|
| `BX_OK` (0) | success |
| `BX_ERR_RUNTIME` (1) | script error (parse, compile or runtime); the instance stays usable |
| `BX_ERR_ARGUMENT` (2) | bad host argument: NULL, unknown name, wrong arity, stale or foreign token, out-of-range index, missing map key |
| `BX_ERR_EXIT` (3) | the script called `exit(code)` or `</>`; read the status with `bloomx_exit_code` |
| `BX_ERR_TYPE` (4) | value type cannot cross the boundary (or wrong container kind) |
| `BX_ERR_LIMIT` (5) | a limit was hit. A load/call that hits a limit marks the instance dead (later loads/calls return `BX_ERR_LIMIT` until destroy); `bloomx_set` and the builders only reject the value and leave the instance usable |

## Values across the boundary

`BxValue` carries `BX_NONE`, `BX_INT` (int64), `BX_FLOAT` (double), `BX_BOOL`,
`BX_STR`, `BX_HANDLE`, `BX_LIST` and `BX_MAP`. Build host values with the
inline helpers `bxv_none()`, `bxv_int()`, `bxv_float()`, `bxv_bool()`,
`bxv_str()`, `bxv_handle()`.

- Numbers, bools, handles and strings are copied in and out. A string returned
  to the host points into instance memory and is valid only until the next API
  call; copy it if you need to keep it.
- `BX_STR` is NUL-terminated: characters after the first NUL are dropped.
- A script function value cannot cross the boundary (`BX_ERR_TYPE`).

### Scratch tokens and lifetime

`BX_LIST` and `BX_MAP` values are 64-bit tokens into a per-instance scratch
table, never pointers into the script heap. A token is valid only on the
instance that created it, and only until the next **entry call**:
`bloomx_call`, `bloomx_load_source`, `bloomx_load_file`, `bloomx_get`,
`bloomx_set`, `bloomx_register` or `bloomx_set_limits`.

Accessors and builders (`bloomx_list_*`, `bloomx_map_*`) do **not** invalidate
the scratch, so you can read a view element by element or fill a host-built
container across several calls. After an entry call every older token is stale:
passing one back returns `BX_ERR_ARGUMENT` and never touches freed memory.

### Lists and maps

- **Views** — a script list or map reaches the host as a read-only token.
  Reading is O(1) and copies nothing. `bloomx_list_push` / `bloomx_map_set` on
  a view fail with `BX_ERR_TYPE` (`read-only`).
- **Host-built containers** — `bloomx_list_new` / `bloomx_map_new` create a
  container in the scratch that you fill with push/set. Passing it to
  `bloomx_call`, `bloomx_set` or returning it from a host function deep-copies
  it into fresh script values, so the script can mutate its copy without
  affecting yours. Cycles are rejected when copied in (`BX_ERR_ARGUMENT`).
- Indexed accessors count from 0 only; negative indices return
  `BX_ERR_ARGUMENT`.
- Map keys are scalars (`none`, `int`, `float`, `bool`, `str`), converted with
  the script's display rules to strings. An integer key is a **key**, not a
  position: `bloomx_map_get(m, bxv_int(42))` looks up the entry named `"42"`.
  Use `bloomx_map_key_at(m, index, &key)` for insertion-order access.
- `none`, int, float, bool and handle elements convert by value; strings point
  into the scratch; nested containers come back as further tokens. A function
  or ref inside a container returns `BX_ERR_TYPE`.

## Host functions

`bloomx_register(in, "name", fn, userdata)` exposes a C function under a valid
BloomX identifier (`[A-Za-z_][A-Za-z0-9_]*`). The signature is:

```c
typedef int (*BxHostFn)(BloomXInstance *in, void *userdata,
                        int argc, const BxValue *argv, BxValue *ret);
```

Return `BX_OK` on success and set `*ret` (`bxv_none()` for no value). To raise a
script-visible, catchable runtime error, call `bloomx_error(in, "message")` and
return its result. The callback may call back into the same instance
(`bloomx_call`, `bloomx_get`, `bloomx_set`, `bloomx_error`). Registering an
existing name replaces it; the script never sees the C pointer.

## Capabilities and limits — what they are and are not

A new instance starts with **no capabilities** (`BX_CAP_NONE`). Grant bits with
`bloomx_set_capabilities()` before the first load or call:

| Bit | Allows |
|---|---|
| `BX_CAP_IO` | `io.read_file`, `io.write_file`, `io.exists`, `io.delete_file`, `io.append_file` |
| `BX_CAP_PROC` | `proc.run` |
| `BX_CAP_NET` | every `net.*` builtin (`net.send_file`/`net.recv_file` also need `BX_CAP_IO`) |
| `BX_CAP_FFI` | top-level `foreign` blocks |
| `BX_CAP_IMPORT` | `resonate` / `import` of script files, including stdlib modules |

`BX_CAP_ALL` grants everything. A denied operation raises a catchable runtime
error (code `E300`, message `capability denied: <what> (BX_CAP_X)`); a denied
`foreign` declaration fails at load. The instance stays usable.

**A capability mask is a policy gate inside the VM, not an OS sandbox.** Code
you allow — a granted host function, a granted FFI library, a script with
`BX_CAP_IMPORT` reading arbitrary paths — runs with the full rights of the host
process. There is no import root jail and no seccomp or namespace separation.
Treat a script that has capabilities as a program running with your process's
rights.

**Limits are a cooperative resource budget for well-behaved scripts, not a
security boundary.** Call `bloomx_set_limits()` before the first load or call:

- `time_ms`: wall-clock budget per outermost load/call (`0` = none). Enforced by
  a process-wide watchdog thread started on the first limited call. Blocking
  calls (`sys.sleep`, `proc.run`, file and net I/O, host functions, FFI) are
  bounded when they return: `sys.sleep` is clamped, `proc.run`'s child process
  group is killed, and a slow call ends the invocation with `BX_ERR_LIMIT` as
  soon as it returns. A single blocking call can still overrun by its own
  duration.
- `mem_bytes`: script memory budget (`0` = automatic 64 MiB, `BX_MEM_UNLIMITED`
  = none, otherwise a byte count). A fresh instance already has the 64 MiB
  limit. The budget covers live script values, strings, lists, maps, closures,
  compile output, and net buffers; it does not cover host memory, the FFI
  handle table, JIT code buffers or embed scratch. `bloomx_set_limits` refuses
  to switch to a limited budget after unlimited values were stored.

Exceeding either limit is the uncatchable error `E901`: the call returns
`BX_ERR_LIMIT`, the instance is dead, and script `try`/`catch` cannot trap it.
Destroy it and create a fresh instance. `proc.run` also has a per-instance
default timeout (`BX_PROC_DEFAULT_TIMEOUT_MS`, 30 s; 0 disables) that raises a
normal catchable error instead of killing the instance.

## Errors

After a failed call, `bloomx_last_error(in, &line, &col)` returns the message
with the script position (either pointer may be NULL), `bloomx_error_code(in)`
returns the BloomX code such as `E300`, and `bloomx_last_abort_site(in)` names
the opcode handler for a memory-limit abort. A successful entry call clears the
previous message; a dead instance keeps its `E901` error until destroyed.

## Threads and fork

- One instance must not be used from two threads at once. Two instances on two
  threads are independent.
- If the host forks without libc's `pthread_atfork` handlers, call
  `bloomx_after_fork()` in the child before the first BloomX call. It is
  harmless and idempotent on a normal fork.

## Tests and examples

The embedding test programs in [`tools/`](../tools) are the working reference
for every rule above:

| File | Covers |
|---|---|
| `tools/embed_test.c` | create/load/call, values, errors, capabilities, lists/maps, hosts, limits |
| `tools/embed_threads_test.c` | two instances on two threads, interleavings |
| `tools/embed_limit_test.c` | time and memory limits, dead-instance behaviour |
| `tools/embed_abort_leak_test.c` | cleanup after a limit abort |
| `tools/embed_bench.c`, `tools/embedbench/` | call overhead benchmark |

Run them from `bloomx/` with `make test-embed` (plain build plus a
ThreadSanitizer build) or `make test-embed-asan` (AddressSanitizer +
UndefinedBehaviorSanitizer with leak detection).
