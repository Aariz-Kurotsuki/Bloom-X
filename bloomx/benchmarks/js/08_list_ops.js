// 08_list_ops — 800K list.push then 800K list.pop
const n = 800000;
const lst = [];
let i = 0;
while (i < n) {
  lst.push(i);
  i++;
}
let tot = 0;
i = 0;
while (i < n) {
  tot += lst.pop();
  i++;
}
console.log(tot, lst.length);
