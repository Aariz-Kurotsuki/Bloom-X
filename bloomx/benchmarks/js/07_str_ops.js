// 07_str_ops — 200,000 x (str.replace + str.has)
const n = 200000;
const t = "hello world bloomx";
let hits = 0;
let i = 0;
while (i < n) {
  const tmp = t.replace("world", "earth");
  if (tmp.includes("earth")) hits++;
  i++;
}
console.log(hits);
