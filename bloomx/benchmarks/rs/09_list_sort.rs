// 09_list_sort — sort 200,000 LCG pseudo-random ints with the standard sort
fn main() {
    let n: usize = 200_000;
    let mut lst: Vec<i64> = Vec::with_capacity(n);
    let mut x: i64 = 42;
    let mut i: usize = 0;
    while i < n {
        x = (x * 48271) % 2147483647;
        lst.push(x);
        i = i + 1;
    }
    lst.sort();
    let mut acc: i64 = 0;
    let mut j: usize = 0;
    while j < n {
        acc = (acc + lst[j] * ((j as i64) % 7 + 1)) % 1000000007;
        j = j + 1;
    }
    println!("{}", acc);
}
