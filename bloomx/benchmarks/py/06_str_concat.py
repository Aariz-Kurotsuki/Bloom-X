# 06_str_concat — build a string by repeated concatenation (30,000 appends)
n = 30000
s = ""
piece = "ab"
i = 0
while i < n:
    s = s + piece
    i += 1
print(len(s))
