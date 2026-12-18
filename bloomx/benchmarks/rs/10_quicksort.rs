// 10_quicksort — in-language quicksort (Hoare partition) of 20,000 LCG ints
fn qsort(arr: &mut Vec<i64>, lo: i64, hi: i64) {
    if lo >= hi {
        return;
    }
    let pivot = arr[((lo + hi) / 2) as usize];
    let mut i = lo;
    let mut j = hi;
    while i <= j {
        while arr[i as usize] < pivot {
            i = i + 1;
        }
        while arr[j as usize] > pivot {
            j = j - 1;
        }
        if i <= j {
            arr.swap(i as usize, j as usize);
            i = i + 1;
            j = j - 1;
        }
    }
    if lo < j {
        qsort(arr, lo, j);
    }
    if i < hi {
        qsort(arr, i, hi);
    }
}

fn main() {
    let n: usize = 20_000;
    let mut arr: Vec<i64> = Vec::with_capacity(n);
    let mut x: i64 = 42;
    let mut i: usize = 0;
    while i < n {
        x = (x * 48271) % 2147483647;
        arr.push(x);
        i = i + 1;
    }
    qsort(&mut arr, 0, (n - 1) as i64);
    let mut acc: i64 = 0;
    let mut j: usize = 0;
    while j < n {
        acc = (acc + arr[j] * ((j as i64) % 7 + 1)) % 1000000007;
        j = j + 1;
    }
    println!("{}", acc);
}
