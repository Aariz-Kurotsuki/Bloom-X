fn inc(x: i64) -> i64 { x + 1 }
fn dbl(x: i64) -> i64 { x * 2 }
fn noinline4(a: i64, b: i64, c: i64, d: i64) -> i64 { a * 2 + b * 3 + c * 5 + d * 7 }
fn outer(x: i64) -> i64 { noinline4(inc(x), dbl(x), inc(dbl(x)), dbl(inc(x))) }
fn main() { let mut s: i64 = 0; for i in 0..200000i64 { s += outer(i); } println!("{}", s); }
