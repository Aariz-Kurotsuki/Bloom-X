#include <stdint.h>

int32_t sum4_i32(const int32_t *xs, int32_t n) {
    int32_t s = 0;
    for (int i = 0; i < n; i++) s += xs[i];
    return s;
}

typedef struct { int32_t x; double y; } Point;

Point add_point(Point a, Point b) {
    Point r = { a.x + b.x, a.y + b.y };
    return r;
}

double norm2_in(const Point *p) {
    return (double)p->x * (double)p->x + p->y * p->y;
}

int32_t fill_point(Point *p) {
    p->x = 7;
    p->y = 2.5;
    return 42;
}

int32_t apply_bin(int32_t x, int32_t y, int32_t (*f)(int32_t, int32_t)) {
    return f(x, y);
}
