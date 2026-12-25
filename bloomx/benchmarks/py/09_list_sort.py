# 09_list_sort — sort 200,000 LCG pseudo-random ints with the built-in sort
n = 200000
lst = []
x = 42
i = 0
while i < n:
    x = (x * 48271) % 2147483647
    lst.append(x)
    i += 1
lst.sort()
acc = 0
i = 0
while i < n:
    acc = (acc + lst[i] * (i % 7 + 1)) % 1000000007
    i += 1
print(acc)
