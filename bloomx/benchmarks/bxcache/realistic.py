# realistic.py — Python equivalent of realistic.bx (outputs must match).

def mix(a, b):
    return (a * 31 + b) % 1000003


def clampv(x, lo, hi):
    if x < lo:
        return lo
    if x > hi:
        return hi
    return x


def classify(n):
    if n % 15 == 0:
        return "fizzbuzz"
    if n % 3 == 0:
        return "fizz"
    if n % 5 == 0:
        return "buzz"
    return "num"


def collatz(n):
    steps = 0
    while n != 1:
        if n % 2 == 0:
            n = n // 2
        else:
            n = 3 * n + 1
        steps += 1
    return steps


def gcd(a, b):
    while b != 0:
        t = b
        b = a % b
        a = t
    return a


def lcm(a, b):
    return a // gcd(a, b) * b


def is_prime(n):
    if n < 2:
        return False
    d = 2
    while d * d <= n:
        if n % d == 0:
            return False
        d += 1
    return True


def sum_sq(n):
    s = 0
    i = 1
    while i <= n:
        s = (s + i * i) % 1000003
        i += 1
    return s


def digit_sum(n):
    s = 0
    while n > 0:
        s = s + n % 10
        n = n // 10
    return s


def rev_num(n):
    r = 0
    while n > 0:
        r = r * 10 + n % 10
        n = n // 10
    return r


def fact(n):
    r = 1
    k = 2
    while k <= n:
        r = r * k % 1000003
        k += 1
    return r


def fib(n):
    a = 0
    b = 1
    k = 0
    while k < n:
        t = a + b
        a = b
        b = t
        k += 1
    return a


def tri(n):
    return n * (n + 1) // 2


def is_pal(n):
    return rev_num(n) == n


def pow_mod(a, e, m):
    r = 1
    base = a % m
    while e > 0:
        if e % 2 == 1:
            r = r * base % m
        base = base * base % m
        e = e // 2
    return r


def abs_diff(a, b):
    if a > b:
        return a - b
    return b - a


def max3(a, b, c):
    m = a
    if b > m:
        m = b
    if c > m:
        m = c
    return m


def min3(a, b, c):
    m = a
    if b < m:
        m = b
    if c < m:
        m = c
    return m


def bump(x):
    return (x + 17) % 1000003


def step_kind(n):
    k = n % 4
    if k == 0:
        return 3
    if k == 1:
        return 7
    if k == 2:
        return 11
    return 13


def weighted(n):
    return (n * n + n * 3 + 5) % 997


acc = 0
fb = 0
primes = 0
pals = 0
i = 0
while i < 300:
    acc = mix(acc, i)
    acc = (acc + clampv(i * 7 - 100, 0, 500)) % 1000003
    if classify(i) == "fizzbuzz":
        fb += 1
    acc = (acc + collatz((i % 50) + 1)) % 1000003
    acc = (acc + gcd((i % 97) + 1, 48)) % 1000003
    acc = (acc + lcm((i % 23) + 1, 6)) % 1000003
    if is_prime((i % 60) + 1):
        primes += 1
    acc = (acc + sum_sq(i % 30)) % 1000003
    acc = (acc + digit_sum(i * 13 + 7)) % 1000003
    acc = (acc + rev_num(i * 17 + 3)) % 1000003
    acc = (acc + fact(i % 12)) % 1000003
    acc = (acc + fib(i % 20)) % 1000003
    acc = (acc + tri(i % 40)) % 1000003
    if is_pal(i * 37 + 11):
        pals += 1
    acc = (acc + pow_mod((i % 11) + 2, (i % 9) + 1, 1009)) % 1000003
    acc = mix(acc, abs_diff(i, 500))
    acc = mix(acc, max3(i, i * 2, i + 7) - min3(i, i * 2, i + 7))
    acc = bump(acc)
    acc = mix(acc, step_kind(i))
    acc = (acc + weighted(i)) % 1000003
    i += 1
print(acc)
print(fb)
print(primes)
print(pals)
