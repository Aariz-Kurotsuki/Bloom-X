// 01_loop_sum — 10M iterations of integer arithmetic in a while loop
fn main() {
    let n: i64 = 10_000_000;
    let mut i: i64 = 0;
    let mut acc: i64 = 0;
    while i < n {
        acc = acc + i * 2;
        i = i + 1;
    }
    println!("{}", acc);
}
