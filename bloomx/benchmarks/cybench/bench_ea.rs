fn main() {
    let xs: Vec<i64> = (1..=1000).collect();
    let mut s: i64 = 0;
    let mut r: i64 = 0;
    for _ in 0..2000 {
        r += 1;
        for x in &xs { s += *x; }
    }
    println!("{} {}", s, r);
}
