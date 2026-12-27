/*
 * bloomx/embed.h — embedding experiment: run BloomX scripts from a C host.
 *
 * An instance is one independent script world: its own globals, its own
 * loaded modules and its own error state.  A host creates an instance, loads
 * a script once, then calls script functions and reads/writes variables by
 * name as often as it likes.  Values cross the boundary with the same rules
 * as FFI (copy-in / copy-out of numbers, bools and strings; handles opaque).
 * Lists and maps cross as opaque BX_LIST / BX_MAP tokens: script values are
 * borrowed read-only views (O(1), nothing copied) and host-built containers
 * are deep-copied into the script when passed in (see below).
 *
 *   BloomXInstance *in = bloomx_create(NULL);
 *   bloomx_load_file(in, "game.bx");
 *   BxValue args[2] = { bxv_int(10), bxv_int(3) };
 *   BxValue ret;
 *   bloomx_call(in, "on_enemy_hit", 2, args, &ret);
 *   bloomx_destroy(in);
 *
 * Single-threaded: one instance must not be used from two threads at once.
 *
 * ── READ THIS: CAPABILITIES, LIMITS AND WHAT THEY DO NOT COVER ──────────
 * A new instance starts with NO capabilities (BX_CAP_NONE): io.* file builtins,
 * proc.run, net.*, top-level `foreign` blocks (in the main script, in eval()
 * and in imported files), and resonate/import of script files are denied until
 * the host grants the matching bits with bloomx_set_capabilities(), which must
 * be called before the first load/call.  A denied operation raises an ordinary
 * catchable runtime error (code "E300", message "capability denied: <what>
 * (<BX_CAP_X>)"); the instance stays usable.  Pure computation, host functions
 * registered with bloomx_register, sys.*, str.*, num.*, list.* and map.* do
 * not need a capability.
 *
 * A capability mask is a POLICY GATE inside the VM, NOT an OS sandbox.  It
 * keeps an embedded script from calling the gated builtins unless the host
 * allows them; it does not confine code that the host did grant or that runs
 * with the host's rights:
 *   - a granted host function or FFI call runs with the full rights of the
 *     host process (a granted FFI library can do anything the host can);
 *   - an imported .bx file is still read from whatever path the script names:
 *     there is no import root jail yet (see docs/archive/embedding/P1_PROPOSAL_FOR_AURA.md);
 *   - the process keeps the host user's OS rights; there is no seccomp,
 *     namespace or user separation.
 * Treat an embedded script as a program running with the full OS rights of
 * the host process.  See docs/archive/embedding/EMBEDDING_DIAGNOSIS_FOR_AURA.md, D1.
 *
 * Time and memory limits are a cooperative resource budget for well-behaved
 * scripts on top of that, not a security boundary:
 *   - Blocking work is bounded and reported (D2): sys.sleep is clamped to
 *     the remaining budget, proc.run's child (and its process group) is
 *     killed when the budget runs out, and a slow host callback / FFI call
 *     is reported as E901 as soon as it returns — the call no longer returns
 *     BX_OK.  One blocking call still overruns the budget by its own
 *     duration (it cannot be interrupted from inside).  Without a time
 *     limit, proc.run has a host-configurable default timeout (30 s; 0 = no
 *     timeout in the CLI).
 *   - A memory-limit abort inside proc.run kills the child's process group,
 *     closes the pipes and frees the capture buffers before the error
 *     unwinds (D4, fixed).
 */
#ifndef BLOOMX_EMBED_H
#define BLOOMX_EMBED_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BloomXInstance BloomXInstance;

/* Types of values that can cross the host boundary. */
typedef enum {
    BX_NONE = 0,
    BX_INT,      /* int64 */
    BX_FLOAT,    /* float64 */
    BX_BOOL,     /* 0 or 1 */
    BX_STR,      /* NUL-terminated string; handled by value (copied);
                    characters after the first NUL are dropped (D18)      */
    BX_HANDLE,   /* opaque 64-bit handle token; valid only in the instance
                    that created it, on whichever thread runs that instance */
    BX_LIST,     /* opaque 64-bit token for a list (v.h); see below           */
    BX_MAP       /* opaque 64-bit token for a map  (v.h); see below            */
} BxType;

/*
 * BX_LIST / BX_MAP values are 64-bit tokens into the per-instance scratch
 * table, never pointers into the script heap.  A token is only meaningful to
 * the instance that created it.  A token may be either
 *   - a read-only VIEW of a script list/map (returned by bloomx_call /
 *     bloomx_get / host-function arguments / nested container elements), or
 *   - a host-built container created with bloomx_list_new / bloomx_map_new
 *     and filled with bloomx_list_push / bloomx_map_set.
 * Both kinds are valid until the next API call on the instance that
 * invalidates scratch: bloomx_call, bloomx_load_source, bloomx_load_file,
 * bloomx_get, bloomx_set, bloomx_register and bloomx_set_limits (the
 * "entry" calls).  Accessors and builders do not invalidate anything, so a
 * view can be read element by element and a host-built container can be
 * filled across several calls.  After invalidation every token from the
 * previous scratch is stale: passing it back returns BX_ERR_ARGUMENT and
 * never reads freed memory.  A token from another instance is handled the
 * same way (BX_ERR_ARGUMENT).  An entry call that is rejected before it
 * runs (dead instance, unknown function or variable name, unreadable script
 * file, wrong arity, NULL arguments) does not touch the scratch, so tokens
 * stay valid across such a failure.  A bloomx_call / bloomx_set that fails
 * while converting its arguments (stale token, unsupported type, NULL string
 * pointer, memory limit) does invalidate.
 *
 * Wrong-type arguments (e.g. an int where a list is expected, a map token
 * where a list is expected, or a container used as a map key) return
 * BX_ERR_TYPE.  NULL pointer arguments and out-of-range indices / missing
 * map keys return BX_ERR_ARGUMENT.  A BX_STR whose v.s pointer is NULL is
 * BX_ERR_ARGUMENT everywhere (call, set, host-function return, builders).
 */
typedef struct {
    BxType type;
    union {
        int64_t     i;   /* BX_INT; also BX_BOOL as 0/1 */
        double      f;   /* BX_FLOAT */
        const char *s;   /* BX_STR: valid until the next API call on the instance */
        uint64_t    h;   /* BX_HANDLE, BX_LIST and BX_MAP token */
    } v;
} BxValue;

/* Status codes. */
#define BX_OK           0   /* success                                   */
#define BX_ERR_RUNTIME  1   /* script error (parse, compile or runtime)  */
#define BX_ERR_ARGUMENT 2   /* bad host argument: NULL, unknown name, ... */
#define BX_ERR_EXIT     3   /* script called exit(code) or `</>`         */
#define BX_ERR_TYPE     4   /* value type cannot cross the boundary      */
#define BX_ERR_LIMIT    5   /* limit hit: load/call kill the instance; bloomx_set
                               only rejects the value (see bloomx_set below)   */

/* Small constructors for host arguments. */
static inline BxValue bxv_none(void)              { BxValue b; b.type = BX_NONE;  b.v.i = 0;   return b; }
static inline BxValue bxv_int(int64_t i)          { BxValue b; b.type = BX_INT;   b.v.i = i;   return b; }
static inline BxValue bxv_float(double f)         { BxValue b; b.type = BX_FLOAT; b.v.f = f;   return b; }
static inline BxValue bxv_bool(int on)            { BxValue b; b.type = BX_BOOL;  b.v.i = on ? 1 : 0; return b; }
static inline BxValue bxv_str(const char *s)      { BxValue b; b.type = BX_STR;   b.v.s = s;   return b; }
static inline BxValue bxv_handle(uint64_t h)      { BxValue b; b.type = BX_HANDLE; b.v.h = h;  return b; }

/* Create / destroy an instance.  stdlib_dir is the PARENT directory of the
   BloomX stdlib — the directory that CONTAINS `stdlib/` (e.g. ".../bloomx"),
   NOT ".../stdlib" itself; the resolver tries <dir>/stdlib/<name>.bx.  NULL
   uses $BLOOMX_STDLIB (same rule), else none (only built-ins and explicit
   file paths).  Passing ".../stdlib" makes `resonate math` fail unless the
   process happens to run in a directory that has stdlib/ below it (D14). */
BloomXInstance *bloomx_create(const char *stdlib_dir);
/* Frees the instance.  Calling it twice on the same pointer (or on NULL) is
   a safe no-op.  Destroying an instance another thread is still using is a
   bug, as with any C object. */
void            bloomx_destroy(BloomXInstance *in);

/* Load a script file, or a source string.  The script runs once in the
   instance's global scope; its functions and variables stay available.
   `name` is reserved and currently ignored (diagnostics carry no script
   name, and a failed open/read reports no line or column). */
int bloomx_load_file  (BloomXInstance *in, const char *path);
int bloomx_load_source(BloomXInstance *in, const char *source, const char *name);

/* Call a function defined by the loaded script.  ret may be NULL if the
   result is not needed.  A string in *ret stays valid until the next API
   call on the instance; a list/map result is returned as a read-only
   BX_LIST/BX_MAP view token (O(1), nothing copied) valid for the same
   period.  Supported result types: none, int, float, bool, str, handle,
   list, map; a script function result is still rejected with BX_ERR_TYPE.
   This is an entry call: arguments are converted (objects copied) first,
   then the instance's previous scratch is invalidated, then the result view
   is created. */
int bloomx_call(BloomXInstance *in, const char *name,
                int argc, const BxValue *argv, BxValue *ret);

/* Execution limits (time since round 1, memory since round 4).

   NOT A SECURITY SANDBOX.  The limits are a cooperative resource budget for
   well-behaved scripts: they bound resource use, they do not confine code.
   What a script may call is decided by the capability mask (default none,
   D1); see the note above bloomx_set_capabilities() and the top of this
   file.  Blocking calls are bounded and reported since D2.

   Time:   a time limit uses one process-wide watchdog thread, started on
           the first limited call of the process (unlimited instances never
           start it).  The thread is detached and lives for the rest of the
           process; it only sleeps until the next deadline and sets stop
           bytes, so it costs nothing between calls (D15).  A budget large
           enough to overflow the monotonic deadline (about 584 years) is
           refused by bloomx_set_limits with BX_ERR_ARGUMENT (D20).
           time_ms == 0 means no time limit.  The budget applies to each
           outermost load/call.  Operations that can block (sys.sleep,
           proc.run, OP_READ, io.* file calls, net.* calls, host functions,
           FFI calls) re-check the budget when they return and end the call
           with BX_ERR_LIMIT if it ran out — the overrun is the duration of
           that one call.  sys.sleep is clamped to the remaining budget and
           proc.run's child is killed with its process group when the budget
           runs out (D2).
   Memory: mem_bytes == 0 selects the automatic default (64 MiB of script
           memory per instance), BX_MEM_UNLIMITED opts out, any other value
           is a manual budget in bytes.  A fresh instance starts with the
           automatic 64 MiB limit even if bloomx_set_limits is never called.
           The budget is on live script memory held by the instance (values,
           strings, lists, maps, closures, compile output) across all calls.
           Counted as of D7: the net.* socket table and its per-socket
           buffers (receive buffer/frame, pending frames, outgoing and
           incoming package arrays and payloads, transfer bitmaps) and the
           net.send_file read buffer, so net.* traffic is bounded by the same
           budget as script values.  Counted as of F3: the FFI copy-in
           buffers made for a foreign call (string arguments over 127 bytes
           and `in` list arguments over 128 bytes, at most one per argument,
           charged before C runs and released when the call returns or
           aborts).
           NOT counted: FFI native memory — FfiFunc blocks and the FFI handle
           table, whose growth is capped at 16384 slots (384 KiB per
           instance; creating more live handles is an ordinary runtime error)
           — host memory (including embed scratch, memo arrays and call-cache
           name strings), the VM object, JIT/SJIT code buffers, profiler
           arrays, bxcache buffers, and small transient net.* scratch buffers
           used only during one call (frame send buffer, package/missing
           lists).  String literals and interned names (identifiers, chunk
           names) belong to the instance: they are charged while it is alive
           and freed when it is destroyed (D6).  Literals interned outside an
           embedded instance (the CLI, host-side compiles) stay alive for the
           process lifetime.  An allocation that would cross the budget fails
           before allocating, so a script cannot hold more counted memory
           than the budget.  When an E901 abort fires inside JIT-compiled
           function code, the owned string slots of the active native frames
           are released before the error propagates, so the dead instance
           does not strand strings in host memory (D5).
   Call bloomx_set_limits() before the first bloomx_load_source /
   bloomx_load_file / bloomx_call on the instance: compiled code for an
   unlimited-time instance has no limit checkpoints, so the call is rejected
   with BX_ERR_ARGUMENT once the instance has started.
   A memory budget cannot be applied retroactively: if values, host-built
   containers or host functions were stored while the instance had no memory
   budget (BX_MEM_UNLIMITED), bloomx_set_limits refuses to switch to a
   limited budget (BX_ERR_ARGUMENT, the instance is unchanged); use a fresh
   instance and set the limit first (D9).
   When either limit is exceeded the uncatchable error E901 ends that call,
   returns BX_ERR_LIMIT, and marks the instance dead: every later
   bloomx_call / load on it returns BX_ERR_LIMIT until bloomx_destroy().  A
   second instance is unaffected.  Script try/catch cannot catch E901.  A
   host function that calls back into the same instance and ignores the
   BX_ERR_LIMIT it gets cannot let the dead instance continue: the outer call
   also ends with BX_ERR_LIMIT — also when mem_bytes == BX_MEM_UNLIMITED
   (time-only limits), where this rule was previously broken (D3, fixed). */
typedef struct {
    uint64_t time_ms;    /* wall-clock budget per outermost load/call; 0 = none */
    uint64_t mem_bytes;  /* 0 = 64 MiB auto, BX_MEM_UNLIMITED = none, else bytes */
} BxLimits;

/* Sentinel for BxLimits.mem_bytes: no memory limit for this instance. */
#define BX_MEM_UNLIMITED ((uint64_t)-1)

int bloomx_set_limits(BloomXInstance *in, const BxLimits *lim);

/* Default timeout for proc.run() on this instance (D2), in milliseconds.
   A new instance starts with BX_PROC_DEFAULT_TIMEOUT_MS (30 s) so a child
   that never exits cannot hang an embedded call forever; pass 0 to wait for
   the child as long as it runs (the CLI is not an embedded instance and
   waits without a timeout).  When a time limit is active too, proc.run() is
   bounded by the remaining budget; when the budget runs out first the child
   is killed and the call ends with the uncatchable BX_ERR_LIMIT / E901.
   When this timeout or the no-limit default fires first, the child's process
   group is killed, reaped, and proc.run() raises a normal catchable runtime
   error ("... timed out after N ms") — the instance stays usable.
   bloomx_set_proc_timeout() may be called before the first load/call or
   between calls; it is refused (BX_ERR_ARGUMENT) while the instance is
   running. */
#define BX_PROC_DEFAULT_TIMEOUT_MS 30000ULL
int bloomx_set_proc_timeout(BloomXInstance *in, uint64_t timeout_ms);
uint64_t bloomx_proc_timeout(const BloomXInstance *in);

/* ── Capabilities (D1) ──────────────────────────────────────────────────────
   A policy gate inside the VM, not an OS sandbox (see the top of this file).
   A new instance starts with BX_CAP_NONE and grants nothing until the host
   calls bloomx_set_capabilities().

   BX_CAP_IO      io.read_file, io.write_file, io.exists, io.delete_file,
                  io.append_file
   BX_CAP_PROC    proc.run
   BX_CAP_NET     every net.* builtin (net.tcp, net.bind, net.listen,
                  net.accept, net.connect, net.send, net.recv, net.close,
                  net.settimeout, net.setheartbeat, net.flush, net.send_file,
                  net.recv_file, net.local_port, net.chunk, net.negotiate and
                  the net.test_* builtins).  net.send_file and net.recv_file
                  also need BX_CAP_IO because they open a caller-supplied
                  path for reading/writing; without it they are denied with
                  "capability denied: net.send_file (BX_CAP_IO)" (same for
                  net.recv_file) and no file is opened.
   BX_CAP_FFI     top-level `foreign` blocks in the main script, in eval()
                  and in files loaded by resonate/import
   BX_CAP_IMPORT  resonate / import of script files (including stdlib
                  modules); the engine's own list helper preload is not gated

   A denied builtin raises a catchable runtime error (BX_ERR_RUNTIME, code
   "E300", message "capability denied: <what> (<BX_CAP_X>)"); a denied
   `foreign` declaration fails compile/load with a message naming
   BX_CAP_FFI.  In both cases the instance stays usable. */
typedef enum {
    BX_CAP_IO     = 1u << 0,
    BX_CAP_PROC   = 1u << 1,
    BX_CAP_NET    = 1u << 2,
    BX_CAP_FFI    = 1u << 3,
    BX_CAP_IMPORT = 1u << 4
} BxCapability;

#define BX_CAP_NONE 0u
#define BX_CAP_ALL  (BX_CAP_IO | BX_CAP_PROC | BX_CAP_NET | BX_CAP_FFI | BX_CAP_IMPORT)

/* Set the capability mask of an instance.  Must be called before the first
   bloomx_load_* / bloomx_call / bloomx_eval on the instance and while it is
   not running; afterwards, or if in is NULL or caps contains bits outside
   BX_CAP_ALL, it returns BX_ERR_ARGUMENT and leaves the instance unchanged.
   On success returns BX_OK (an instance created without a call to this
   function has BX_CAP_NONE). */
int bloomx_set_capabilities(BloomXInstance *in, unsigned caps);

/* Current capability mask of the instance; 0 if in is NULL. */
unsigned bloomx_capabilities(const BloomXInstance *in);

/* Fork safety: call in a forked child before the first BloomX call when the
   host forked without libc's pthread_atfork handlers (raw syscalls, custom
   runtimes).  Harmless and idempotent on a normal fork. */
void bloomx_after_fork(void);

/* Read / write a global variable of the instance.  bloomx_get invalidates
   the instance's scratch before returning (a list/map variable comes back as
   a fresh read-only view). */
int bloomx_get(BloomXInstance *in, const char *name, BxValue *out);
/* Store a value into the instance's globals (copy in; strings and host-built
   lists/maps are deep-copied, views are cloned with value semantics).  The
   instance's previous scratch is invalidated after the copy.  A stale/foreign
   list/map token returns BX_ERR_ARGUMENT; other unsupported types BX_ERR_TYPE.
   The stored memory counts against the instance's memory budget.
   If the value does not fit, BX_ERR_LIMIT is returned with error code E901
   and "memory limit exceeded (N bytes)"; nothing was changed and the
   instance stays usable (it is NOT marked dead).  Exception: when called
   from a host function while this same instance's script is running, the
   miss is the script's own uncatchable limit error and ends the running
   call.  bloomx_get/bloomx_set still work on an instance that was already
   killed by a limit (as long as the value fits the budget). */
int bloomx_set(BloomXInstance *in, const char *name, const BxValue *val);

/* ── Lists and maps across the boundary (round 4, item 3) ────────────────────
 *
 * Views: a script list/map reaches the host as a read-only BX_LIST/BX_MAP
 * token (v.h).  Reads are O(1) and copy nothing.  Views are valid until the
 * next entry call on the instance (see BX_LIST/BX_MAP above).
 *
 *   bloomx_list_len     length of a list (view or host-built)
 *   bloomx_list_get     element by index (negative / out-of-range: BX_ERR_ARGUMENT)
 *   bloomx_map_len      number of entries in a map
 *   bloomx_map_get      value for a key (missing key: BX_ERR_ARGUMENT, message
 *                       "no such key ...")
 *   bloomx_map_key_at   key at insertion-order position `index`
 *                       (negative / out-of-range: BX_ERR_ARGUMENT)
 *
 * Negative indices are rejected by both indexed accessors (BX_ERR_ARGUMENT);
 * unlike script `xs[-1]` / `m[-1]`, the host API counts from 0 only.
 *
 * Element / key conversion:
 *   - none, int, float, bool, handle: by value
 *   - str: BX_STR pointing at the script string's characters (or at the
 *     host-built key string inside the scratch).  The pointer is valid while
 *     the view/scratch is alive, i.e. until the next entry call; it is not
 *     copied into a shared return buffer, so several elements/keys can be
 *     read and used at once.
 *   - nested list/map: returned as a new BX_LIST/BX_MAP token in the same
 *     scratch (still valid until the next entry call)
 *   - function/ref values inside a container: BX_ERR_TYPE
 *
 * Map keys are scalars only: none, int, float, bool or str.  BloomX maps
 * store string keys, so a non-str scalar key is converted with the script's
 * display rules (int -> "42", float -> "1.5" / "10.0", bool -> "true" /
 * "false", none -> "none"); str keys are used as-is.  A handle or container
 * key returns BX_ERR_TYPE.  bloomx_map_get applies the same conversion, and
 * bloomx_map_key_at returns BX_STR (every script map key is a string).
 *
 * NOTE — an integer key is a KEY, not a position.  The script's `m[42]`
 * is positional (it returns the KEY at insertion-order position 42, see
 * bloomx_map_key_at), but the host API has no positional lookup by integer:
 * bloomx_map_get(m, bxv_int(42)) looks up the entry whose string key is
 * "42" (the same entry as script `m["42"]` or bloomx_map_get(m,
 * bxv_str("42"))), and returns BX_ERR_ARGUMENT ("no such key") when no such
 * entry exists.  Use bloomx_map_key_at(m, 42, &k) to get the key at a
 * position and then bloomx_map_get(m, k, &v) to read its value.  The same
 * rule applies to bloomx_map_set: key bxv_int(42) and key bxv_str("42")
 * name the same entry.
 *
 * Builders: host -> script scratch.  They create and fill host-built
 * containers held in the instance's scratch (charged to the instance's
 * memory budget).  Items/keys may be scalars, BX_STR (copied), BX_HANDLE, or
 * a BX_LIST/BX_MAP token from the same instance's scratch (nested containers,
 * including pushing a container into itself, which builds a cycle that the
 * host can read back through the accessors).  Passing a host-built container
 * to bloomx_call / bloomx_set / a host-function return deep-copies it into
 * fresh script values; a shared child stays shared in the copy.  Script
 * containers are values (a script cannot build a cycle), so a cycle in the
 * host-built graph is rejected with BX_ERR_ARGUMENT ("cyclic list/map") and
 * nothing is passed in; a chain of more than 1001 containers (more than 1000
 * nested below the root) is rejected the same way — chains of 999, 1000 and
 * 1001 containers are accepted (D17).  A failed call/set/host-function return does not
 * kill the instance.  A host-built container is independent of the script
 * copy: the script may mutate its copy without changing the host-built
 * scratch.
 *
 * Read-only v1: calling bloomx_list_push / bloomx_map_set on a view returned
 * by the script fails with BX_ERR_TYPE ("read-only").  Mutating a host-built
 * container is fine; items already pushed stay valid if a later push fails.
 *
 * Memory limit: builders run with the instance's memory accounting.  A
 * budget miss is soft (the same rule as bloomx_set): BX_ERR_LIMIT with code
 * E901 is returned, nothing is stored for the failed push/set, earlier
 * pushes remain valid, and the instance is NOT marked dead when called from
 * host code outside that instance's script.  Inside a host function of the
 * same instance while its script is running, the miss is that script's own
 * uncatchable limit error, as with bloomx_set.  Budget misses during
 * argument/value deep copies follow the normal call/set rules.
 */
int bloomx_list_new (BloomXInstance *in, BxValue *out_list);
int bloomx_list_push(BloomXInstance *in, BxValue list, BxValue item);
int bloomx_list_len (BloomXInstance *in, BxValue list, int64_t *out_len);
int bloomx_list_get (BloomXInstance *in, BxValue list, int64_t index, BxValue *out);

int bloomx_map_new   (BloomXInstance *in, BxValue *out_map);
int bloomx_map_set   (BloomXInstance *in, BxValue map, BxValue key, BxValue item);
int bloomx_map_len   (BloomXInstance *in, BxValue map, int64_t *out_len);
int bloomx_map_get   (BloomXInstance *in, BxValue map, BxValue key, BxValue *out);
int bloomx_map_key_at(BloomXInstance *in, BxValue map, int64_t index, BxValue *out);

/* Register a C function the loaded script can call like any BloomX function.
   The script passes values that cross the boundary (none, int, float, bool,
   str, handle, and read-only list/map views); *ret receives the result (set
   it to bxv_none() for none).  A list/map returned from the callback (a
   passed-through view or a host-built container) is copied into the script
   return value; a cyclic / too-deeply-nested host-built container is a
   catchable script error raised by the call.
   Return 0 on success.  To fail, call bloomx_error() and return its value:
   the script then gets a normal, catchable runtime error with that message.

   The callback may call bloomx_call / bloomx_get / bloomx_set / bloomx_error
   on the same instance (re-entrant).  Registering an existing name replaces
   it.  BloomX code never sees the C pointer, only a function value.
   D19: `name` must be a valid BloomX identifier ([A-Za-z_][A-Za-z0-9_]*);
   any other name (empty, spaces, dots, control characters, leading digit) is
   rejected with BX_ERR_ARGUMENT and nothing is registered.  A keyword or a
   builtin name is accepted by the identifier check but cannot be referenced
   from a script; the host replaces such a binding only if it was a builtin
   that would otherwise win. */
typedef int (*BxHostFn)(BloomXInstance *in, void *userdata,
                        int argc, const BxValue *argv, BxValue *ret);

int bloomx_register(BloomXInstance *in, const char *name,
                    BxHostFn fn, void *userdata);
/* Record a catchable error for the host-function call in progress and return
   the value the callback should return.  On a dead instance (limit already
   hit) this is a no-op: the instance keeps its recorded E901 limit error
   (D13). */
int bloomx_error(BloomXInstance *in, const char *message);

/* Error details of the last failed call.  Empty ("") when none: the outermost
   bloomx_call / load, and every successful bloomx_get / bloomx_set /
   accessor / builder / register call, clear the previous failure's message
   (D11); an early NULL-argument rejection with a non-NULL instance records
   an "argument is NULL" style message instead of keeping the old one.  A
   dead instance keeps its limit error (E901 and the original message) until
   bloomx_destroy().  line/col may be NULL. */
const char *bloomx_last_error(const BloomXInstance *in, int *line, int *col);
/* Round 4, item F: opcode handler whose cleanup guard caught the most recent
   memory-limit (E901) abort during this instance's last load/call/set, e.g.
   "OP_STR_UPPER", "OP_IMPORT" or "OP_ADD".  Returns "" when the last recorded
   limit failure did not go through a guarded opcode handler (for example a
   time-limit stop, or an abort while operands were still being built) and
   NULL for a NULL instance.  The string lives in the instance; it is cleared
   at the start of every embed entry. */
const char *bloomx_last_abort_site(const BloomXInstance *in);
const char *bloomx_error_code(const BloomXInstance *in);
/* Exit status requested by the script when the last result was BX_ERR_EXIT. */
int         bloomx_exit_code(const BloomXInstance *in);

#ifdef __cplusplus
}
#endif

#endif /* BLOOMX_EMBED_H */
