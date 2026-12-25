fn imax(a: i64, b: i64) -> i64 { if a > b { a } else { b } }
fn imin(a: i64, b: i64) -> i64 { if a < b { a } else { b } }
fn fmax2(a: f64, b: f64) -> f64 { if a > b { a } else { b } }
fn fmin2(a: f64, b: f64) -> f64 { if a < b { a } else { b } }
fn clamp(x: f64, lo: f64, hi: f64) -> f64 {
    if x < lo { return lo; }
    if x > hi { return hi; }
    x
}
fn main() {
    let mut i: i64 = 0;
    let mut s: i64 = 0;
    let mut f: f64 = 0.0;
    for _ in 0..2000000 {
        i += 1;
        s += imax(i, 1000000) + imin(i * 2, 1500000);
        f += fmax2(i as f64 * 0.5, 100000.0) + fmin2(i as f64, 250000.0)
            + 1.5 * 1.5 + clamp(i as f64 * 0.25, 0.0, 100000.0);
    }
    println!("{} {} {}", s, f, i);
}
