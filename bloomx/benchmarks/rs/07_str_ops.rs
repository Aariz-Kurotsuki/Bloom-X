// 07_str_ops — 200,000 x (replace a word + substring search)
fn main() {
    let n = 200_000;
    let t = "hello world bloomx";
    let mut hits: i64 = 0;
    let mut i = 0;
    while i < n {
        let tmp = t.replace("world", "earth");
        if tmp.contains("earth") {
            hits = hits + 1;
        }
        i = i + 1;
    }
    println!("{}", hits);
}
