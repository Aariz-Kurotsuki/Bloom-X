// 11_map_ops — 100,000 string-key inserts and lookups in a hash map
use std::collections::HashMap;

fn main() {
    let n: i64 = 100_000;
    let mut m: HashMap<String, i64> = HashMap::with_capacity(n as usize);
    let mut i: i64 = 0;
    while i < n {
        m.insert(format!("k{}", i), i * 2);
        i = i + 1;
    }
    let mut acc: i64 = 0;
    i = 0;
    while i < n {
        acc = acc + m[&format!("k{}", i)];
        i = i + 1;
    }
    println!("{} {}", m.len(), acc);
}
