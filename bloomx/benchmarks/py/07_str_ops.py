# 07_str_ops — 200,000 x (str.replace + str.has)
n = 200000
t = "hello world bloomx"
hits = 0
i = 0
while i < n:
    tmp = t.replace("world", "earth")
    if "earth" in tmp:
        hits += 1
    i += 1
print(hits)
