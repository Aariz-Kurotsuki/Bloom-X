fn helper(a: i64, b: i64) -> i64 {
    let mut x = a * 3 + b;
    if x % 2 == 0 { x -= 1; }
    x = match x % 3 { 0 => x + 7, 1 => x - 5, _ => x + 1 };
    x + a
}
fn main() {
    let n: i64 = 300_000;
    let mut s: i64 = 0;
    let mut i: i64 = 0;
    while i < n { s = s + helper(i, 7) - helper(i, 3) % 5; i += 1; }
    println!("{}", s);
}
