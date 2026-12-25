// tools/stressbench/bench_stress_bun.js — Bun baseline for the stress bench.
//
// Usage: bun bench_stress_bun.js <workload> [n]
// Prints one line: "bun_<workload> <n> <seconds> <checksum...>"
// Uses bun:ffi for ffi_libm (libm) and ffi_mixed (stresslib.so) so the native
// call work matches the BloomX/C drivers; the kernels use plain JS loops.
import { dlopen, FFIType } from "bun:ffi";

const wl = process.argv[2] || "ffi_libm";
const n = process.argv[3] ? parseInt(process.argv[3], 10) : 1000000;

const libm = dlopen("libm.so.6", {
  cos: { args: [FFIType.f64], returns: FFIType.f64 },
  sin: { args: [FFIType.f64], returns: FFIType.f64 },
  sqrt: { args: [FFIType.f64], returns: FFIType.f64 },
  exp: { args: [FFIType.f64], returns: FFIType.f64 },
  log: { args: [FFIType.f64], returns: FFIType.f64 },
  pow: { args: [FFIType.f64, FFIType.f64], returns: FFIType.f64 },
  atan2: { args: [FFIType.f64, FFIType.f64], returns: FFIType.f64 },
  fmod: { args: [FFIType.f64, FFIType.f64], returns: FFIType.f64 },
  hypot: { args: [FFIType.f64, FFIType.f64], returns: FFIType.f64 },
});
const m = libm.symbols;

function ffiLibm() {
  let x = 0.5, y = 1.25, acc = 0.0;
  const t0 = performance.now();
  for (let i = 0; i < n; i++) {
    acc = acc + m.cos(x) + m.sin(y) + m.sqrt(x + 1.0) + m.exp(y * 0.01) + m.log(x + 2.0);
    acc = acc + m.pow(x + 0.5, 1.5) + m.atan2(y, x + 1.0) + m.fmod(x * 7.0, 1.25) + m.hypot(x, y);
    x = x + 0.000001;
    y = y + 0.0000005;
  }
  const dt = (performance.now() - t0) / 1000;
  console.log(`bun_ffi_libm ${n} ${dt.toFixed(9)} ${acc.toPrecision(17)}`);
}

function ffiMixed() {
  const slib = dlopen(import.meta.dir + "/stresslib.so", {
    sl_mix6: {
      args: [FFIType.i32, FFIType.i64, FFIType.f64, FFIType.f32, FFIType.bool, FFIType.i64],
      returns: FFIType.i64,
    },
    sl_fmix4: { args: [FFIType.f64, FFIType.f64, FFIType.f64, FFIType.f64], returns: FFIType.f64 },
    sl_imix3: { args: [FFIType.i32, FFIType.i32, FFIType.i32], returns: FFIType.i32 },
    sl_pred2: { args: [FFIType.i32, FFIType.i32], returns: FFIType.bool },
    sl_f32mix2: { args: [FFIType.f32, FFIType.f32], returns: FFIType.f32 },
  });
  const s = slib.symbols;
  let i = 0, fx = 0.5, fy = 0.25, ai = 0, af = 0.0, hits = 0;
  const t0 = performance.now();
  for (; i < n; i++) {
    const flag = (i % 2) === 0;
    const mix = s.sl_mix6(i, BigInt(i * 3), fx, fy, flag, BigInt(i + 7)); // BigInt (i64)
    const f = s.sl_fmix4(fx, fy, 1.5, 0.25);
    const q = s.sl_imix3(i, i + 1, i + 2);
    const p = s.sl_pred2(i, i + 3);
    const r = s.sl_f32mix2(fx, fy);
    ai = (ai + Number(mix) + q) % 1000000007;
    af = af + f + r;
    if (p) hits = hits + 1;
    fx = fx + 0.0000005;
    fy = fy + 0.00000025;
  }
  const dt = (performance.now() - t0) / 1000;
  console.log(`bun_ffi_mixed ${n} ${dt.toFixed(9)} ${ai} ${af.toPrecision(17)} ${hits}`);
}

function floatKernel() {
  let a = 0.1, b = 0.2, c = 0.3, d = 0.4, e = 0.5;
  let f = 0.6, g = 0.7, h = 0.8, x = 0.5, acc = 0.0;
  const t0 = performance.now();
  for (let i = 0; i < n; i++) {
    a = a + 0.000001 * (b - a);
    b = b + 0.000001 * (c - b);
    c = c + 0.000001 * (d - c);
    d = d + 0.000001 * (e - d);
    e = e + 0.000001 * (f - e);
    f = f + 0.000001 * (g - f);
    g = g + 0.000001 * (h - g);
    h = h + 0.000001 * (a - h);
    x = x * 0.999999 + 0.0000005;
    const p = ((((a * x + b) * x + c) * x + d) * x + e) * x + f;
    if (p > g) acc = acc + p + h; else acc = acc - p * 0.5;
  }
  const dt = (performance.now() - t0) / 1000;
  console.log(`bun_float_kernel ${n} ${dt.toFixed(9)} ${acc.toPrecision(17)}`);
}

function intKernel() {
  let a = 1, b = 2, c = 3, d = 4, e = 5, f = 6, acc = 0;
  const t0 = performance.now();
  for (let i = 0; i < n; i++) {
    a = (a * 48271 + 11) % 1000003;
    b = (b * 16807 + 7) % 1000033;
    c = (c * 69621 + 13) % 1000037;
    d = Math.floor((a + b) / 7);
    e = (c + d) % 997;
    if (a > b) f = f + e + 1; else f = (f + a) % 999983;
    acc = (acc + a + b + c + d + e + f) % 1000000007;
  }
  const dt = (performance.now() - t0) / 1000;
  console.log(`bun_int_kernel ${n} ${dt.toFixed(9)} ${acc}`);
}

function mix4(a, b, c, d) {
  return (a * 7 + b * 13 + c * 17 + d * 19) % 1000003;
}

function grid(nn) {
  let t = 0;
  for (let i = 0; i < nn; i++) {
    let j = 0;
    while (j < nn) {
      if (j === nn - 1) { t = t + i; j++; continue; }
      t = t + ((i * 3 + j * 5) % 1009);
      if (t > 900000000) break;
      j++;
    }
  }
  return t % 1000000007;
}

function calls() {
  let acc = 0;
  const t0 = performance.now();
  for (let i = 0; i < n; i++) {
    acc = (acc + mix4(i, i + 1, i + 2, i + 3)) % 1000000007;
    if ((i % 100000) === 0) acc = (acc + grid(12)) % 1000000007;
  }
  const dt = (performance.now() - t0) / 1000;
  console.log(`bun_calls ${n} ${dt.toFixed(9)} ${acc}`);
}

function fib(k) {
  if (k < 2) return k;
  return fib(k - 1) + fib(k - 2);
}

function recFib() {
  const t0 = performance.now();
  const r = fib(n);
  const dt = (performance.now() - t0) / 1000;
  console.log(`bun_rec_fib ${n} ${dt.toFixed(9)} ${r}`);
}

if (wl === "ffi_libm") ffiLibm();
else if (wl === "ffi_mixed") ffiMixed();
else if (wl === "float_kernel") floatKernel();
else if (wl === "int_kernel") intKernel();
else if (wl === "calls") calls();
else if (wl === "rec_fib") recFib();
else { console.error("unknown workload: " + wl); process.exit(2); }
