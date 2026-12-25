// 05_sieve — sieve of Eratosthenes up to 800,000
fn main() {
    let n: usize = 800_000;
    let mut flags = vec![1u8; n + 1];
    let mut i: usize = 2;
    let mut count: i64 = 0;
    while i <= n {
        if flags[i] == 1 {
            count = count + 1;
            let mut j = i * i;
            while j <= n {
                flags[j] = 0;
                j = j + i;
            }
        }
        i = i + 1;
    }
    println!("{}", count);
}
