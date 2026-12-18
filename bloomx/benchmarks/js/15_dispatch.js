// 15_dispatch — 1,000,000 indirect calls through an object of functions
function f0(x) { return x + 1; }
function f1(x) { return x * 2; }
function f2(x) { return x + 7; }
const table = { a: f0, b: f1, c: f2 };
const keys = "abc";
const n = 1000000;
let acc = 1;
let i = 0;
while (i < n) {
  const fn = table[keys[i % 3]];
  acc = fn(acc % 1009) % 1000003;
  i++;
}
console.log(acc);
