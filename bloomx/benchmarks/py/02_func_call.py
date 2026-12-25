# 02_func_call — 5M calls to a small function
def step(x):
    return x * 3 + 1

n = 5000000
i = 0
acc = 0
while i < n:
    acc = (acc + step(i)) % 1000000007
    i += 1
print(acc)
