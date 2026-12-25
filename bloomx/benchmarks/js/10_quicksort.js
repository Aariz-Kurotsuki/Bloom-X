// 10_quicksort — in-language quicksort (Hoare partition) of 20,000 LCG ints
const n = 20000;
const arr = [];
let x = 42;
let i = 0;
while (i < n) {
  x = (x * 48271) % 2147483647;
  arr.push(x);
  i++;
}

function qsort(lo, hi) {
  if (lo >= hi) return;
  const pivot = arr[(lo + hi) >> 1];
  let i = lo, j = hi;
  while (i <= j) {
    while (arr[i] < pivot) i++;
    while (arr[j] > pivot) j--;
    if (i <= j) {
      const t = arr[i]; arr[i] = arr[j]; arr[j] = t;
      i++; j--;
    }
  }
  if (lo < j) qsort(lo, j);
  if (i < hi) qsort(i, hi);
}

qsort(0, n - 1);

let acc = 0;
i = 0;
while (i < n) {
  acc = (acc + arr[i] * (i % 7 + 1)) % 1000000007;
  i++;
}
console.log(acc);
