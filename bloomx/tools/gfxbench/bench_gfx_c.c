/* bench_gfx_c.c — C direct-call baseline for the SDL2 shim benchmark.
 *
 * Usage: bench_gfx_c <workload> [n]
 * Prints one line: "c <workload> <n> <seconds> <checksum>"
 * Links shim/libbxgfx.so directly: same C functions, no FFI bridge, no VM.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void *create_window(int32_t w, int32_t h, const char *title);
void  draw_pixel(void *win, int32_t x, int32_t y, int32_t color);
void  fill_rect(void *win, int32_t x, int32_t y, int32_t w, int32_t h, int32_t color);
void  clear(void *win, int32_t color);
void  present(void *win);
int32_t get_pixel(void *win, int32_t x, int32_t y);
void  destroy_window(void *win);

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int64_t checksum(void *win) {
    int64_t total = 0;
    for (int64_t k = 0; k < 16; k++) {
        int32_t px = (int32_t)(40 + (k % 4) * 160);
        int32_t py = (int32_t)(30 + (k / 4) * 140);
        total += get_pixel(win, px, py);
    }
    return total;
}

int main(int argc, char **argv) {
    const char *wl = argc > 1 ? argv[1] : "fill_rect";
    int64_t n = argc > 2 ? atoll(argv[2]) : 200000;
    void *win = create_window(640, 480, "gfxbench");
    if (!win) {
        printf("could not create window\n");
        return 1;
    }
    clear(win, 1054752);
    int64_t i = 0, acc = 0;
    double t0 = 0.0;
    if (strcmp(wl, "fill_rect") == 0) {
        t0 = now_s();
        while (i < n) {
            int32_t c = (int32_t)(43605 + (i % 256) * 65536);
            fill_rect(win, (int32_t)((i * 17) % 600), (int32_t)((i * 29) % 440), 8, 8, c);
            i++;
        }
    } else if (strcmp(wl, "pixel") == 0) {
        t0 = now_s();
        while (i < n) {
            int32_t c = (int32_t)(43605 + (i % 256) * 65536);
            draw_pixel(win, (int32_t)((i * 17) % 640), (int32_t)((i * 29) % 480), c);
            i++;
        }
    } else if (strcmp(wl, "present") == 0) {
        t0 = now_s();
        while (i < n) {
            clear(win, 1054752);
            present(win);
            i++;
        }
    } else if (strcmp(wl, "get_pixel") == 0) {
        t0 = now_s();
        while (i < n) {
            acc += get_pixel(win, (int32_t)((i * 17) % 640), (int32_t)((i * 29) % 480));
            i++;
        }
    } else {
        printf("unknown workload: %s\n", wl);
        destroy_window(win);
        return 1;
    }
    double dt = now_s() - t0;
    int64_t cs = checksum(win);
    if (strcmp(wl, "get_pixel") == 0) cs += acc;
    printf("c %s %lld %.9f %lld\n", wl, (long long)n, dt, (long long)cs);
    destroy_window(win);
    return 0;
}
