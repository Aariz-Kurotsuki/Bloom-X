/* realistic.c — C equivalent of realistic.bx (outputs must match). */
#include <stdio.h>
#include <string.h>

static long long mix(long long a, long long b) { return (a * 31 + b) % 1000003; }

static long long clampv(long long x, long long lo, long long hi) {
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

static const char *classify(long long n) {
    if (n % 15 == 0) return "fizzbuzz";
    if (n % 3 == 0) return "fizz";
    if (n % 5 == 0) return "buzz";
    return "num";
}

static long long collatz(long long n) {
    long long steps = 0;
    while (n != 1) {
        if (n % 2 == 0) n = n / 2;
        else n = 3 * n + 1;
        steps++;
    }
    return steps;
}

static long long gcd(long long a, long long b) {
    while (b != 0) {
        long long t = b;
        b = a % b;
        a = t;
    }
    return a;
}

static long long lcm(long long a, long long b) { return a / gcd(a, b) * b; }

static int is_prime(long long n) {
    if (n < 2) return 0;
    long long d = 2;
    while (d * d <= n) {
        if (n % d == 0) return 0;
        d++;
    }
    return 1;
}

static long long sum_sq(long long n) {
    long long s = 0, i = 1;
    while (i <= n) {
        s = (s + i * i) % 1000003;
        i++;
    }
    return s;
}

static long long digit_sum(long long n) {
    long long s = 0;
    while (n > 0) {
        s = s + n % 10;
        n = n / 10;
    }
    return s;
}

static long long rev_num(long long n) {
    long long r = 0;
    while (n > 0) {
        r = r * 10 + n % 10;
        n = n / 10;
    }
    return r;
}

static long long fact(long long n) {
    long long r = 1, k = 2;
    while (k <= n) {
        r = r * k % 1000003;
        k++;
    }
    return r;
}

static long long fib(long long n) {
    long long a = 0, b = 1, k = 0;
    while (k < n) {
        long long t = a + b;
        a = b;
        b = t;
        k++;
    }
    return a;
}

static long long tri(long long n) { return n * (n + 1) / 2; }

static int is_pal(long long n) { return rev_num(n) == n; }

static long long pow_mod(long long a, long long e, long long m) {
    long long r = 1, base = a % m;
    while (e > 0) {
        if (e % 2 == 1) r = r * base % m;
        base = base * base % m;
        e = e / 2;
    }
    return r;
}

static long long abs_diff(long long a, long long b) {
    if (a > b) return a - b;
    return b - a;
}

static long long max3(long long a, long long b, long long c) {
    long long m = a;
    if (b > m) m = b;
    if (c > m) m = c;
    return m;
}

static long long min3(long long a, long long b, long long c) {
    long long m = a;
    if (b < m) m = b;
    if (c < m) m = c;
    return m;
}

static long long bump(long long x) { return (x + 17) % 1000003; }

static long long step_kind(long long n) {
    long long k = n % 4;
    if (k == 0) return 3;
    if (k == 1) return 7;
    if (k == 2) return 11;
    return 13;
}

static long long weighted(long long n) { return (n * n + n * 3 + 5) % 997; }

int main(void) {
    long long acc = 0, fb = 0, primes = 0, pals = 0, i = 0;
    while (i < 300) {
        acc = mix(acc, i);
        acc = (acc + clampv(i * 7 - 100, 0, 500)) % 1000003;
        if (strcmp(classify(i), "fizzbuzz") == 0) fb++;
        acc = (acc + collatz((i % 50) + 1)) % 1000003;
        acc = (acc + gcd((i % 97) + 1, 48)) % 1000003;
        acc = (acc + lcm((i % 23) + 1, 6)) % 1000003;
        if (is_prime((i % 60) + 1)) primes++;
        acc = (acc + sum_sq(i % 30)) % 1000003;
        acc = (acc + digit_sum(i * 13 + 7)) % 1000003;
        acc = (acc + rev_num(i * 17 + 3)) % 1000003;
        acc = (acc + fact(i % 12)) % 1000003;
        acc = (acc + fib(i % 20)) % 1000003;
        acc = (acc + tri(i % 40)) % 1000003;
        if (is_pal(i * 37 + 11)) pals++;
        acc = (acc + pow_mod((i % 11) + 2, (i % 9) + 1, 1009)) % 1000003;
        acc = mix(acc, abs_diff(i, 500));
        acc = mix(acc, max3(i, i * 2, i + 7) - min3(i, i * 2, i + 7));
        acc = bump(acc);
        acc = mix(acc, step_kind(i));
        acc = (acc + weighted(i)) % 1000003;
        i++;
    }
    printf("%lld\n%lld\n%lld\n%lld\n", acc, fb, primes, pals);
    return 0;
}
