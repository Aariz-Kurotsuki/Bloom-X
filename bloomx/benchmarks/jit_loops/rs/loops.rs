// jit_loops — Rust reference for the BloomX JIT loop benchmarks.
// Usage: loops <int_loop|float_loop|int_cmp|float_cmp>
// Each loop is 2,000,000 iterations and prints the same checksum as the
// matching .bx script.
const N: i64 = 2_000_000;

fn int_loop() {
    let mut s: i64 = 0;
    let mut i: i64 = 0;
    while i < N {
        s = s + i * 3 + 7;
        i = i + 1;
    }
    println!("{}", s);
}

fn float_loop() {
    let mut s: f64 = 0.0;
    let mut i: i64 = 0;
    while i < N {
        s = s + (i as f64) * 0.5 + 7.0;
        i = i + 1;
    }
    println!("{:.1}", s);
}

fn int_cmp() {
    let mut n: i64 = 0;
    let mut i: i64 = 0;
    while i < N {
        if i * 3 + 7 > 1_500_000 {
            n = n + 1;
        }
        i = i + 1;
    }
    println!("{}", n);
}

fn float_cmp() {
    let mut s: f64 = 0.0;
    let mut i: i64 = 0;
    while i < N {
        if (i as f64) * 0.5 + 1.0 >= 500_000.0 {
            s = s + (i as f64) * 0.5 + 1.0;
        }
        i = i + 1;
    }
    println!("{:.1}", s);
}

fn main() {
    let which = std::env::args().nth(1).unwrap_or_else(|| "int_loop".to_string());
    match which.as_str() {
        "int_loop" => int_loop(),
        "float_loop" => float_loop(),
        "int_cmp" => int_cmp(),
        "float_cmp" => float_cmp(),
        _ => std::process::exit(2),
    }
}
