// 12_matmul — 100x100 matrix multiply with half-integer valued floats
fn main() {
    let n: usize = 100;
    let mut a = vec![0.0f64; n * n];
    let mut b = vec![0.0f64; n * n];
    let mut c = vec![0.0f64; n * n];
    let mut i: usize = 0;
    while i < n {
        let mut j: usize = 0;
        while j < n {
            a[i * n + j] = (((i * 7 + j * 3) % 10) as f64) * 0.5;
            b[i * n + j] = (((i * 5 + j * 2) % 10) as f64) * 0.5;
            j = j + 1;
        }
        i = i + 1;
    }
    i = 0;
    while i < n {
        let mut j: usize = 0;
        while j < n {
            let mut s = 0.0f64;
            let mut k: usize = 0;
            while k < n {
                s = s + a[i * n + k] * b[k * n + j];
                k = k + 1;
            }
            c[i * n + j] = s;
            j = j + 1;
        }
        i = i + 1;
    }
    println!(
        "{} {} {}",
        (c[0] * 2.0) as i64,
        (c[1 * n + 12] * 2.0) as i64,
        (c[(n - 1) * n + (n - 1)] * 2.0) as i64
    );
}
