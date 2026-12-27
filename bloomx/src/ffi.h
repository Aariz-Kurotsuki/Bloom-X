#ifndef FFI_H
#define FFI_H

#include <stdint.h>
#include "vm.h"

/* FFI Stage 1: libm proof of concept, copy-in / copy-out only.
   See docs/FFI_STAGE1.md. */

#define FFI_MAX_ARGS 6

/* BloomValue stays 72 bytes (pinned in value.h and jit_math.c), so a foreign
   function's FfiFunc* lives in func.meta.foreign, the foreign arm of the
   explicit union that also holds a user function's doc string.  The arm is
   selected by chunk == NULL: every bytecode/user function has a chunk, foreign
   functions never do.  BloomX code must use these helpers rather than reading
   func.meta directly. */
int  ffi_is_foreign(const BloomValue *v);
void *ffi_foreign_ptr(const BloomValue *v);

/* Host functions (embedding experiment, see embed.h): a callback registered
   with bloomx_register() is a VAL_FUNC with chunk == NULL whose
   func.meta.foreign points at a refcounted BxHostFn (defined in embed.c).
   It shares the chunk == NULL arm with FFI foreign declarations; the first
   word of the target tells them apart (BxHostFn starts with BX_HOSTFN_MAGIC,
   FfiFunc starts with a small refcount).  ffi_is_foreign() excludes host
   functions; use bx_hostfn_is() for them.  bx_hostfn_call() invokes one:
   args are script values, *out receives a new value owned by the caller.
   It returns NULL on success, else an error message to raise as a catchable
   runtime error. */
#define BX_HOSTFN_MAGIC 0x42584846u  /* "BXHF" */

int  bx_hostfn_is(const BloomValue *v);
void bx_hostfn_retain(void *p);
void bx_hostfn_release(void *p);
const char *bx_hostfn_call(void *p, int argc, BloomValue *args, BloomValue *out);

typedef enum {
    FFI_INT32 = 0,
    FFI_INT64,
    FFI_FLOAT32,
    FFI_FLOAT64,
    FFI_BOOL,
    FFI_STR,
    FFI_HANDLE,         /* Gate 3a: opaque C pointer; NULL <-> none.  BloomX
                           never dereferences it or exposes the address. */
    FFI_NONE            /* return type only: C void function -> none */
} FfiType;

/* Gate 3b/3c: declaration-table types.  Struct and callback type ids index
   into the FfiFunc's own declaration tables (8 each, parsed from the
   `foreign` block).  Builtin FfiType values stay 0..7. */
#define FFI_MAX_STRUCTS    8
#define FFI_MAX_CALLBACKS  8
#define FFI_MAX_FIELDS     8
#define FFI_STRUCT_BASE    16
#define FFI_CALLBACK_BASE  32
#define FFI_STRUCT_TYPE(i)   (FFI_STRUCT_BASE + (i))
#define FFI_CALLBACK_TYPE(i) (FFI_CALLBACK_BASE + (i))
#define ffi_type_is_struct(t)   ((t) >= FFI_STRUCT_BASE && (t) < FFI_STRUCT_BASE + FFI_MAX_STRUCTS)
#define ffi_type_is_callback(t) ((t) >= FFI_CALLBACK_BASE && (t) < FFI_CALLBACK_BASE + FFI_MAX_CALLBACKS)

/* Gate 3a: per-parameter flags (FfiFunc.arg_flags, parsed from the
   declaration's parameter type text). */
#define FFI_ARG_OUT       0x01u  /* `out T`: private zeroed scratch cell, the C
                                     function writes it, value copied back after
                                     the call; the variable's old value is not
                                     passed to C. */
#define FFI_ARG_CONSUMES  0x02u  /* `handle consumes`: after the call returns the
                                     handle's table entry is retired, so using
                                     that handle again is a catchable BloomX
                                     error (tracked invalidation, Gate 3a §5). */
#define FFI_ARG_IN        0x04u  /* Gate 3a-2: `in T` numeric list copied into a
                                     private contiguous C array for the call.
                                     C may write through the pointer, but only
                                     this private copy is affected; the BloomX
                                     list is never modified and the buffer is
                                     freed after the call. */

/* Validate a type name from a foreign declaration.  is_return selects the
   position: arguments may be int32/int64/float32/float64/bool/str/handle,
   returns may also be none (a C function returning void).  none is never
   allowed as an argument type. */
int ffi_type_allowed(const char *name, int is_return);

/* Gate 3a: parse a parameter type text ("int32", "out int32",
   "handle consumes", "in float64") into a base FfiType and FFI_ARG_* flags.
   Returns 0 on success, 1 when 'out' is used on a type that cannot be an
   out parameter (only str is rejected), 2 when 'consumes' is not on a plain
   'handle' parameter, 3 for anything malformed/unknown, 4 when 'in' is used
   on a type that has no list/struct copy-in form. */
int ffi_param_parse(const char *text, int *type_out, int *flags_out);

/* Runtime: bind one declared foreign function (called by OP_FOREIGN_FUNC).
   Raises a catchable BloomX runtime error on a missing library/symbol or a
   malformed signature; on success fills *out with an owned VAL_FUNC whose
   func.foreign points at the FfiFunc. */
void ffi_bind(VM *vm, const char *lib, const char *name, const char *sig,
              int line, int col, BloomValue *out);

/* Runtime: invoke a foreign function through the ordinary OP_CALL path after
   arity checking.  Type-checks and converts arguments, calls the C function,
   converts the result.  Raises a catchable BloomX runtime error on a type
   mismatch.  Never passes a BloomX pointer to C.  Gate 3a: `env` is the
   caller's environment, used to resolve `&variable` out-parameter markers and
   write the copied-back values; handles are kept only in the ffi.c handle
   table (as generation-tagged tokens), never as raw pointers in values. */
void ffi_invoke(VM *vm, Env *env, BloomValue *fn, BloomValue *args, int argc,
                int line, int col, BloomValue *out);

/* Phase 2 fast path for plain scalar+handle signatures (no out/in/consumes
   flags, no structs or callbacks).  Returns 1 and writes *out when the call
   ran; returns 0 WITHOUT calling C for any unusual shape, mismatch or long
   string argument, so the caller falls back to ffi_invoke (the oracle for
   error messages and edge cases). */
int ffi_try_fast_call(VM *vm, const void *ffi_ptr, BloomValue *args, int argc,
                      int line, int col, BloomValue *out);

/* Refcount hooks used by value_clone / value_drop. */
void ffi_func_retain(void *p);
void ffi_func_release(void *p);

/* Runtime: the C `errno` value left by the most recent foreign call (or by
   any other C call the runtime made).  Exposed to BloomX as ffi.errno(). */
int ffi_read_errno(void);

/* Native JIT support: query the ABI-relevant parts of a bound foreign
   function.  Returns 0 when the signature cannot be used natively (more than
   FFI_MAX_ARGS arguments), otherwise copies argc/arg_types/ret_type and the
   resolved symbol into the out pointers and returns 1.  Gate 4: `str`
   arguments/returns and `none` returns are included; the JIT site layer
   decides where they are compiled (loop sites only).  `allow_handles`
   admits `handle` arguments (flags == 0 only) and a `handle` return for
   loop sites; any handle signature that also crosses `str` is declined so
   handle calls stay on the direct scalar ABI path (or the none-return
   helper).  The caller must keep the FfiFunc alive (ffi_func_retain) for as
   long as the copied signature/symbol are used. */
int ffi_native_signature(const void *ffi_ptr, int allow_handles, int *argc,
                         uint8_t *arg_types, uint8_t *ret_type, void **sym);

/* Native JIT support: the declared function name (owned by the FfiFunc,
   valid while the FfiFunc is retained). */
const char *ffi_func_name(const void *ffi_ptr);

/* Gate 4 native JIT support: the declared parameter name (ffi_bind names
   every parameter "argN"); used for the exact ffi_invoke error messages. */
const char *ffi_func_param_name(const void *ffi_ptr, int idx);

/* Native JIT support: format the int32 range error exactly as ffi_invoke
   reports it (ffi_bind names every parameter "argN").  Returns a pointer to
   a static buffer whose contents are valid until the next call. */
const char *bx_jit_ffi_int32_range_error(const char *name, int arg_idx,
                                         long long value);

/* Gate 4 native JIT support: format the string-argument copy OOM error
   exactly as ffi_invoke reports it (static buffer, next call invalidates). */
const char *bx_jit_ffi_oom_error(const char *name);

/* Gate 4 native JIT support: format the "expects str, got none" error
   exactly as ffi_invoke reports it when none is passed to a str argument. */
const char *bx_jit_ffi_str_none_error(const char *name, int arg_idx,
                                      const char *pname);

/* Gate 3a handle table, exported so native JIT handle-argument resolution
   can check a token inline and only call the helper (below) on the slow
   path.  Layout is checked in ffi.c (ptr@0, gen@8, live@12, size 24). */
typedef struct {
    void    *ptr;            /* C pointer while live; NULL when free */
    uint32_t gen;            /* bumped on every register AND on retirement */
    uint8_t  live;           /* 1 while the handle is valid */
    char    *destroyed_by;   /* owned name of the consuming function */
} BxFfiHandleSlot;

/* Active handle table for the code currently running on this thread
   (bx_tls.h): the instance's own table while that instance is entered
   (bx_vm_ctx_enter/leave swap it with the thread's outer table), or the
   thread's own table outside any instance (the CLI).  Handles therefore
   belong to the instance that created them and stay valid when the instance
   is handed to another thread between calls; a handle from another instance
   is unknown in the active table. */
extern BX_TLS BxFfiHandleSlot *bx_ffi_handles;   /* index 0 is never a handle */
extern BX_TLS uint32_t         bx_ffi_handle_cap;
/* Reset the handle-registration scan hint to slot 1.  Called by
   bx_vm_ctx_enter/leave after swapping the active table so a fresh instance's
   first handle is always token (slot 1, gen 1); the hint is an optimisation
   only and never affects which slots are considered free. */
void bx_ffi_handle_hint_reset(void);

/* Free a per-instance FFI callback registry (BxVmCtx.ffi_cb).  Releases the
   retained callback functions and wrapper chunks under the caller's current
   memory account, clears every slot's tombstone owner and frees the slot
   table/registry.  The tiny per-slot header array and the stub code page
   stay mapped for the process lifetime so a stale callback pointer stored by
   C before bloomx_destroy() returns zero defaults instead of touching freed
   memory.  bloomx_destroy calls it with the instance's account active
   BEFORE env_force_free(in->env): the retained callback functions and wrapper
   consts reference the root env, so freeing the env first would leave them
   dangling.  bx_vm_ctx_free also calls it as the fallback for a context freed
   without that path.  NULL is a no-op. */
void bx_ffi_cb_registry_free(void *reg);

/* Gate 3a handle lift (loop sites): resolve a handle token for a foreign
   call argument.  token 0 is `none` (NULL) and callers skip the helper for
   it.  Returns the live slot's C pointer, or NULL after formatting the exact
   ffi_invoke "handle is no longer valid" message for the current call site. */
void *bx_jit_ffi_handle_arg(const void *ffi_ptr, int arg_idx,
                            unsigned long long token);
const char *bx_jit_ffi_handle_arg_error(void);
/* Reserve one handle-table slot before a handle-returning C call; returns 0
   on success, -1 on allocation failure (vm message: out of memory tracking
   handle). */
int bx_jit_ffi_handle_reserve(void);
/* Register a non-NULL C pointer returned by a handle-returning call. */
unsigned long long bx_jit_ffi_handle_register(void *ptr);
const char *bx_jit_ffi_handle_oom_error(const char *name);

/* Gate 4 native JIT support: direct call helper.  Arguments are one 64-bit
   slot each (float slots hold the double bit pattern, str slots a const
   char*).  Results go to *out_bits (scalar or double bits) and *out_str (a
   new refcounted BloomX string for str returns, NULL for none).  Mirrors
   ffi_invoke: copies string arguments in, clears errno before the call,
   snapshots it immediately after, converts the result before freeing the
   copies.  Returns 0 on success, 1 on OOM copying a string argument (the C
   function is not called), 2 on unsupported platforms. */
int ffi_jit_call(const void *ffi_ptr, const uint64_t *argbits,
                 uint64_t *out_bits, char **out_str);

/* F5: message of a callback error raised while ffi_jit_call ran (the call
   returns 3 in that case).  Static TLS buffer, valid until the next
   ffi_jit_call; used by the JIT callback-error cold block. */
const char *bx_jit_ffi_callback_error(void);

/* Gate 4 native JIT support: errno clear/snapshot helpers used around the
   direct scalar JIT call so it has the same ffi.errno() contract as
   ffi_invoke. */
void ffi_jit_clear_errno(const void *ffi_ptr);
void ffi_jit_snapshot_errno(const void *ffi_ptr);
/* Gate 4 fast errno path: the JIT resolves both addresses at compile time
   and emits direct memory operations instead of calling the helpers above
   on every foreign call.  BloomX is single-threaded, so the main-thread
   errno cell is stable for the process lifetime. */
int *ffi_errno_cell(const void *ffi_ptr);
int *ffi_last_errno_cell(void);

/* Gate 3b: full scalar/struct result registers from the x86-64 SysV call
   trampoline.  rax/rdx carry INTEGER-class results (structs of up to two
   eightbytes), xmm0/xmm1 carry SSE-class results. */
typedef struct FfiCallResult {
    uint64_t rax;
    uint64_t rdx;
    double   xmm0;
    double   xmm1;
} FfiCallResult;

/* x86-64 SysV call trampoline (defined as top-level asm in ffi.c). */
void bx_ffi_call_x64(void *fn, const uint64_t *gpr, const uint64_t *xmm,
                     uint32_t single_mask, FfiCallResult *out);

#endif /* FFI_H */
