// tools/ffibench/bench_cos_bun.js — Bun built-in bun:ffi binding to libm cos().
import { dlopen, FFIType } from "bun:ffi";

const n = process.argv[2] ? parseInt(process.argv[2], 10) : 2000000;
const lib = dlopen("libm.so.6", {
  cos: { args: [FFIType.f64], returns: FFIType.f64 },
});
const cos = lib.symbols.cos;

function measure(label, useCos) {
  let x = 0.5;
  let acc = 0.0;
  const t0 = performance.now();
  if (useCos) {
    for (let i = 0; i < n; i++) { acc += cos(x); x += 1e-6; }
  } else {
    for (let i = 0; i < n; i++) { acc += x; x += 1e-6; }
  }
  const dt = (performance.now() - t0) / 1000;
  console.log(`${label} ${n} ${dt.toFixed(9)} ${acc.toPrecision(17)}`);
}

measure("bun_ffi", true);
measure("bun_plain", false);
