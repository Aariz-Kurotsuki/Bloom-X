# 10_quicksort — in-language quicksort (Hoare partition) of 20,000 LCG ints
n = 20000
arr = []
x = 42
i = 0
while i < n:
    x = (x * 48271) % 2147483647
    arr.append(x)
    i += 1

def qsort(lo, hi):
    if lo >= hi:
        return
    pivot = arr[(lo + hi) // 2]
    i = lo
    j = hi
    while i <= j:
        while arr[i] < pivot:
            i += 1
        while arr[j] > pivot:
            j -= 1
        if i <= j:
            t = arr[i]
            arr[i] = arr[j]
            arr[j] = t
            i += 1
            j -= 1
    if lo < j:
        qsort(lo, j)
    if i < hi:
        qsort(i, hi)

qsort(0, n - 1)

acc = 0
i = 0
while i < n:
    acc = (acc + arr[i] * (i % 7 + 1)) % 1000000007
    i += 1
print(acc)
