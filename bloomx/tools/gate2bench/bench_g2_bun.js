// bench_g2_bun.js — Bun bun:ffi bridge baseline for the Gate 2 FFI benchmark.
//
// Usage: bun bench_g2_bun.js <workload> [n]
// Prints one line: "bun <workload> <n> <seconds> <checksums...>"
// bun:ffi has no errno accessor, so errno_set / errno_clean print nothing
// (the report marks them n/a for Bun).
import { dlopen, FFIType } from "bun:ffi";

const wl = process.argv[2] ?? "str_arg";
const n = process.argv[3] ? parseInt(process.argv[3], 10) : 500000;
const MOD = 1000000007;
const S_BYTES = Buffer.from("abcdefghijklmnopqrstuvwxyz0123456789\0");

const { symbols: S } = dlopen("./g2lib.so", {
  g2_greet: { args: [], returns: FFIType.cstring },
  g2_offset: { args: [FFIType.cstring, FFIType.i64], returns: FFIType.cstring },
  g2_maybe: { args: [FFIType.i64], returns: FFIType.cstring },
  g2_strlen: { args: [FFIType.cstring], returns: FFIType.i64 },
  g2_bump: { args: [FFIType.i64], returns: FFIType.void },
  g2_counter_get: { args: [], returns: FFIType.i64 },
  g2_set_errno: { args: [FFIType.i64], returns: FFIType.i64 },
  g2_ok: { args: [], returns: FFIType.i64 },
  g2_imix3: { args: [FFIType.i32, FFIType.i32, FFIType.i32], returns: FFIType.i32 },
  g2_echo_i64: { args: [FFIType.i64], returns: FFIType.i64 },
  g2_echo_f64: { args: [FFIType.f64], returns: FFIType.f64 },
  g2_is_nan: { args: [FFIType.f64], returns: FFIType.i64 },
  g2_from_bits64: { args: [FFIType.i64], returns: FFIType.f64 },
});

function out(dt, ...ck) {
  console.log("bun", wl, n, dt.toFixed(9), ...ck.map(String));
}

if (wl === "str_arg") {
  let acc = 0;
  const t0 = performance.now();
  for (let i = 0; i < n; i++) acc = (acc + Number(S.g2_strlen(S_BYTES))) % MOD;
  out((performance.now() - t0) / 1000, acc);
} else if (wl === "str_return_static") {
  let acc = 0;
  const t0 = performance.now();
  for (let i = 0; i < n; i++) acc = (acc + S.g2_greet().length) % MOD;
  out((performance.now() - t0) / 1000, acc);
} else if (wl === "str_return_offset") {
  let acc = 0;
  const t0 = performance.now();
  for (let i = 0; i < n; i++) acc = (acc + S.g2_offset(S_BYTES, 5n).length) % MOD;
  out((performance.now() - t0) / 1000, acc);
} else if (wl === "str_return_null") {
  let hits = 0, nones = 0;
  const t0 = performance.now();
  for (let i = 0; i < n; i++) {
    const r = S.g2_maybe(BigInt(i % 2));
    if (r == null) nones++; else hits++;
  }
  out((performance.now() - t0) / 1000, hits, nones);
} else if (wl === "none_return") {
  let nones = 0;
  const t0 = performance.now();
  for (let i = 0; i < n; i++) {
    if (S.g2_bump(1n) === undefined) nones++;
  }
  const dt = (performance.now() - t0) / 1000;
  out(dt, nones, Number(S.g2_counter_get()) % MOD);
} else if (wl === "errno_set" || wl === "errno_clean") {
  // bun:ffi does not expose C errno; nothing printed.
  process.exit(0);
} else if (wl === "native_int3") {
  let acc = 0;
  const t0 = performance.now();
  for (let i = 0; i < n; i++) {
    acc = (acc + S.g2_imix3(i % 1000000, (i + 1) % 1000000, (i + 2) % 1000000)) % MOD;
  }
  out((performance.now() - t0) / 1000, acc);
} else if (wl === "native_float") {
  let x = 0.5, acc = 0.0;
  const t0 = performance.now();
  for (let i = 0; i < n; i++) { acc += S.g2_echo_f64(x); x += 0.5; }
  out((performance.now() - t0) / 1000, Math.trunc(acc));
} else if (wl === "edge_i64") {
  const base = 9007199254740993n;
  let acc = 0;
  const t0 = performance.now();
  for (let i = 0; i < n; i++) {
    const v = S.g2_echo_i64(base + BigInt(i % 7));
    acc = (acc + Number(v % 1000003n)) % MOD;
  }
  out((performance.now() - t0) / 1000, acc);
} else if (wl === "edge_f64") {
  const nanv = S.g2_from_bits64(9221120237041090560n);
  const infv = S.g2_from_bits64(9218868437227405312n);
  let nacc = 0, iacc = 0, facc = 0.0;
  const t0 = performance.now();
  for (let i = 0; i < n; i++) {
    nacc += Number(S.g2_is_nan(nanv));
    iacc += Number(S.g2_is_nan(infv));
    facc += S.g2_echo_f64(1.5);
  }
  out((performance.now() - t0) / 1000, nacc, iacc, Math.trunc(facc));
} else {
  process.stderr.write(`unknown workload: ${wl}\n`);
  process.exit(2);
}
