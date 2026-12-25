/*
 * bloomx/json_backend.h — JSON backend interface.
 *
 * The default build links the portable C99 scalar backend (src/json.c).  A
 * future SIMD backend can implement the same two entry points and be selected
 * here without changing the opcodes or any BloomX-facing behavior.
 *
 * The backend must not longjmp; failures are reported through err and turned
 * into catchable runtime errors by the VM layer.
 */

#ifndef BX_JSON_BACKEND_H
#define BX_JSON_BACKEND_H

#include <stddef.h>
#include "value.h"

typedef struct BxJsonBackend {
    const char *name;
    int (*parse)(const char *text, size_t len, int strict,
                 BloomValue *out, char *err, size_t err_cap,
                 void (*warn)(const char *msg));
    int (*stringify)(BloomValue value, char **out,
                     char *err, size_t err_cap);
} BxJsonBackend;

/* Backend actually used by OP_JSON_PARSE / OP_JSON_STRINGIFY. */
const BxJsonBackend *bx_json_backend_default(void);

/* Portable scalar backend (the only implementation in the default build). */
const BxJsonBackend *bx_json_scalar_backend(void);

#endif /* BX_JSON_BACKEND_H */
