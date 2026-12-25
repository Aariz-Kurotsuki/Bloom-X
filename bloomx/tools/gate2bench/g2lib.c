/* g2lib.c — helper shared library for the Gate 2 FFI benchmark.
 *
 * Exercises the Gate 2 surface: str copy-out returns (static, NULL, pointer
 * into a str argument), none returns, errno-setting calls, edge numbers, and
 * plain scalar calls used as the native-JIT reference.  All functions are
 * pure/deterministic apart from the intentional errno and counter state so
 * BloomX and C checksums agree.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

const char *g2_greet(void) { return "hello from gate two benchmark"; }

/* Returns a pointer into the caller's string (safe: copy-out happens before
   BloomX frees the argument copy). */
const char *g2_offset(const char *s, int64_t off) { return s + off; }

/* Alternates NULL and "ok" by parity at the call site. */
const char *g2_maybe(int64_t which) { return (which & 1) ? "ok" : NULL; }

int64_t g2_strlen(const char *s) { return (int64_t)strlen(s); }

static int64_t g2_counter = 0;
void g2_bump(int64_t n) { g2_counter += n; }
int64_t g2_counter_get(void) { return g2_counter; }

int64_t g2_set_errno(int64_t code) { errno = (int)code; return 42; }
int64_t g2_ok(void) { return 7; }

int32_t g2_imix3(int32_t a, int32_t b, int32_t c) { return a * 3 + b * 5 - c; }
int64_t g2_echo_i64(int64_t x) { return x; }
double  g2_echo_f64(double x) { return x; }

int64_t g2_is_nan(double x) { return x != x; }
double  g2_from_bits64(int64_t b) { double x; memcpy(&x, &b, 8); return x; }
