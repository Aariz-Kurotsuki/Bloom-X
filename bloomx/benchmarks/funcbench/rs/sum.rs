fn sum(n: i64, acc: i64) -> i64 { if n == 0 { acc } else { sum(n - 1, acc + n) } }
fn main() { let mut s: i64 = 0; for _ in 0..200 { s += sum(4000, 0); } println!("{}", s); }
