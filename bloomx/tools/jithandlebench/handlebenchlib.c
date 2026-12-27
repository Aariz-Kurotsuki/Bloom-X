#include <stdint.h>

/* Gate 3a handle-argument JIT micro-benchmark library.
   `mk_handle` mints an opaque non-NULL token; values themselves are irrelevant
   to the measurement, only that the token is a real `handle`. */
void *mk_handle(int32_t x) { return (void *)(intptr_t)(x + 100); }

int32_t use_handle(void *h) { return h ? (int32_t)(intptr_t)h : -1; }

int32_t use_i32(int32_t x) { return x + 1; }
