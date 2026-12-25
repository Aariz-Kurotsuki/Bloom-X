fn ev(n: i64) -> i64 { if n < 1 { 1 } else { 1 + od(n - 1) } }
fn od(n: i64) -> i64 { if n < 1 { 0 } else { 1 + ev(n - 1) } }
fn main() { let mut s: i64 = 0; for _ in 0..2000 { s += ev(60); } println!("{}", s); }
