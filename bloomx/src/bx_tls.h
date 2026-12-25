/* bloomx/bx_tls.h - thread-local storage marker used by the VM.
 *
 * Every piece of VM state that is "current execution context" (error state,
 * try/catch guards, module cache, script dir, eval depth, ...) is
 * thread-local: two threads may run two different instances at the same
 * time, and one thread may interleave calls into different instances through
 * the enter/leave swap (BxVmCtx) without either seeing the other's state.
 * gcc/clang: __thread; MSVC: __declspec(thread).  C99 build, so no
 * _Thread_local. */
#ifndef BX_TLS_H
#define BX_TLS_H
#if defined(_MSC_VER)
#define BX_TLS __declspec(thread)
#else
#define BX_TLS __thread
#endif
#endif
