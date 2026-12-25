fn main() {
    let mut s: i64 = 0;
    let mut i: i64 = 0;
    while i < 2000000 { s += 1; i += 1; }
    println!("{}", s);
}
