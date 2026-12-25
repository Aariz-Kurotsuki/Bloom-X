/*
 * bloomx/jit/jit_diag.h — why did this site not run native?
 *
 * Falling back to the VM is silent for the user (that is the right default),
 * but every decline is counted here so `--profile` can print one line per
 * declined site with the reason(s).  Declines are recorded at compile time
 * (no runner was emitted) and at run time (the runner bailed to the VM);
 * genuine runtime errors are NOT declines: those are raised by the VM with
 * the JIT's message, exactly like bytecode code.
 */

#ifndef BLOOMX_JIT_DIAG_H
#define BLOOMX_JIT_DIAG_H

#include <stdio.h>

typedef enum {
    JIT_DECLINE_NONE = 0,
    JIT_DECLINE_FASTPATH_OFF,   /* BLOOMX_JIT_FASTPATH=0 at compile time */
    JIT_DECLINE_SHAPE,          /* outside the native subset (no runner) */
    JIT_DECLINE_CONSTANT,       /* expression has no variables (folded) */
    JIT_DECLINE_TABLE_FULL,     /* chunk runner table is full */
    JIT_DECLINE_MISSING_VAR,    /* a variable is not bound in this env */
    JIT_DECLINE_VALUE_TYPE,     /* a variable is not int/float (bool/str/...) */
    JIT_DECLINE_SPEC,           /* signature unsupported (typecheck/codegen) */
    JIT_DECLINE_CACHE_FULL,     /* more than 8 distinct signatures at site */
    JIT_DECLINE_DEOPT,          /* native entry guard failed (returned 2) */
    JIT_DECLINE__COUNT
} JitDeclineReason;

/* Record one decline for the site at `kind` (JIT_SITE_EXPR / JIT_SITE_LOOP)
   and source line:col.  Bounded: at most 256 distinct sites are kept. */
void jit_decline_record(int kind, int line, int col, JitDeclineReason why);

const char *jit_decline_reason_name(JitDeclineReason why);

/* Print the "jit declines" profile section to `out` (nothing if no declines). */
void jit_decline_report(FILE *out);

/* Total recorded declines (all sites/reasons), and reset for tests. */
unsigned long jit_decline_total(void);
void          jit_decline_reset(void);

/* While `on` is non-zero, jit_decline_record() ignores declines.  Used
   while compiling a lazily loaded stdlib module (e.g. list.bx), which is
   internal code that is not attributed to the user's script in --profile. */
void jit_decline_set_suppress(int on);

#endif /* BLOOMX_JIT_DIAG_H */
