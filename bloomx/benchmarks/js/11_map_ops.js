// 11_map_ops — 100,000 string-key inserts and lookups in a Map
const n = 100000;
const m = new Map();
let i = 0;
while (i < n) {
  m.set("k" + i, i * 2);
  i++;
}
let acc = 0;
i = 0;
while (i < n) {
  acc += m.get("k" + i);
  i++;
}
console.log(m.size, acc);
