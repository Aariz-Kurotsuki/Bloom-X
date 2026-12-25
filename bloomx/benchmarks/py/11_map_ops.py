# 11_map_ops — 100,000 string-key inserts and lookups in a dict
n = 100000
m = {}
i = 0
while i < n:
    m["k" + str(i)] = i * 2
    i += 1
acc = 0
i = 0
while i < n:
    acc += m["k" + str(i)]
    i += 1
print(len(m), acc)
