// 05_sieve — sieve of Eratosthenes up to 800,000
const n = 800000;
const flags = new Uint8Array(n + 1);
let i = 0;
while (i <= n) { flags[i] = 1; i++; }
i = 2;
let count = 0;
while (i <= n) {
  if (flags[i] === 1) {
    count++;
    let j = i * i;
    while (j <= n) {
      flags[j] = 0;
      j += i;
    }
  }
  i++;
}
console.log(count);
