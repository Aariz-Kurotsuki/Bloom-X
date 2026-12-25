/* bloomx/tls_cleanup.h - release thread-local heap state when a host thread exits.
 *
 * Phase A isolation moved several caches into BX_TLS storage (pooled VMs,
 * intern tables, FFI handle table, profiler table).  Those are per-thread
 * heap allocations: a host that creates worker threads which call into
 * BloomX and then exit would leak them unless something frees them at
 * thread exit.  bx_thread_state_register() installs a pthread-key
 * destructor that calls each subsystem's bx_*_thread_cleanup().
 *
 * Interned strings are deliberately NOT freed with the tables: a string
 * interned on thread A can be referenced by a chunk or environment compiled
 * on A and handed to thread B (instance handoff), so those strings live for
 * the process lifetime.  bx_immortal_add() links them into a global list so
 * they stay reachable (and are not reported as leaks by LeakSanitizer).
 */
#ifndef BLOOMX_TLS_CLEANUP_H
#define BLOOMX_TLS_CLEANUP_H

/* Keep an allocation alive for the process lifetime and reachable from a
   global root.  `base` is the pointer malloc() returned (must not be freed
   by the caller afterwards).  Thread-safe; allocates one small list node. */
void bx_immortal_add(void *base);

/* Make sure this thread's BloomX TLS heap state is released when the thread
   exits.  Idempotent and cheap after the first call.  Returns 0 on success. */
int bx_thread_state_register(void);

/* Per-subsystem cleanup (called by the pthread-key destructor). */
void bx_vm_thread_cleanup(void);
void bx_ffi_thread_cleanup(void);
void bx_intern_thread_cleanup(void);
void bx_value_thread_cleanup(void);

#endif
