# 05_sieve — sieve of Eratosthenes up to 800,000
n = 800000
flags = [1] * (n + 1)
i = 2
count = 0
while i <= n:
    if flags[i]:
        count += 1
        j = i * i
        while j <= n:
            flags[j] = 0
            j += i
    i += 1
print(count)
