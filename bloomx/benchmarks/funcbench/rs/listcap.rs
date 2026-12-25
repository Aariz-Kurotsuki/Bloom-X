static BIAS: i64 = 17;
fn weighted(xs: &[i64], w: i64) -> i64 {
    let mut s: i64 = 0;
    for i in 0..xs.len() { s += (i as i64) * xs[i] * w; }
    s + BIAS
}
fn main() {
    let xs: Vec<i64> = (1..=20).collect();
    let mut k: i64 = 0;
    let mut t: i64 = 0;
    while k < 20000 { t += weighted(&xs, k % 4 + 1); k += 1; }
    println!("{}", t);
}
