# 13_mandelbrot — 300x200 grid, 100 max iterations; sums iteration counts
w = 300
h = 200
maxit = 100
total = 0
y = 0
while y < h:
    ci = 2.0 * float(y) / float(h) - 1.0
    x = 0
    while x < w:
        cr = 2.5 * float(x) / float(w) - 2.0
        zr = 0.0
        zi = 0.0
        k = 0
        while k < maxit:
            tr = zr * zr - zi * zi + cr
            zi = 2.0 * zr * zi + ci
            zr = tr
            if zr * zr + zi * zi > 4.0:
                break
            k += 1
        total += k
        x += 1
    y += 1
print(total)
