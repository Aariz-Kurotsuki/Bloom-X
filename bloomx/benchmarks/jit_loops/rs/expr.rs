// expr.rs — Rust reference for the JIT expression core benchmark (tools/jit_bench.c).
// Same three expressions, same inputs and iteration counts; prints ns/op.
use std::hint::black_box;
use std::time::Instant;

#[inline(never)]
fn e_int1(a: i64, b: i64, c: i64) -> i64 {
    a * b + c
}
#[inline(never)]
fn e_int2(a: i64, b: i64, c: i64) -> i64 {
    a * (b + c) - a / (b + 2) + c % 5
}
#[inline(never)]
fn e_flt1(a: f64, b: f64, c: f64) -> f64 {
    a * b + c * 0.5
}

fn main() {
    let n1: i64 = 3_000_000;
    let n2: i64 = 2_000_000;

    let t = Instant::now();
    let mut acc: i64 = 0;
    for i in 0..n1 {
        let a = (i & 1023) + 1;
        let b = ((i >> 3) & 255) + 2;
        let c = (i & 63) + 1;
        acc = acc.wrapping_add(black_box(e_int1(black_box(a), black_box(b), black_box(c))));
    }
    let dt = t.elapsed().as_secs_f64();
    println!("int1   3000000   {:7.2} ns/op   {}", dt / n1 as f64 * 1e9, acc);

    let t = Instant::now();
    let mut acc: i64 = 0;
    for i in 0..n2 {
        let a = (i & 1023) + 1;
        let b = ((i >> 3) & 255) + 2;
        let c = (i & 63) + 1;
        acc = acc.wrapping_add(black_box(e_int2(black_box(a), black_box(b), black_box(c))));
    }
    let dt = t.elapsed().as_secs_f64();
    println!("int2   2000000   {:7.2} ns/op   {}", dt / n2 as f64 * 1e9, acc);

    let t = Instant::now();
    let mut facc: f64 = 0.0;
    for i in 0..n2 {
        let a = (i & 1023) + 1;
        let b = ((i >> 3) & 255) + 2;
        let c = (i & 63) + 1;
        facc += black_box(e_flt1(black_box(a as f64), black_box(b as f64), black_box(c as f64)));
    }
    let dt = t.elapsed().as_secs_f64();
    println!("float  2000000   {:7.2} ns/op   {:.1}", dt / n2 as f64 * 1e9, facc);
}
