/*
 * bloomx/jit/jit_config.h — compile-time switches for the JIT fast paths.
 *
 * Override any of these on the build command line, e.g.
 *     make JIT_FLOAT=0        (Makefile passes -DBLOOMX_JIT_FLOAT=0)
 * or directly through CFLAGS.  Every switch only decides whether an
 * expression is compiled natively; anything switched off runs on the
 * unchanged bytecode VM, so behaviour is identical either way.
 */

#ifndef BLOOMX_JIT_CONFIG_H
#define BLOOMX_JIT_CONFIG_H

/* Native float extension: float literals/parameters, float arithmetic and
   float comparisons (float/float and mixed int/float).  With 0 the native
   code only handles integers and every float expression falls back to the
   VM. */
#ifndef BLOOMX_JIT_FLOAT
#define BLOOMX_JIT_FLOAT 1
#endif

/* The compiler's OP_JIT_TRY fast path itself (integer math and integer
   comparisons included).  0 gives a pure bytecode-VM build. */
#ifndef BLOOMX_JIT_FASTPATH
#define BLOOMX_JIT_FASTPATH 1
#endif

/* Item 9c (M1): maximum native stack frame size in bytes for a compiled
   function body (parameters + locals + scratch).  A specialization whose
   frame would exceed this is declined, so FRAMES_MAX (4096) nested native
   frames stay well inside the C stack.  Override at build time with
   -DBLOOMX_JIT_FUNC_MAX_FRAME=<bytes> for stack-safety tests. */
#ifndef BLOOMX_JIT_FUNC_MAX_FRAME
#define BLOOMX_JIT_FUNC_MAX_FRAME 512
#endif

#endif /* BLOOMX_JIT_CONFIG_H */
