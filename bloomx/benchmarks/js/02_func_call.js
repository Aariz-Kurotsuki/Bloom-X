// 02_func_call — 5M calls to a small function
function step(x) { return x * 3 + 1; }
const n = 5000000;
let i = 0, acc = 0;
while (i < n) {
  acc = (acc + step(i)) % 1000000007;
  i++;
}
console.log(acc);
