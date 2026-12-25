# 14_json — build 10,000 JSON objects, parse, stringify, re-parse, checksum
import json

n = 10000
parts = []
i = 0
while i < n:
    item = '{"id":' + str(i) + ',"ok":true,"tags":["alpha","beta"],"score":' + str(float(i) * 1.5) + '}'
    parts.append(item)
    i += 1
text = "[" + ",".join(parts) + "]"
doc = json.loads(text)
out = json.dumps(doc, separators=(",", ":"))
doc2 = json.loads(out)
sum_ids = 0
sum_scores = 0.0
i = 0
while i < n:
    item = doc2[i]
    sum_ids += item["id"]
    sum_scores += item["score"]
    i += 1
print(len(doc), len(doc2), sum_ids, int(sum_scores * 2.0))
