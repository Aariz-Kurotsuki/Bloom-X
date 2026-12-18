// 06_str_concat — build a string by repeated concatenation (30,000 appends)
fn main() {
    let n = 30_000;
    let mut s = String::with_capacity(n * 2);
    let piece = "ab";
    for _ in 0..n {
        s.push_str(piece);
    }
    println!("{}", s.len());
}
