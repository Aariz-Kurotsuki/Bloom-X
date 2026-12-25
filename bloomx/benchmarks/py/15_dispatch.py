# 15_dispatch — 1,000,000 indirect calls through a dict of functions
def f0(x):
    return x + 1
def f1(x):
    return x * 2
def f2(x):
    return x + 7

table = {"a": f0, "b": f1, "c": f2}
keys = "abc"
n = 1000000
acc = 1
i = 0
while i < n:
    fn = table[keys[i % 3]]
    acc = fn(acc % 1009) % 1000003
    i += 1
print(acc)
