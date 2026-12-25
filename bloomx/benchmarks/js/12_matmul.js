// 12_matmul — 100x100 matrix multiply with half-integer valued floats
const n = 100;
const A = [], B = [];
let i = 0;
while (i < n) {
  const ra = [], rb = [];
  let j = 0;
  while (j < n) {
    ra.push(((i * 7 + j * 3) % 10) * 0.5);
    rb.push(((i * 5 + j * 2) % 10) * 0.5);
    j++;
  }
  A.push(ra); B.push(rb);
  i++;
}
const C = [];
i = 0;
while (i < n) {
  const row = [];
  const Ai = A[i];
  let j = 0;
  while (j < n) {
    let s = 0.0;
    let k = 0;
    while (k < n) {
      s = s + Ai[k] * B[k][j];
      k++;
    }
    row.push(s);
    j++;
  }
  C.push(row);
  i++;
}
console.log(Math.trunc(C[0][0] * 2), Math.trunc(C[1][12] * 2), Math.trunc(C[n - 1][n - 1] * 2));
