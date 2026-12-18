// 01_loop_sum — 10M iterations of integer arithmetic in a while loop
const n = 10000000;
let i = 0, acc = 0;
while (i < n) {
  acc = acc + i * 2;
  i++;
}
console.log(acc);
