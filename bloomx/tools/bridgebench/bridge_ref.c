/* bridge_ref.c — C reference driver for tools/bridgebench/bridge_stress.bx.
 *
 * Performs the exact same sequence of C calls and checksum arithmetic as the
 * BloomX driver, directly linked to bridgelib.c and shim/libbxgfx.so (no FFI
 * bridge), so checksums can be compared phase by phase.  SDL_VIDEODRIVER=dummy
 * is set by run.sh for both drivers.
 *
 * Usage: bridge_ref [percent]     (default 100)
 * Prints: c <phase> <n> <seconds> <checksum>
 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <math.h>

#include "bxgfx.h"

/* ---- bridgelib prototypes (see bridgelib.c) ----------------------------- */

int32_t bl_i32(int32_t a, int32_t b);
int64_t bl_i64(int64_t a, int64_t b);
float   bl_f32(float a, float b);
double  bl_f64(double a, double b, double c);
bool    bl_bool(bool a, bool b);
void    bl_none(int32_t n);
int64_t bl_sink_get(void);
void    bl_sink_reset(void);
int64_t bl_6args(int32_t a, int64_t b, double x, float y, bool flag, int64_t c);
int32_t bl_set_errno(int32_t code);

int64_t bl_str_len(const char *s);
int64_t bl_str_sum(const char *s);
const char *bl_str_static(void);
const char *bl_str_null(void);
const char *bl_str_tail(const char *s);
const char *bl_str_heap(int32_t tag);

void *bl_open(int32_t seed);
int32_t bl_make_into(int32_t seed, void **out);
void *bl_pass(void *h);
int64_t bl_step(void *h, int32_t n);
int64_t bl_ctx_steps(void *h);
void bl_close(void *h);

int32_t bl_out_scalars(int32_t seed, int32_t *i32, int64_t *i64,
                       double *f64, bool *b);
float bl_out_f32(float *f);

int32_t bl_sum_i32(const int32_t *xs, int32_t n);
int64_t bl_sum_i64(const int64_t *xs, int32_t n);
float bl_sum_f32(const float *xs, int32_t n);
double bl_dot_f64(const double *xs, const double *ys, int32_t n);

typedef struct { int32_t x; double y; } BPoint;
typedef struct { double a; double b; } BVec2;
typedef struct { int32_t a; int32_t b; } BPair;
typedef struct { float a; float b; } BF2;
typedef struct { bool b0, b1, b2, b3, b4, b5, b6, b7; } BBits;

BPoint bl_point_add(BPoint a, BPoint b);
double bl_point_norm(const BPoint *p);
int32_t bl_point_fill(BPoint *p);
BVec2 bl_vec_add(BVec2 a, BVec2 b);
BPair bl_pair_swap(BPair p);
BF2 bl_f2_mix(BF2 a, float s);
BBits bl_bits_flip(BBits b);

int32_t bl_apply_i32(int32_t a, int32_t b, int32_t (*f)(int32_t, int32_t));
int64_t bl_apply_i64(int64_t a, int64_t b, int64_t (*f)(int64_t, int64_t));
double bl_apply_f64(double a, double b, double (*f)(double, double));
float bl_apply_f32(float a, float b, float (*f)(float, float));
bool bl_apply_bool(bool a, bool b, bool (*f)(bool, bool));
double bl_apply_mix(int32_t a, double x, bool flag,
                    double (*f)(int32_t, double, bool));
void bl_each(int32_t n, void (*f)(int32_t));

/* ---- C callbacks mirroring bridge_stress.bx ----------------------------- */

static int32_t ref_cb_i32(int32_t a, int32_t b) { return a * 2 + b; }
static int64_t ref_cb_i64(int64_t a, int64_t b) { return a + b * 7; }
static double ref_cb_f64(double a, double b) { return a * b + 0.25; }
static float ref_cb_f32(float a, float b) { return a + b; }
static bool ref_cb_bool(bool a, bool b) { return a && b; }
static double ref_cb_mix(int32_t a, double x, bool flag)
{
    if (flag) return x * (double)a + 1.0;
    return x - (double)a;
}
static int32_t ref_cb_reent(int32_t a, int32_t b) { return bl_i32(a, b); }
static void ref_cb_none(int32_t x) { bl_none(x); }

/* ---- helpers ------------------------------------------------------------ */

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void report(const char *phase, int64_t n, double t0, int64_t acc)
{
    printf("c %s %lld %.9f %lld\n", phase, (long long)n, now_sec() - t0,
           (long long)acc);
}

/* ---- phases ------------------------------------------------------------- */

static void p_native_scalars(int64_t n)
{
    int64_t acc = 0, i;
    double t0 = now_sec();
    for (i = 0; i < n; i++)
        acc = (acc + bl_i32((int32_t)(i % 1000), 7) + bl_i64(i, 3)) % 1000000007;
    report("native_scalars", n, t0, acc);
}

static void p_native_float(int64_t n)
{
    double acc = 0.0;
    int64_t i;
    double t0 = now_sec();
    for (i = 0; i < n; i++)
        acc = acc + bl_f64(0.5, 1.5, 2.0) + (double)bl_f32(1.5f, 0.5f);
    report("native_float", n, t0, (int64_t)acc);
}

static void p_native_str(int64_t n)
{
    const char *s = "bridge-stress";
    int64_t acc = 0, i;
    double t0 = now_sec();
    for (i = 0; i < n; i++) {
        bl_none((int32_t)(i % 7));
        int64_t zc = 1;
        const char *st = bl_str_static();
        acc = (acc + bl_str_sum(s) + bl_str_len("bridge") +
               (int64_t)strlen(st) + zc) % 1000000007;
    }
    report("native_str", n, t0, acc);
}

static void p_vm_out(int64_t n)
{
    int32_t a = 0;
    int64_t b = 0, acc = 0, i;
    double f = 0.0;
    bool fl = false;
    float g = 0.0f;
    double t0 = now_sec();
    for (i = 0; i < n; i++) {
        float r;
        int64_t flv;
        bl_out_scalars((int32_t)(i % 1000), &a, &b, &f, &fl);
        r = bl_out_f32(&g);
        flv = fl ? 1 : 0;
        acc = (acc + (a + 10) + b + ((int64_t)(f * 100.0) + 1000000) +
               (int64_t)((double)g * 100.0) +
               (int64_t)((double)r * 100.0) + flv) % 1000000007;
    }
    report("vm_out", n, t0, acc);
}

static void p_vm_out_handle(int64_t n)
{
    void *h = NULL;
    int64_t acc = 0, i;
    double t0 = now_sec();
    for (i = 0; i < n; i++) {
        int32_t seed = (int32_t)(i % 17);
        int32_t ok;
        if (i % 53 == 0) seed = -1;
        ok = bl_make_into(seed, &h);
        if (!h) {
            acc = (acc + 7 + i % 5) % 1000000007;
        } else {
            int64_t s1 = bl_step(h, 2);
            int64_t s3 = bl_step(h, 3);
            int64_t st = bl_ctx_steps(h);
            bl_close(h);
            acc = (acc + ok + s1 + s3 + st + i % 5) % 1000000007;
        }
    }
    report("vm_out_handle", n, t0, acc);
}

static void p_vm_in_list(int64_t n)
{
    int32_t xs[8] = { 1, 5, -3, 9, 2, 7, 4, 6 };
    int64_t xl[8] = { 1000000007LL, -3, 42, 7, 999999999999LL, 5, -11, 13 };
    float xf[4] = { 0.5f, 1.25f, -2.0f, 3.5f };
    double xd[4] = { 0.5, 1.25, -2.0, 3.5 };
    int64_t acc = 0, i;
    double t0 = now_sec();
    for (i = 0; i < n; i++) {
        acc = (acc + bl_sum_i32(xs, 8) + (bl_sum_i64(xl, 8) % 1000003) +
               (int64_t)((double)bl_sum_f32(xf, 4) * 100.0) +
               (int64_t)(bl_dot_f64(xd, xd, 4) * 100.0)) % 1000000007;
    }
    report("vm_in_list", n, t0, acc);
}

static void p_vm_in_list_big(int64_t n)
{
    int32_t bi[1024];
    int64_t bi64[1024];
    float bf[1024];
    double bd[1024];
    int64_t acc = 0, i;
    int j;
    double t0;
    for (j = 0; j < 1024; j++) {
        double dv;
        bi[j] = (int32_t)((j * 13) % 97 - 48);
        bi64[j] = bi[j];
        dv = (double)(j % 29) * 0.25 - 3.5;
        bd[j] = dv;
        bf[j] = (float)dv;
    }
    t0 = now_sec();
    for (i = 0; i < n; i++) {
        acc = (acc + bl_sum_i32(bi, 1024) + (bl_sum_i64(bi64, 1024) % 1000003) +
               (int64_t)((double)bl_sum_f32(bf, 1024) * 100.0) +
               (int64_t)(bl_dot_f64(bd, bd, 1024) * 100.0)) % 1000000007;
    }
    report("vm_in_list_big", n, t0, acc);
}

static void p_vm_str(int64_t n)
{
    const char *s = "bridge-stress-0123456789";
    int64_t acc = 0, i;
    double t0 = now_sec();
    for (i = 0; i < n; i++) {
        int64_t a = bl_str_sum(s);
        int64_t b = bl_str_len(s);
        const char *t = bl_str_tail(s);
        const char *h = bl_str_heap((int32_t)(i % 97));
        const char *st = bl_str_static();
        const char *nn = bl_str_null();
        int64_t nc = (nn == NULL) ? 1 : 0;
        acc = (acc + a + b + (int64_t)strlen(t) + (int64_t)strlen(h) +
               bl_str_sum(h) + (int64_t)strlen(st) + nc) % 1000000007;
    }
    report("vm_str", n, t0, acc);
}

static void p_vm_struct(int64_t n)
{
    BPoint p0 = { 3, 4.5 }, p1 = { -1, 0.25 }, po = { 0, 0.0 };
    BVec2 v0 = { 1.5, 2.5 }, v1 = { -0.5, 4.0 };
    BPair pr = { 1, 2 };
    BF2 ff = { 1.5f, 2.5f };
    BBits bb = { true, false, true, false, true, false, true, false };
    int64_t acc = 0, i;
    double t0 = now_sec();
    for (i = 0; i < n; i++) {
        BPoint pd = bl_point_add(p0, p1);
        BVec2 vd = bl_vec_add(v0, v1);
        BPair qd = bl_pair_swap(pr);
        BF2 fd = bl_f2_mix(ff, 2.0f);
        BBits bd = bl_bits_flip(bb);
        double nrm = bl_point_norm(&p0);
        int32_t fr = bl_point_fill(&po);
        int64_t bt = (bd.b0 ? 1 : 0) + (bd.b1 ? 1 : 0) + (bd.b2 ? 1 : 0) +
                     (bd.b3 ? 1 : 0) + (bd.b4 ? 1 : 0) + (bd.b5 ? 1 : 0) +
                     (bd.b6 ? 1 : 0) + (bd.b7 ? 1 : 0);
        acc = (acc + pd.x + 10 + (int64_t)(pd.y * 100.0) +
               (int64_t)(vd.a * 100.0) + (int64_t)(vd.b * 100.0) +
               qd.a * 10 + qd.b + (int64_t)((double)fd.a * 100.0) +
               (int64_t)((double)fd.b * 100.0) + bt +
               (int64_t)(nrm * 100.0) + fr + po.x +
               (int64_t)(po.y * 100.0)) % 1000000007;
    }
    report("vm_struct", n, t0, acc);
}

static void p_vm_callbacks(int64_t n)
{
    int64_t acc = 0, i;
    double t0 = now_sec();
    for (i = 0; i < n; i++) {
        int32_t r1 = bl_apply_i32((int32_t)(i % 100), 5, ref_cb_i32);
        int64_t r2 = bl_apply_i64(i, 3, ref_cb_i64);
        double r3 = bl_apply_f64(2.5, 4.0, ref_cb_f64);
        float r4 = bl_apply_f32(1.5f, 2.5f, ref_cb_f32);
        bool r5 = bl_apply_bool((i % 2) == 0, true, ref_cb_bool);
        double r6 = bl_apply_mix((int32_t)(i % 9), 3.5, (i % 2) == 0, ref_cb_mix);
        int64_t r5v = r5 ? 1 : 0;
        acc = (acc + r1 + r2 + (int64_t)(r3 * 100.0) +
               (int64_t)((double)r4 * 100.0) + r5v +
               (int64_t)(r6 * 100.0)) % 1000000007;
    }
    report("vm_callbacks", n, t0, acc);
}

static void p_vm_callback_reentrant(int64_t n)
{
    int64_t acc = 0, i;
    double t0 = now_sec();
    for (i = 0; i < n; i++) {
        int32_t x = (int32_t)(i % 100);
        int32_t r1 = bl_apply_i32(x, 7, ref_cb_reent);
        int64_t sk;
        bl_sink_reset();
        bl_each(5, ref_cb_none);
        sk = bl_sink_get();
        acc = (acc + r1 + sk + i % 11) % 1000000007;
    }
    report("vm_callback_reentrant", n, t0, acc);
}

static void p_vm_errno(int64_t n)
{
    int64_t acc = 0, i;
    double t0 = now_sec();
    for (i = 0; i < n; i++) {
        int32_t r = bl_set_errno((int32_t)((i % 40) + 1));
        int e = errno;
        acc = (acc + (r + 10) + e) % 1000000007;
    }
    report("vm_errno", n, t0, acc);
}

static void p_vm_gauntlet(int64_t n)
{
    BxGfxWindow *win = create_window(320, 240, "bridge-stress");
    int32_t xs[8] = { 1, 5, -3, 9, 2, 7, 4, 6 };
    double ds[4] = { 0.5, 1.25, -2.0, 3.5 };
    BPoint p0 = { 3, 4.5 }, p1 = { -1, 0.25 }, po = { 0, 0.0 };
    void *h = NULL;
    int32_t oa = 0;
    int64_t ob = 0, acc = 0, i;
    double of = 0.0;
    bool ofl = false;
    float og = 0.0f;
    int32_t ek = 0, ea = 0, eb = 0;
    double t0;
    if (!win) {
        fprintf(stderr, "could not create window (shim built? SDL2 available?)\n");
        exit(1);
    }
    t0 = now_sec();
    for (i = 0; i < n; i++) {
        double mx = (double)(i % 100) * 0.037;
        double md = sin(mx) + cos(mx * 0.5) + sqrt(mx + 1.0);
        const char *sp = strchr("bridge-stress", 115);
        int64_t scl = sp ? (int64_t)strlen(sp) : 0;
        int64_t lc = (int64_t)strlen("gauntlet") + atoi("123") +
                     (int64_t)labs((long)(i % 1000)) + strcmp("a", "a") + 1 + scl;
        int64_t bs = bl_str_sum("gauntlet") + bl_i32((int32_t)(i % 1000), 7) +
                     bl_str_len(bl_str_static());
        BPoint pd = bl_point_add(p0, p1);
        int32_t fr = bl_point_fill(&po);
        int64_t ls = bl_sum_i32(xs, 8) +
                     (int64_t)(bl_dot_f64(ds, ds, 4) * 100.0);
        int32_t cb = bl_apply_i32((int32_t)(i % 100), 5, ref_cb_i32);
        int64_t oflv;
        float orf;
        int32_t ok;
        int64_t hs1;
        int32_t gp, inj, pr;
        bl_out_scalars((int32_t)(i % 50), &oa, &ob, &of, &ofl);
        orf = bl_out_f32(&og);
        oflv = ofl ? 1 : 0;
        ok = bl_make_into((int32_t)(i % 7), &h);
        hs1 = bl_step(h, 2);
        bl_close(h);
        fill_rect(win, (int)((i * 7) % 300), (int)((i * 13) % 220), 6, 6,
                  1052688 + (int)(i % 256) * 65793);
        draw_pixel(win, (int)((i * 3) % 320), (int)((i * 5) % 240), 16702650);
        gp = get_pixel(win, (int)((i * 3) % 320), (int)((i * 5) % 240));
        inj = inject_event(win, 3, (int)(i % 100), 0);
        ek = ea = eb = 0;
        pr = poll_event(win, &ek, &ea, &eb);
        if (i % 64 == 0) present(win);
        acc = (acc + (int64_t)((md + 10.0) * 100.0) + lc + bs + pd.x + 10 +
               (int64_t)(pd.y * 100.0) + fr + po.x +
               (int64_t)(po.y * 100.0) + ls + cb + (oa + 10) + ob +
               ((int64_t)(of * 100.0) + 1000000) + oflv +
               (int64_t)((double)og * 100.0) +
               (int64_t)((double)orf * 100.0) + ok + hs1 + gp + inj + pr +
               ek + ea) % 1000000007;
    }
    destroy_window(win);
    report("vm_gauntlet", n, t0, acc);
}

static int64_t scaled(int64_t base, int64_t pct)
{
    int64_t v = base * pct / 100;
    return v < 1 ? 1 : v;
}

int main(int argc, char **argv)
{
    int64_t pct = (argc > 1) ? atoll(argv[1]) : 100;
    if (pct < 1) pct = 1;
    p_native_scalars(scaled(1000000, pct));
    p_native_float(scaled(500000, pct));
    p_native_str(scaled(200000, pct));
    p_vm_out(scaled(400000, pct));
    p_vm_out_handle(scaled(150000, pct));
    p_vm_in_list(scaled(150000, pct));
    p_vm_in_list_big(scaled(5000, pct));
    p_vm_str(scaled(300000, pct));
    p_vm_struct(scaled(200000, pct));
    p_vm_callbacks(scaled(100000, pct));
    p_vm_callback_reentrant(scaled(80000, pct));
    p_vm_errno(scaled(400000, pct));
    p_vm_gauntlet(scaled(100000, pct));
    return 0;
}
