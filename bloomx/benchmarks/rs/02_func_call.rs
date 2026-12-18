// 02_func_call — 5M calls to a small function
fn step(x: i64) -> i64 {
    x * 3 + 1
}

fn main() {
    let n: i64 = 5_000_000;
    let mut i: i64 = 0;
    let mut acc: i64 = 0;
    while i < n {
        acc = (acc + step(i)) % 1_000_000_007;
        i = i + 1;
    }
    println!("{}", acc);
}
