// 13_mandelbrot — 300x200 grid, 100 max iterations; sums iteration counts
const w = 300, h = 200, maxit = 100;
let total = 0;
let y = 0;
while (y < h) {
  const ci = 2.0 * y / h - 1.0;
  let x = 0;
  while (x < w) {
    const cr = 2.5 * x / w - 2.0;
    let zr = 0.0, zi = 0.0, k = 0;
    while (k < maxit) {
      const tr = zr * zr - zi * zi + cr;
      zi = 2.0 * zr * zi + ci;
      zr = tr;
      if (zr * zr + zi * zi > 4.0) break;
      k++;
    }
    total += k;
    x++;
  }
  y++;
}
console.log(total);
