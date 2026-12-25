fn main() {
    let mut i: i64 = 0;
    let mut s: i64 = 0;
    while i < 2000000 {
        match i % 3 {
            0 => s += 1,
            1 => s += 2,
            _ => s += 3,
        }
        i += 1;
    }
    println!("{}", s);
}
