// 09_list_sort — sort 200,000 LCG pseudo-random ints with the built-in sort
const n = 200000;
const lst = [];
let x = 42;
let i = 0;
while (i < n) {
  x = (x * 48271) % 2147483647;
  lst.push(x);
  i++;
}
lst.sort((a, b) => a - b);
let acc = 0;
i = 0;
while (i < n) {
  acc = (acc + lst[i] * (i % 7 + 1)) % 1000000007;
  i++;
}
console.log(acc);
