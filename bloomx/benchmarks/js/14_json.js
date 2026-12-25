// 14_json — build 10,000 JSON objects, parse, stringify, re-parse, checksum
const n = 10000;
const parts = [];
let i = 0;
while (i < n) {
  const item = '{"id":' + i + ',"ok":true,"tags":["alpha","beta"],"score":' + (i * 1.5) + '}';
  parts.push(item);
  i++;
}
const text = "[" + parts.join(",") + "]";
const doc = JSON.parse(text);
const out = JSON.stringify(doc);
const doc2 = JSON.parse(out);
let sumIds = 0, sumScores = 0.0;
i = 0;
while (i < n) {
  const item = doc2[i];
  sumIds += item.id;
  sumScores += item.score;
  i++;
}
console.log(doc.length, doc2.length, sumIds, Math.round(sumScores * 2.0));
