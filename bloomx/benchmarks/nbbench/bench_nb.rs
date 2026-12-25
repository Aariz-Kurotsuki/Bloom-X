fn main() {
    let mut i: i64 = 0;
    let mut a: i64 = 0;
    let mut f: f64 = 0.0;
    for _k in 0..2_000_000 {
        i += 1;
        a = a + (i - 1_000_000).abs()
              + (((i % 17) as f64) + 0.5).round() as i64
              + (((i % 13) as f64) + 0.25).floor() as i64;
        f = f + (i as f64).sqrt() + (-(i as f64) * 0.5).abs();
        if i % 16 == 0 { f = f + 1.5f64.powf(2.0); }
    }
    println!("{} {} {}", a, f, i);
}
