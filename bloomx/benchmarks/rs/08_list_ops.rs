// 08_list_ops — 800K list.push then 800K list.pop
fn main() {
    let n: usize = 800_000;
    let mut lst: Vec<i64> = Vec::with_capacity(n);
    let mut i: i64 = 0;
    while (i as usize) < n {
        lst.push(i);
        i = i + 1;
    }
    let mut tot: i64 = 0;
    let mut k = 0;
    while k < n {
        tot = tot + lst.pop().unwrap();
        k = k + 1;
    }
    println!("{} {}", tot, lst.len());
}
