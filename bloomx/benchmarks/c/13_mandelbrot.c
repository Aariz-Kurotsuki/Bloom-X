/* 13_mandelbrot — 300x200 grid, 100 max iterations; sums iteration counts */
#include <stdio.h>
int main(void) {
    const int w = 300, h = 200, maxit = 100;
    long long total = 0;
    for (int y = 0; y < h; y++) {
        double ci = 2.0 * y / h - 1.0;
        for (int x = 0; x < w; x++) {
            double cr = 2.5 * x / w - 2.0;
            double zr = 0.0, zi = 0.0;
            int k = 0;
            while (k < maxit) {
                double tr = zr * zr - zi * zi + cr;
                zi = 2.0 * zr * zi + ci;
                zr = tr;
                if (zr * zr + zi * zi > 4.0) break;
                k++;
            }
            total += k;
        }
    }
    printf("%lld\n", total);
    return 0;
}
