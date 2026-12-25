fn fib(n: i64) -> i64 { if n < 2 { n } else { fib(n - 1) + fib(n - 2) } }
fn main() { let mut s: i64 = 0; for _ in 0..1 { s += fib(32); } println!("{}", s); }
