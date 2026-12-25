fn main() {
    let mut s: i64 = 0;
    let mut c: f64 = 2000000.0;
    while c > 0.0 { s += 1; c -= 1.0; }
    println!("{}", s);
}
