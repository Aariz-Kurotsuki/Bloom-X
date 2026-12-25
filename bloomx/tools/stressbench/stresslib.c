/* stresslib.c — helper shared library for the BloomX stress benchmark.
 *
 * Exercises every FFI Stage 1 scalar type and the full SysV register set:
 *   - 6 mixed arguments (int32/int64/float64/float32/bool/int64)
 *   - int32 range-checked arguments and returns
 *   - float32 narrowing on input / widening on return
 *   - bool argument and bool return
 * All functions are pure and bounded so checksums agree with the C and Bun
 * baselines regardless of the language driving the loop.
 */
#include <stdint.h>
#include <stdbool.h>

int64_t sl_mix6(int32_t a, int64_t b, double x, float y, bool flag, int64_t c) {
    double v = (double)a * x + (double)b * 0.5 + (double)y + (double)c * 0.25;
    if (flag) v += 1.25;
    int64_t r = (int64_t)(v * 1000.0);
    r %= 1000003;
    if (r < 0) r += 1000003;
    return r;
}

double sl_fmix4(double a, double b, double c, double d) {
    return (a * b + c) / (1.0 + d);
}

int32_t sl_imix3(int32_t a, int32_t b, int32_t c) {
    return a * 3 + b * 5 - c;
}

bool sl_pred2(int32_t a, int32_t b) {
    return ((a * 3 + b) % 5) < 2;
}

float sl_f32mix2(float a, float b) {
    return a * b + 0.5f;
}
