/* bench_aurora.c — C direct-call driver for the AURORA sky+water benchmark.
 *
 * Ports the same build_rows / build_ridge / build_columns / draw_sky /
 * draw_water functions as examples/06-ffi/gfx_aurora.bx and drives the same
 * shim/libbxgfx.so (linked directly: no FFI bridge, no interpreter).
 *
 * Usage: bench_aurora_c [label]
 * Prints: "<label> aurora 20 <seconds> <checksum>"
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void *create_window(int32_t w, int32_t h, const char *title);
void  fill_rect(void *win, int32_t x, int32_t y, int32_t w, int32_t h, int32_t color);
void  clear(void *win, int32_t color);
void  present(void *win);
int32_t get_pixel(void *win, int32_t x, int32_t y);
void  destroy_window(void *win);

#define W 640
#define H 400
#define CELL 4
#define GW 160
#define GH 100
#define HORIZON 72
#define MOON_X 134.0

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int32_t pack_rgb(double r, double g, double b) {
    if (r < 0.0) r = 0.0;
    if (g < 0.0) g = 0.0;
    if (b < 0.0) b = 0.0;
    if (r > 255.0) r = 255.0;
    if (g > 255.0) g = 255.0;
    if (b > 255.0) b = 255.0;
    return (int32_t)((long long)round(r) * 65536
                     + (long long)round(g) * 256 + (long long)round(b));
}

static const double WT[12] = {
    16.0, 195.0, 125.0, 110.0, 55.0, 80.0,
    140.0, 45.0, 195.0, 80.0, 60.0, 45.0
};

static double sr[HORIZON], sg[HORIZON], sb[HORIZON];
static double wr[GH], wg[GH], wb[GH];
static int ridge[GW];
static double ea[GW], eb[GW], ha[GW], hb[GW], ra[GW], rb[GW];
static double blo[GW], bhi[GW];

static void build_rows(void) {
    for (int y = 0; y < HORIZON; y++) {
        double u = y * 1.0 / (HORIZON - 1);
        double glow = u * u * u;
        sr[y] = 4.0 + 8.0 * u + 4.0 * u * u + 10.0 * glow;
        sg[y] = 6.0 + 11.0 * u + 11.0 * u * u + 6.0 * glow;
        sb[y] = 22.0 + 28.0 * u + 22.0 * u * u + 16.0 * glow;
    }
    for (int y = 0; y < GH; y++) {
        int k = y - HORIZON;
        if (k < 0) {
            wr[y] = 0.0; wg[y] = 0.0; wb[y] = 0.0;
        } else {
            double depth = k * 1.0 / (GH - HORIZON - 1);
            double line = 1.0 - depth * 6.0;
            if (line < 0.0) line = 0.0;
            wr[y] = 3.0 + 2.0 * depth + 20.0 * line;
            wg[y] = 8.0 + 5.0 * depth + 34.0 * line;
            wb[y] = 22.0 + 8.0 * depth + 30.0 * line;
        }
    }
}

static void build_ridge(void) {
    for (int x = 0; x < GW; x++) {
        double fx = x * 1.0;
        double v = 65.5 + 2.4 * sin(fx * 0.075 + 0.4)
                   + 1.4 * sin(fx * 0.17 + 2.1)
                   + 0.7 * sin(fx * 0.39 + 0.9);
        long long rv = llround(v);
        if (rv < 60) rv = 60;
        if (rv > 70) rv = 70;
        ridge[x] = (int)rv;
    }
}

static void build_columns(double t) {
    for (int x = 0; x < GW; x++) {
        double fx = x * 1.0;
        ea[x] = 38.0 + 8.5 * sin(fx * 0.045 + 0.8 * t)
                + 3.5 * sin(fx * 0.105 - 1.1 * t + 1.0)
                + 1.8 * sin(fx * 0.021 + 0.4 * t + 2.0);
        eb[x] = 49.0 + 6.5 * sin(fx * 0.058 - 0.6 * t + 2.2)
                + 2.8 * sin(fx * 0.13 + 0.95 * t + 0.3);
        ha[x] = 17.0 + 5.0 * sin(fx * 0.09 - 0.5 * t + 1.3);
        hb[x] = 11.0 + 3.0 * sin(fx * 0.11 + 0.7 * t + 2.0);
        ra[x] = 0.62 + 0.38 * fabs(sin(fx * 0.52 + 2.4 * t
                                       + 0.35 * cos(fx * 0.07 + 0.3 * t)));
        rb[x] = 0.55 + 0.45 * fabs(sin(fx * 0.37 - 1.8 * t + 0.7));
    }
    for (int i = 0; i < GW; i++) {
        double alo = ea[i] - ha[i];
        double blo_v = eb[i] - hb[i];
        double lo = alo;
        if (blo_v < lo) lo = blo_v;
        double ahi = ea[i] + 3.5;
        double bhi_v = eb[i] + 2.8;
        double hi = ahi;
        if (bhi_v > hi) hi = bhi_v;
        blo[i] = lo - 1.0;
        bhi[i] = hi + 1.0;
    }
}

static int draw_sky(void *win, int step) {
    const double ar = WT[0], ag = WT[1], ab = WT[2];
    const double acr = WT[3], acg = WT[4], acb = WT[5];
    const double br = WT[6], bg = WT[7], bb = WT[8];
    const double bcr = WT[9], bcg = WT[10], bcb = WT[11];
    const int cell = CELL;
    int drawn = 0;
    for (int cy = 0; cy < HORIZON; cy += step) {
        int px_row = cy * cell;
        int tile = cell * step;
        double base_r = sr[cy], base_g = sg[cy], base_b = sb[cy];
        double yf = cy * 1.0;
        int32_t base_col = pack_rgb(base_r, base_g, base_b);
        for (int cx = 0; cx < GW; cx += step) {
            int32_t col = base_col;
            int rg = ridge[cx];
            if (cy >= rg) {
                int below = cy - rg;
                double rv, gv, bv;
                if (below == 0) {
                    double rim = ra[cx], rim2 = rb[cx];
                    rv = 18.0 + 22.0 * rim + 12.0 * rim2;
                    gv = 30.0 + 54.0 * rim + 14.0 * rim2;
                    bv = 58.0 + 38.0 * rim + 44.0 * rim2;
                } else {
                    rv = 5.0 + 0.2 * below;
                    gv = 8.0 + 0.5 * below;
                    bv = 23.0 + 0.9 * below;
                }
                col = pack_rgb(rv, gv, bv);
            } else {
                double gA = 0.0, gB = 0.0;
                if (yf > blo[cx] && yf < bhi[cx]) {
                    double eav = ea[cx], hav = ha[cx], rav = ra[cx];
                    double ebv = eb[cx], hbv = hb[cx], rbv = rb[cx];
                    if (yf <= eav) {
                        double d = (eav - yf) / hav;
                        if (d < 1.0) { double k = 1.0 - d; gA = k * k * rav; }
                    } else {
                        double d = (yf - eav) / 3.5;
                        if (d < 1.0) { double k = 1.0 - d; gA = k * k * rav; }
                    }
                    if (yf <= ebv) {
                        double d = (ebv - yf) / hbv;
                        if (d < 1.0) { double k = 1.0 - d; gB = k * k * rbv; }
                    } else {
                        double d = (yf - ebv) / 2.8;
                        if (d < 1.0) { double k = 1.0 - d; gB = k * k * rbv; }
                    }
                }
                if (gA != 0.0 || gB != 0.0) {
                    double gA2 = gA * gA;
                    double gB2 = gB * gB;
                    double rA3 = gA2 * gA;
                    double rB3 = gB2 * gB;
                    double rv = base_r + ar * gA + acr * rA3 + br * gB + bcr * rB3;
                    double gv = base_g + ag * gA + acg * rA3 + bg * gB + bcg * rB3;
                    double bv = base_b + ab * gA + acb * rA3 + bb * gB + bcb * rB3;
                    if (gA > 0.72) {
                        double hi = (gA - 0.72) * 3.2;
                        rv = rv + 26.0 * hi;
                        gv = gv + 20.0 * hi;
                        bv = bv + 18.0 * hi;
                    }
                    col = pack_rgb(rv, gv, bv);
                }
            }
            fill_rect(win, cx * cell, px_row, tile, tile, col);
            drawn++;
        }
    }
    return drawn;
}

static int draw_water(void *win, double t, int step) {
    const double ar = WT[0], ag = WT[1], ab = WT[2];
    const double acr = WT[3], acg = WT[4], acb = WT[5];
    const double br = WT[6], bg = WT[7], bb = WT[8];
    const double bcr = WT[9], bcg = WT[10], bcb = WT[11];
    const int cell = CELL;
    const int gw = GW, hor = HORIZON, gh = GH;
    const int rows = gh - hor;
    double sh[GH - HORIZON], wob[GH - HORIZON];
    for (int k = 0; k < rows; k++) {
        double fk = k * 1.0;
        sh[k] = 0.74 + 0.20 * sin(fk * 0.85 + 2.1 * t)
                + 0.08 * cos(fk * 2.2 - 1.4 * t);
        wob[k] = round(2.1 * sin(fk * 0.72 + 1.9 * t));
    }
    int drawn = 0;
    int moon_cx = (int)llround(MOON_X);
    for (int cy = hor; cy < gh; cy += step) {
        int krow = cy - hor;
        int px_row = cy * cell;
        int tile = cell * step;
        double mir_y = hor - (krow + 1) * 1.45;
        double fade = 1.0 - 0.52 * krow / (rows - 1);
        double row_sh = sh[krow];
        double refl = 0.48 * row_sh * fade;
        int wobble = (int)wob[krow];
        double base_r = wr[cy], base_g = wg[cy], base_b = wb[cy];
        int32_t base_col = pack_rgb(base_r, base_g, base_b);
        for (int cx = 0; cx < gw; cx += step) {
            int sx = cx + wobble;
            if (sx < 0) sx = 0;
            if (sx >= gw) sx = gw - 1;
            double gA = 0.0, gB = 0.0;
            int dm = abs(cx - moon_cx);
            int has_road = dm < 7;
            if (mir_y > blo[sx] && mir_y < bhi[sx]) {
                double eav = ea[sx], hav = ha[sx], rav = ra[sx];
                double ebv = eb[sx], hbv = hb[sx], rbv = rb[sx];
                if (mir_y <= eav) {
                    double d = (eav - mir_y) / hav;
                    if (d < 1.0) { double kk = 1.0 - d; gA = kk * kk * rav; }
                } else {
                    double d = (mir_y - eav) / 3.5;
                    if (d < 1.0) { double kk = 1.0 - d; gA = kk * kk * rav; }
                }
                if (mir_y <= ebv) {
                    double d = (ebv - mir_y) / hbv;
                    if (d < 1.0) { double kk = 1.0 - d; gB = kk * kk * rbv; }
                } else {
                    double d = (mir_y - ebv) / 2.8;
                    if (d < 1.0) { double kk = 1.0 - d; gB = kk * kk * rbv; }
                }
            }
            int32_t col = base_col;
            if (gA != 0.0 || gB != 0.0 || has_road) {
                double rv = base_r, gv = base_g, bv = base_b;
                if (gA != 0.0 || gB != 0.0) {
                    double gA2 = gA * gA;
                    double gB2 = gB * gB;
                    double rA3 = gA2 * gA;
                    double rB3 = gB2 * gB;
                    rv = base_r + (ar * gA + acr * rA3 + br * gB + bcr * rB3) * refl;
                    gv = base_g + (ag * gA + acg * rA3 + bg * gB + bcg * rB3) * refl;
                    bv = base_b + (ab * gA + acb * rA3 + bb * gB + bcb * rB3) * refl;
                }
                if (has_road) {
                    double mw = (7.0 - dm) / 7.0;
                    double path = mw * mw * row_sh * fade;
                    rv = rv + 135.0 * path;
                    gv = gv + 118.0 * path;
                    bv = bv + 78.0 * path;
                }
                col = pack_rgb(rv, gv, bv);
            }
            fill_rect(win, cx * cell, px_row, tile, tile, col);
            drawn++;
        }
    }
    return drawn;
}

int main(int argc, char **argv) {
    const char *label = argc > 1 ? argv[1] : "c";
    void *win = create_window(W, H, "aurora_bench");
    if (!win) {
        printf("could not create window\n");
        return 1;
    }
    build_rows();
    build_ridge();
    const int frames = 20;
    double t0 = now_s();
    for (int f = 0; f < frames; f++) {
        double t = 2.4 + f * 0.016;
        build_columns(t);
        clear(win, 0);
        draw_sky(win, 1);
        draw_water(win, t, 1);
        present(win);
    }
    double dt = now_s() - t0;
    int64_t cs = 0;
    for (int k = 0; k < 16; k++) {
        int px = 40 + (k % 4) * 120;
        int py = 60 + (k / 4) * 88;
        cs += get_pixel(win, px, py);
    }
    /* Full-framebuffer rolling hash (32-bit): h = h*16777619 + byte, bytes R,G,B. */
    uint32_t fh = 2166136261u;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int c = get_pixel(win, x, y);
            if (c < 0) c = 0;
            fh = fh * 16777619u + (uint32_t)(c & 255);
            fh = fh * 16777619u + (uint32_t)((c >> 8) & 255);
            fh = fh * 16777619u + (uint32_t)((c >> 16) & 255);
        }
    }
    printf("%s aurora %d %.17g %lld %u\n", label, frames, dt, (long long)cs, fh);
    destroy_window(win);
    return 0;
}
