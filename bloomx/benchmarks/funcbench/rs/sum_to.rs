fn sum_to(n: i64) -> i64 {
    let mut s: i64 = 0;
    let mut i: i64 = 0;
    while i < n { s += i; i += 1; }
    s
}
fn main() {
    let mut k: i64 = 0;
    let mut t: i64 = 0;
    while k < 100000 { t += sum_to(1000); k += 1; }
    println!("{}", t);
}
