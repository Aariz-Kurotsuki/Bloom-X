# 08_list_ops — 800K list.push then 800K list.pop
n = 800000
lst = []
i = 0
while i < n:
    lst.append(i)
    i += 1
tot = 0
i = 0
while i < n:
    tot += lst.pop()
    i += 1
print(tot, len(lst))
