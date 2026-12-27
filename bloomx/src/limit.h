/* bloomx/limit.h — per-instance execution time limit (P1 sandbox, v1).
 *
 * A limited instance owns one BxLimitBlock inside BloomXInstance (stable
 * address for the instance's lifetime).  JIT code compiled for that instance
 * embeds the address of the `stop` byte (offset 0) with movabs — the block
 * never moves, so the jitbuf_grow relocation rule is satisfied by design
 * (docs/JIT_CODE_MEMORY_MODEL.md).  A lazily started watchdog thread sets
 * `stop = 1` at the deadline; the next checkpoint (JIT loop header, JIT
 * function prologue, interpreter OP_LOOP / OP_CALL) raises the uncatchable
 * BX_ERR_LIMIT error.
 *
 * Gating: JIT checkpoints are emitted only while g_bx_limit_flag is non-NULL
 * (the instance being compiled has a time limit).  Instances without limits
 * get no checkpoint code at all.
 */
#ifndef BX_LIMIT_H
#define BX_LIMIT_H

#include <stdint.h>
#include "bx_tls.h"

typedef struct BxLimitBlock {
    volatile unsigned char stop;   /* offset 0: JIT/interpreter checkpoint byte */
    unsigned char has_limit;       /* 1 = time limit configured                 */
    unsigned char dead;            /* 1 = limit fired; instance unusable        */
    uint64_t time_ms;              /* configured budget (0 = unlimited)         */
    uint64_t deadline_ns;          /* CLOCK_MONOTONIC deadline while armed      */
} BxLimitBlock;

/* Non-NULL while the entered instance on this thread has a time limit: points
   at its stop byte.  Set/restored by bx_vm_ctx_enter/leave from
   BxVmCtx.limit_flag; NULL for the CLI and for unlimited instances. */
extern BX_TLS volatile unsigned char *g_bx_limit_flag;

/* ── Memory accounting (round 4, item 2) ───────────────────────────────────
 *
 * Each embedded instance owns one BxMemAcct for its whole lifetime.  While
 * the instance is entered on a thread, g_bx_mem_acct points at it and every
 * bx_malloc/calloc/realloc/strdup block allocated for that instance is
 * charged to `used` (and every bx_free uncharges it).  Outside an embed
 * entry (the CLI, host-side setup) the pointer is NULL and nothing is
 * charged: the CLI pays only the block header, never a limit check.
 *
 * `used` is live script memory held by the instance: values, strings, lists,
 * maps, closures, compile output, FFI copy-in buffers.  Not counted: FFI
 * native metadata (FfiFunc blocks, handle table), host memory, the VM object
 * itself, JIT/SJIT code buffers, and the process-wide intern table once an
 * instance is gone.
 *
 * Crossing the budget raises the same uncatchable E901 error as the time
 * limit and kills the instance (see embed.h).
 */
#define BX_MEM_DEFAULT_BYTES (64ULL * 1024ULL * 1024ULL)

typedef struct BxMemAcct {
    uint64_t used;         /* bytes currently charged to the instance      */
    uint64_t limit;        /* budget in bytes (meaningful while has_limit) */
    unsigned char has_limit; /* 1 = enforce `limit`; 0 = unlimited         */
} BxMemAcct;

/* Current accounting target on this thread; NULL outside an embed entry. */
extern BX_TLS BxMemAcct *g_bx_mem_acct;

/* Non-zero while bloomx_set() charges an instance that is not running its own
   script on this thread: a budget miss is reported to that call (BX_ERR_LIMIT
   with E901, instance unchanged and still usable) instead of killing the
   instance.  Zero during any script execution. */
extern BX_TLS int g_bx_mem_soft;

/* Watchdog + fork safety (src/limit.c, linked into libbloomx.a only).
   arm/disarm bracket one outermost limited call (embed.c). */
void bx_limit_arm(BxLimitBlock *b);
void bx_limit_disarm(BxLimitBlock *b);
void bx_limit_after_fork(void);

/* D2: remaining time on the entered instance's budget, for clamping blocking
   calls (sys.sleep, proc.run's timeout) to what is left.
   Returns BX_LIMIT_NO_DEADLINE when no time limit is active on this thread
   (unlimited instance / CLI), otherwise the nanoseconds left; 0 means the
   deadline has been reached.  Reads the same CLOCK_MONOTONIC deadline the
   watchdog uses, so it is valid while the call is armed (between enter and
   leave in embed.c). */
#define BX_LIMIT_NO_DEADLINE UINT64_MAX
uint64_t bx_limit_remaining_ns(void);
uint64_t bx_limit_mono_ns(void);

#endif /* BX_LIMIT_H */
