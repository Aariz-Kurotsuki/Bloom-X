fn g(x: i64) -> i64 { x * 3 + 1 }
fn f(x: i64) -> i64 { g(x) + g(x + 1) }
fn main() { let mut s: i64 = 0; for i in 0..400000i64 { s += f(i); } println!("{}", s); }
