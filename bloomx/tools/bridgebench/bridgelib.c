/* bridgelib.c — C fixture library for the BloomX FFI bridge stress test.
 *
 * Deliberately covers every FFI type and mode that the bridge supports today
 * (Stage 1 through Gate 4) and nothing outside that set:
 *   scalars  : int32, int64, float32, float64, bool, none return, 6 args
 *   str      : argument copy-in, static return, NULL return, tail pointer
 *              into an argument, heap return owned by this fixture
 *   handle   : create/destroy (consumes), NULL <-> none, pass-through,
 *              out handle
 *   out      : int32, int64, float32, float64, bool, handle
 *   in list  : int32, int64, float32, float64 (two-list dot product)
 *   struct   : by value/return (mixed, SSE/SSE, int/int, float/float,
 *              8-field bool struct), in pointer, out pointer
 *   callback : int32, int64, float32, float64, bool, mixed signature,
 *              none-returning, reentrant (callback calls back into FFI)
 *   errno    : set and read back through ffi.errno()
 *
 * All functions are deterministic and bounded.  Every allocation made here is
 * released here (handle close, heap-string reuse + destructor), so an
 * ASan/LSan run of a driver leaves zero leaks from this library.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

/* ---- scalars ------------------------------------------------------------ */

int32_t bl_i32(int32_t a, int32_t b) { return a * 3 - b + 7; }
int64_t bl_i64(int64_t a, int64_t b) { return a + b * 3; }
float   bl_f32(float a, float b) { return a * 0.5f + b; }
double  bl_f64(double a, double b, double c) { return a * b + c; }
bool    bl_bool(bool a, bool b) { return a != b; }

static volatile int64_t bl_sink = 0;

void    bl_none(int32_t n) { bl_sink += n; }
int64_t bl_sink_get(void) { return bl_sink; }
void    bl_sink_reset(void) { bl_sink = 0; }

int64_t bl_6args(int32_t a, int64_t b, double x, float y, bool flag, int64_t c)
{
    double v = (double)a * x + (double)b * 0.5 + (double)y + (double)c * 0.25;
    if (flag) v += 1.25;
    int64_t r = (int64_t)(v * 1000.0);
    r %= 1000003;
    if (r < 0) r += 1000003;
    return r;
}

int32_t bl_set_errno(int32_t code) { errno = code; return -1; }

/* ---- strings ------------------------------------------------------------ */

static char *bl_heap_str = NULL;

__attribute__((destructor)) static void bl_free_heap(void)
{
    free(bl_heap_str);
    bl_heap_str = NULL;
}

int64_t bl_str_len(const char *s) { return s ? (int64_t)strlen(s) : -1; }

int64_t bl_str_sum(const char *s)
{
    int64_t t = 0;
    if (!s) return -1;
    while (*s) { t += (unsigned char)*s; s++; }
    return t;
}

const char *bl_str_static(void) { return "bridge-static-value"; }
const char *bl_str_null(void) { return NULL; }
const char *bl_str_tail(const char *s) { return (s && *s) ? s + 1 : s; }

/* Fixture-owned heap string: the FFI copies the bytes out and never frees a
 * C-returned pointer, so this fixture reuses/frees its own allocation. */
const char *bl_str_heap(int32_t tag)
{
    free(bl_heap_str);
    bl_heap_str = (char *)malloc(32);
    if (!bl_heap_str) return NULL;
    snprintf(bl_heap_str, 32, "heap-%d", (int)tag);
    return bl_heap_str;
}

/* ---- handles ------------------------------------------------------------ */

typedef struct { int64_t seed; int64_t steps; } BCtx;

void *bl_open(int32_t seed)
{
    BCtx *c;
    if (seed < 0) return NULL;
    c = (BCtx *)malloc(sizeof *c);
    if (!c) return NULL;
    c->seed = seed;
    c->steps = 0;
    return c;
}

int32_t bl_make_into(int32_t seed, void **out)
{
    if (!out) { errno = EINVAL; return -1; }
    if (seed < 0) { *out = NULL; return 0; }
    *out = bl_open(seed);
    return *out ? 1 : -1;
}

void *bl_pass(void *h) { return h; }

int64_t bl_step(void *h, int32_t n)
{
    BCtx *c = (BCtx *)h;
    if (!c) { errno = EINVAL; return -1; }
    c->steps += 1;
    return c->seed + c->steps * (int64_t)n;
}

int64_t bl_ctx_steps(void *h)
{
    BCtx *c = (BCtx *)h;
    return c ? c->steps : -1;
}

void bl_close(void *h) { free(h); }

/* ---- out parameters ----------------------------------------------------- */

int32_t bl_out_scalars(int32_t seed, int32_t *i32, int64_t *i64,
                       double *f64, bool *b)
{
    if (seed < 0 || !i32 || !i64 || !f64 || !b) return -1;
    *i32 = seed * 7 - 3;
    *i64 = (int64_t)seed * 1000000007LL + 11;
    *f64 = (double)seed * 0.25 - 1.5;
    *b   = (seed % 2) == 0;
    return 0;
}

float bl_out_f32(float *f)
{
    if (!f) return -1.0f;
    *f = 2.75f;
    return 0.5f;
}

/* ---- in-pointer lists --------------------------------------------------- */

int32_t bl_sum_i32(const int32_t *xs, int32_t n)
{
    int32_t s = 0;
    int32_t i;
    for (i = 0; i < n; i++) s += xs[i];
    return s;
}

int64_t bl_sum_i64(const int64_t *xs, int32_t n)
{
    int64_t s = 0;
    int32_t i;
    for (i = 0; i < n; i++) s += xs[i];
    return s;
}

float bl_sum_f32(const float *xs, int32_t n)
{
    float s = 0.0f;
    int32_t i;
    for (i = 0; i < n; i++) s += xs[i];
    return s;
}

double bl_dot_f64(const double *xs, const double *ys, int32_t n)
{
    double s = 0.0;
    int32_t i;
    for (i = 0; i < n; i++) s += xs[i] * ys[i];
    return s;
}

/* ---- structs (natural x86-64 SysV layout, all <= 16 bytes) -------------- */

typedef struct { int32_t x; double y; } BPoint;          /* 16 B, mixed   */
typedef struct { double a; double b; } BVec2;            /* 16 B, SSE/SSE */
typedef struct { int32_t a; int32_t b; } BPair;          /*  8 B, INT/INT */
typedef struct { float a; float b; } BF2;                /*  8 B, SSE/SSE */
typedef struct { bool b0, b1, b2, b3, b4, b5, b6, b7; } BBits; /* 8 fields */

BPoint bl_point_add(BPoint a, BPoint b)
{
    BPoint r;
    r.x = a.x + b.x;
    r.y = a.y + b.y;
    return r;
}

double bl_point_norm(const BPoint *p)
{
    if (!p) return -1.0;
    return (double)p->x * (double)p->x + p->y * p->y;
}

int32_t bl_point_fill(BPoint *p)
{
    if (!p) return -1;
    p->x = 7;
    p->y = 2.5;
    return 42;
}

BVec2 bl_vec_add(BVec2 a, BVec2 b)
{
    BVec2 r;
    r.a = a.a + b.a;
    r.b = a.b + b.b;
    return r;
}

BPair bl_pair_swap(BPair p)
{
    BPair r;
    r.a = p.b;
    r.b = p.a;
    return r;
}

BF2 bl_f2_mix(BF2 a, float s)
{
    BF2 r;
    r.a = a.a * s;
    r.b = a.b + s;
    return r;
}

BBits bl_bits_flip(BBits b)
{
    BBits r;
    r.b0 = !b.b0; r.b1 = !b.b1; r.b2 = !b.b2; r.b3 = !b.b3;
    r.b4 = !b.b4; r.b5 = !b.b5; r.b6 = !b.b6; r.b7 = !b.b7;
    return r;
}

/* ---- callbacks ---------------------------------------------------------- */

int32_t bl_apply_i32(int32_t a, int32_t b, int32_t (*f)(int32_t, int32_t))
{ return f(a, b); }

int64_t bl_apply_i64(int64_t a, int64_t b, int64_t (*f)(int64_t, int64_t))
{ return f(a, b); }

double bl_apply_f64(double a, double b, double (*f)(double, double))
{ return f(a, b); }

float bl_apply_f32(float a, float b, float (*f)(float, float))
{ return f(a, b); }

bool bl_apply_bool(bool a, bool b, bool (*f)(bool, bool))
{ return f(a, b); }

double bl_apply_mix(int32_t a, double x, bool flag,
                    double (*f)(int32_t, double, bool))
{ return f(a, x, flag); }

void bl_each(int32_t n, void (*f)(int32_t))
{
    int32_t i;
    for (i = 0; i < n; i++) f(i);
}
