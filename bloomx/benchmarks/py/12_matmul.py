# 12_matmul — 100x100 matrix multiply with half-integer valued floats
n = 100
A = []
B = []
i = 0
while i < n:
    ra = []
    rb = []
    j = 0
    while j < n:
        ra.append(((i * 7 + j * 3) % 10) * 0.5)
        rb.append(((i * 5 + j * 2) % 10) * 0.5)
        j += 1
    A.append(ra)
    B.append(rb)
    i += 1
C = []
i = 0
while i < n:
    row = []
    j = 0
    while j < n:
        s = 0.0
        k = 0
        while k < n:
            s = s + A[i][k] * B[k][j]
            k += 1
        row.append(s)
        j += 1
    C.append(row)
    i += 1
print(int(C[0][0] * 2), int(C[1][12] * 2), int(C[n - 1][n - 1] * 2))
