# 01_loop_sum — 10M iterations of integer arithmetic in a while loop
n = 10000000
i = 0
acc = 0
while i < n:
    acc = acc + i * 2
    i += 1
print(acc)
