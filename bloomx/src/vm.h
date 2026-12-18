/*
 * bloomx/vm.h
 * Stage 11: v1.0.0 — Bytecode VM
 */

#ifndef VM_H
#define VM_H

#include <stdint.h>
#include <stdio.h>
#include <setjmp.h>

#include "value.h"
#include "env.h"
#include "parser.h"
#include "error.h"

/* Compile-time switch for the direct-slot variable fast path (mirrors
   BLOOMX_JIT_FASTPATH).  Set to 0 to compile every variable access through
   the name-based opcodes while keeping the declare-before-use checks; used
   for differential testing (make test-slot-diff). */
#ifndef BLOOMX_SLOT_FASTPATH
#define BLOOMX_SLOT_FASTPATH 1
#endif

/* Diagnostic build switch (not used by the normal build): when set to 1,
   the VM counts executed variable accesses per path (slot hit, slot
   validation fallback, name-based OP_GET/OP_SET) and prints one
   "slot-stats" line to stderr at process exit.  Used only to measure how
   often the fast path actually fires. */
#ifndef BLOOMX_SLOT_STATS
#define BLOOMX_SLOT_STATS 0
#endif

/* ── stdlib path override (set from BLOOMX_STDLIB env var in main.c) ─────────── */
extern char *g_bloomx_stdlib_path;

/* ── Opcodes ─────────────────────────────────────────────────────────────────── */
typedef enum {
    /* Constants / literals */
    OP_CONST,           /* u8: const_idx — push constant pool entry        */
    OP_CLOSURE,         /* u8: const_idx — push function constant capturing current env */
    OP_TRUE,            /* push true                                        */
    OP_FALSE,           /* push false                                       */
    OP_NONE,            /* push none                                        */

    /* Stack ops */
    OP_POP,             /* discard top                                      */
    OP_DUP,             /* duplicate top                                    */
    OP_DUP2,            /* duplicate top two: [a, b] -> [a, b, a, b]        */
    OP_TO_BOOL,         /* convert top to bool in-place                     */

    /* Variables (all use u8: name_idx into the chunk's name pool) */
    OP_DEFINE,          /* pop → let  (always current scope)                */
    OP_SET,             /* pop → =    (walks scope chain)                   */
    OP_GET,             /* push value of variable                           */
    OP_IS_SET_LOCAL,    /* u8: name_idx — push bool if bound in current env */

    /* Direct-slot fast path (emitted only when BLOOMX_SLOT_FASTPATH and the
       compiler proved the binding's scope depth + creation ordinal).  Each
       is validated at runtime against the live env (depth, ordinal, key
       string) and falls back to the name-based instruction on any mismatch. */
    OP_GET_SLOT,        /* u8 depth, u8 ordinal, u8 name_idx — push value   */
    OP_SET_SLOT,        /* u8 depth, u8 ordinal, u8 name_idx — pop, assign  */
    OP_APPEND,          /* u8 name_idx — s = s + R: pop R, pop old s, append
                           in place when the buffer is unshared, push result */
    OP_APPEND_SLOT,     /* u8 depth, u8 ordinal, u8 name_idx — slot form    */

    /* Arithmetic */
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD,

    /* Comparison (pop two, push bool) */
    OP_EQ, OP_NEQ, OP_LT, OP_GT, OP_LTE, OP_GTE,
    OP_CASE_EQ,         /* switch/case equality: different types compare false */

    /* Logical (unary) */
    OP_NOT, OP_NEG,

    /* String concat (pop two strings, push result) */
    OP_CAT,

    /* Control flow (u16: byte offset from the instruction AFTER the operand) */
    OP_JMP,             /* unconditional forward jump                       */
    OP_LOOP,            /* unconditional backward jump (offset counted back)*/
    OP_JMP_FALSE,       /* pop, jump forward if falsy                       */
    OP_JMP_TRUE,        /* pop, jump forward if truthy                      */

    /* Functions */
    OP_CALL,            /* u8: argc  — call function                        */
    OP_RETURN,          /* return top of stack from function                */
    OP_RETURN_NONE,     /* return none from function (no value on stack)    */

    /* I/O */
    OP_PRINT,           /* pop and print value followed by a newline        */
    OP_PRINT_INLINE,    /* pop and print value without a newline (write args) */
    OP_READ,            /* pop prompt str, read line from stdin, push str   */

    OP_EXIT,            /* terminate execution immediately                  */

    /* Lists */
    OP_MAKE_LIST,       /* u8: count — pop N items, push list               */
    OP_MAKE_MAP,        /* u8: count — pop N key/val pairs, push map        */
    OP_GET_INDEX,       /* pop idx, pop list, push list[idx]                */
    OP_GET_INDEX_VAR,   /* u8: name_idx — pop idx, borrow variable, push var[idx] */
    OP_INDEX_ASSIGN,    /* u8: name_idx — pop val, pop idx, var[idx] = val  */
    OP_PUSH_LIST,       /* u8: name_idx — pop val, append to list var       */
    OP_LIST_POP,        /* u8: name_idx — remove+return last item           */
    OP_LIST_FIRST,      /* pop list, push first item                        */
    OP_LIST_LAST,       /* pop list, push last item                         */
    OP_LIST_SORT,       /* u8: name_idx — sort list in place (none)       */
    OP_LIST_SLICE,      /* pop end, pop start, pop list -> sliced list      */
    OP_LIST_MERGE,      /* pop list_b, pop list_a, push merged list        */

    /* Map mutation guard */
    OP_MAP_GEN_SNAP,    /* pop value, push its gen field (0 if not map)     */
    OP_MAP_GEN_CHECK,   /* pop gen_snapshot, pop value, error if gen differs */
    OP_MAP_GEN_SNAP_VAR,  /* u8: name_idx — push gen of variable map, or -1 */
    OP_MAP_GEN_CHECK_VAR, /* u8 var_idx, u8 snap_idx — error if var's map gen changed */

    OP_MAP_GET,         /* pop key(str), pop map, push val/none             */
    OP_MAP_HAS,         /* pop key(str), pop map, push bool                 */
    OP_MAP_DEL,         /* pop key(str), pop map, delete key                */
    OP_MAP_DEL_VAR,     /* u8: name_idx — pop key, delete from map variable */
    OP_MAP_KEYS,        /* pop map, push list of key strings                */
    OP_MAP_VALS,        /* pop map, push list of values                     */
    OP_MAP_LEN,         /* pop map, push int len                            */
    OP_MAP_MERGE,       /* pop map_b, pop map_a, push merged new map       */

    /* Scope management */
    OP_PUSH_SCOPE,      /* create a new child Env                           */
    OP_POP_SCOPE,       /* return to parent Env                             */

    /* Built-in shortcuts */
    OP_LEN,             /* pop list/str, push len                           */
    OP_LEN_VAR,         /* u8: name_idx — push len of variable without clone */
    OP_STR_BYTES,       /* pop str, push byte length (str.bytes)            */
    OP_TYPE_OF_VAR,     /* u8: name_idx — push type name of variable        */
    OP_STR_CONV,        /* pop, push str(v)                                 */
    OP_INT_CONV,        /* pop, push int(v)                                 */
    OP_FLOAT_CONV,      /* pop, push float(v)                               */
    OP_TYPE_OF,         /* pop, push type name as string                    */
    OP_IN,              /* pop list, pop item, push bool (item in list)     */
    OP_PROBE,           /* u8: name_idx — print [name : type] = value       */
    OP_PROBE_SCOPE,     /* dump current scope                               */

    /* String helpers */
    OP_STR_UPPER,       /* pop str, push upper(str)                         */
    OP_STR_LOWER,       /* pop str, push lower(str)                         */
    OP_STR_CHAR,        /* pop idx (int), pop str, push str[idx] as 1-char  */
    OP_STR_SPLIT,       /* pop delim (str), pop str, push list of segments  */
    OP_STR_HAS,         /* pop sub, pop str, push bool                      */
    OP_STR_TRIM,        /* pop str, push trimmed str                        */
    OP_STR_REPLACE,     /* pop new, pop old, pop str, push replaced str     */
    OP_STR_STARTS_WITH, /* pop prefix, pop str, push bool                   */
    OP_STR_ENDS_WITH,   /* pop suffix, pop str, push bool                   */
    OP_STR_INDEX,       /* pop sub, pop str, push int index or -1           */
    OP_STR_JOIN,        /* pop sep (str), pop list, push joined str         */
    OP_STR_REPEAT,      /* pop n, pop str, push repeated string             */

    /* Math functions */
    OP_SQRT,
    OP_POW,
    OP_ABS,
    OP_FLOOR,
    OP_CEIL,
    OP_NUM_ROUND,       /* pop, push round(v) as int                        */
    OP_NUM_RAND,        /* push random float 0.0–1.0                        */
    OP_NUM_LOG,         /* pop float, push ln(x)                            */
    OP_NUM_EXP,         /* pop float, push e^x                              */
    OP_NUM_SIGMOID,     /* pop float, push sigmoid(x)                       */
    OP_NUM_TANH,        /* pop float, push tanh(x)                          */
    OP_NUM_RELU,        /* pop float, push relu(x)                          */

    /* Stage 5 stdlib */
    OP_TIME,            /* push current time as float                       */
    OP_READ_FILE,       /* pop path, push file contents as str              */
    OP_WRITE_FILE,      /* pop data, pop path, write file                   */
    OP_IO_EXISTS,       /* pop path, push bool                              */
    OP_IO_DELETE,       /* pop path, delete file, push bool                 */
    OP_APPEND_FILE,     /* pop data, pop path, append to file               */

    /* Stage 12 sys builtins */
    OP_SYS_MEM_FREE,    /* push free RAM in MB as int                       */
    OP_SYS_SLEEP,       /* pop ms, sleep for milliseconds                   */
    OP_SYS_CPU_COUNT,   /* push number of logical CPU cores                 */
    OP_SYS_TIME_MS,     /* push monotonic time in milliseconds              */
    OP_SYS_ARGS,        /* push script argv as list                         */

    /* Stage 13 error handling */
    OP_TRY,             /* u16: catch_offset — push try frame, jump to catch on error */
    OP_POP_TRY,         /* pop try frame (when try block completes normally) */
    OP_ASSERT,          /* pop msg, pop cond — raise error if cond is falsy */
    OP_ASSERT_CMP,      /* pop msg, cond, right, left ([left, right, cond, msg]) — raise error with left/right values */
    OP_NULLISH,         /* pop left, pop right — push left if not none, else right */
    OP_SWAP,            /* pop var2, pop var1 — swap their values in env */
    OP_THROTTLE,        /* yield/sleep briefly to prevent CPU hogging      */

    /* Stage 6 modules */
    OP_IMPORT,          /* u8: const_idx (path string) — load+exec module   */
    OP_SELECTIVE_IMPORT,/* u8 path, u8 count, count*u8 name const indices   */

    /* Help */
    OP_HELP,            /* pop value, print help, push none                 */

    OP_EVAL,            /* pop source str, eval in current env, push result */

    /* JSON (scalar backend in json.c) */
    OP_JSON_PARSE,      /* pop strict, pop text str, push parsed value       */
    OP_JSON_STRINGIFY,  /* pop value, push JSON text string                  */
    OP_JSON_STRINGIFY_VAR, /* operand: name idx; stringify variable in place  */

    OP_PUSH_INTO,       /* pop target and value(s), push to target          */

    OP_HALT,            /* end execution                                    */

    /* Loop control — compile-time only; patched to OP_JMP at codegen */
    OP_BREAK,
    OP_CONTINUE,

    OP_LIST_POP_STACK,  /* pop list from stack, remove+return last item     */
    OP_LIST_SORT_STACK, /* pop list from stack, sort in-place, push none    */

    /* Networking (net.c; blocking TCP with the framed packet layer) */
    OP_NET_TCP,          /* () -> handle                                      */
    OP_NET_BIND,         /* u8 argc (2|3): (host,port) or (sock,host,port)    */
    OP_NET_LISTEN,       /* (sock, backlog) -> none                           */
    OP_NET_ACCEPT,       /* (sock) -> connected handle                        */
    OP_NET_CONNECT,      /* (host, port, force_size) -> handle                */
    OP_NET_SEND,         /* (sock, str) -> bytes queued                       */
    OP_NET_RECV,         /* (sock, max_bytes) -> str | "" timeout | none EOF  */
    OP_NET_CLOSE,        /* (sock) -> none                                    */
    OP_NET_SETTIMEOUT,   /* (sock, seconds) -> none                           */
    OP_NET_SETHEARTBEAT, /* (sock, seconds) -> none                           */
    OP_NET_FLUSH,        /* (sock) -> none                                    */
    OP_NET_SEND_FILE,    /* (sock, path) -> bytes sent                        */
    OP_NET_RECV_FILE,    /* (sock, path) -> #{"name": str, "bytes": int}      */
    OP_NET_LOCAL_PORT,   /* (sock) -> int                                     */
    OP_NET_CHUNK,        /* (sock) -> negotiated chunk size, 0 if not connected */
    OP_NET_NEGOTIATE,    /* (list_a, list_b) -> largest common size or 0      */
    OP_NET_TEST_DROP,    /* (sock, n) -> none   (test hook)                   */
    OP_NET_TEST_DUP,     /* (sock, n) -> none   (test hook)                   */
    OP_NET_TEST_FD,      /* (sock) -> int       (test hook)                   */
    OP_NET_TEST_RAW,     /* (sock, type, tag, next_tag, length, payload)      */
    OP_NET_TEST_LEGACY,  /* (sock, on) -> none  (legacy DATA/DATA_ACK mode)   */

    /* Nested / computed index assignment: obj[a][b] = val */
    OP_INDEX_ASSIGN_PATH,       /* u8: name_idx, u8: depth — pop val, pop depth indices (outer first), assign var[..][..] = val */
    OP_INDEX_ASSIGN_PATH_STACK, /* u8: depth — pop val, pop depth indices (outer first), pop base, assign base[..][..] = val */

    /* JIT fast path for a pure math expression: try the native runner for the
       attached expression; on success push the result and skip the fallback
       bytecode that follows, on a genuine runtime error raise it, and on
       "not handled" (unsupported / missing / non-numeric) run the fallback
       bytecode, which is the ordinary VM code for the same expression. */
    OP_JIT_TRY,                 /* u8: runner index, u16: fallback offset       */

    /* JIT fast path for a whole `cycle while` loop: try the attached loop
       runner; on success skip the ordinary loop bytecode that follows, on a
       runtime error raise the native message/line, otherwise run the fallback
       bytecode (which is the unchanged ordinary loop). */
    OP_JIT_LOOP,                /* u8: loop runner index, u16: fallback offset  */

    OP__COUNT            /* number of opcodes (not an instruction)            */
} OpCode;

/* ── Chunk ───────────────────────────────────────────────────────────────────── */
struct Chunk {
    uint8_t *code;
    int      count;
    int      capacity;
    int     *lines;
    int     *cols;      /* source column per bytecode byte (parallel to lines) */

    BloomValue *consts;
    int         const_count;
    int         const_cap;

    char      **names;
    int         name_count;
    int         name_cap;

    /* Opt 5: hashed name pool (open addressing; no deletions). */
    int        *name_hash;     /* stores (name_idx + 1), or -1 for empty */
    int         name_hash_cap; /* power-of-two */
    int         refcount;      /* >0 for heap-owned function chunks */

    /* JIT runners attached to OP_JIT_TRY instructions (owned by the chunk;
       stored as void* to keep this header free of the JIT headers). */
    void      **runners;
    int         runner_count;
    int         runner_cap;

    /* Whole-loop JIT runners attached to OP_JIT_LOOP instructions (owned by
       the chunk, freed with jit_loop_runner_free). */
    void      **loop_runners;
    int         loop_runner_count;
    int         loop_runner_cap;
};

/* ── Call frame ──────────────────────────────────────────────────────────────── */
#define STACK_MAX  8192
#define FRAMES_MAX 4096

typedef struct {
    Chunk   *chunk;
    uint8_t *ip;
    Env     *return_env;   /* caller env to restore on return           */
    Env     *env_parent;   /* lexical parent of this call's env         */
    int      owns_chunk;   /* frame holds a chunk reference to release */
} CallFrame;

/* ── VM ──────────────────────────────────────────────────────────────────────── */
struct VM {
    BloomValue  stack[STACK_MAX];
    BloomValue *stack_top;

    CallFrame   frames[FRAMES_MAX];
    int         frame_count;
    int         call_depth;

    Env        *env;
    jmp_buf     try_jmps[16];
    ErrorGuard  try_guards[16];
    int         try_ips[16];
    int         try_frames[16];       /* frame index active at OP_TRY        */
    Env        *try_envs[16];         /* scope active at OP_TRY             */
    BloomValue *try_stack_tops[16];   /* value stack top at OP_TRY          */
    int         try_depth;
    char      **script_args;
    int         script_argc;
    char       *script_dir;  /* directory of the currently executing script */
    char      **source_lines; /* source code lines for error reporting */
    int         source_line_count;

    /* B1: reusable scope pool.  A scope that is popped while exclusive and
       empty is parked here and handed out again by the next PUSH_SCOPE, so
       per-iteration body/branch scopes cost no allocation.  Pooled envs are
       detached (parent == NULL) and unreachable from any live chain. */
    Env        *scope_pool[16];
    int         scope_pool_count;

    /* Profiler (--profile).  The frame arrays are allocated only while
       profiling is on; they are NULL otherwise. */
    int         profiling;
    uint64_t   *prof_frame_start;
    uint64_t   *prof_frame_child;
    int        *prof_frame_slot;
};

/* ── Chunk API ───────────────────────────────────────────────────────────────── */
void chunk_init (Chunk *c);
void chunk_free (Chunk *c);
int  chunk_add_const(Chunk *c, BloomValue v);
int  chunk_add_name (Chunk *c, const char *name);
void chunk_emit     (Chunk *c, uint8_t byte, int line);
void chunk_emit_col (Chunk *c, uint8_t byte, int line, int col);
int  chunk_add_runner(Chunk *c, void *runner);   /* -1 if full */
int  chunk_add_loop_runner(Chunk *c, void *runner); /* -1 if full */

/* ── Compiler + VM API ───────────────────────────────────────────────────────── */
int compile_ast(ASTNode *ast, Chunk *out);
/* Same, but seeds the compile-time scope with the bindings already present in
   seed_env (used by eval and the REPL, whose outer variables live in a
   persistent runtime env).  Seeded names are declaration-checked but always
   use the name-based path. */
int compile_ast_seeded(ASTNode *ast, Chunk *out, Env *seed_env);
BloomValue vm_run(Chunk *chunk, Env *env, char **source_lines, int source_line_count);
BloomValue vm_exec_source(const char *source, Env *env);
void chunk_disasm(const Chunk *c, const char *name);
void chunk_disasm_tree(const Chunk *c, const char *name); /* + nested function chunks */
void vm_set_profile(int on);

/* Runtime switch for the compiler's JIT fast path (tests set it to 0 to use
   the pure bytecode VM as the reference oracle).  Default 1. */
extern int g_bx_jit_fastpath;
void vm_profile_report(FILE *out);
void vm_set_script_args(int argc, char **argv);
void vm_set_script_dir(const char *dir);

#endif /* VM_H */
