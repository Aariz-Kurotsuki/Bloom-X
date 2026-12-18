// 15_dispatch — 1,000,000 indirect calls through a table of function pointers
fn f0(x: i64) -> i64 {
    x + 1
}
fn f1(x: i64) -> i64 {
    x * 2
}
fn f2(x: i64) -> i64 {
    x + 7
}

fn main() {
    let table: [fn(i64) -> i64; 3] = [f0, f1, f2];
    let n: i64 = 1_000_000;
    let mut acc: i64 = 1;
    let mut i: i64 = 0;
    while i < n {
        let f = table[(i % 3) as usize];
        acc = f(acc % 1009) % 1000003;
        i = i + 1;
    }
    println!("{}", acc);
}
