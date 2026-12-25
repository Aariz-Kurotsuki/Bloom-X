// 13_mandelbrot — 300x200 grid, 100 max iterations; sums iteration counts
fn main() {
    let w: usize = 300;
    let h: usize = 200;
    let maxit: usize = 100;
    let mut total: i64 = 0;
    let mut y: usize = 0;
    while y < h {
        let ci = 2.0 * (y as f64) / (h as f64) - 1.0;
        let mut x: usize = 0;
        while x < w {
            let cr = 2.5 * (x as f64) / (w as f64) - 2.0;
            let mut zr = 0.0f64;
            let mut zi = 0.0f64;
            let mut k: usize = 0;
            while k < maxit {
                let tr = zr * zr - zi * zi + cr;
                zi = 2.0 * zr * zi + ci;
                zr = tr;
                if zr * zr + zi * zi > 4.0 {
                    break;
                }
                k = k + 1;
            }
            total = total + (k as i64);
            x = x + 1;
        }
        y = y + 1;
    }
    println!("{}", total);
}
