// 06_str_concat — build a string by repeated concatenation (30,000 appends)
const n = 30000;
let s = "";
const piece = "ab";
let i = 0;
while (i < n) {
  s = s + piece;
  i++;
}
console.log(s.length);
