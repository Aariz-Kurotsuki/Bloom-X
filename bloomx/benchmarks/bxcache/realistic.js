// realistic.js — JavaScript equivalent of realistic.bx (outputs must match).

function mix(a, b) { return (a * 31 + b) % 1000003; }

function clampv(x, lo, hi) {
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

function classify(n) {
    if (n % 15 === 0) return "fizzbuzz";
    if (n % 3 === 0) return "fizz";
    if (n % 5 === 0) return "buzz";
    return "num";
}

function collatz(n) {
    let steps = 0;
    while (n !== 1) {
        if (n % 2 === 0) n = Math.floor(n / 2);
        else n = 3 * n + 1;
        steps++;
    }
    return steps;
}

function gcd(a, b) {
    while (b !== 0) {
        const t = b;
        b = a % b;
        a = t;
    }
    return a;
}

function lcm(a, b) { return Math.floor(a / gcd(a, b)) * b; }

function is_prime(n) {
    if (n < 2) return false;
    let d = 2;
    while (d * d <= n) {
        if (n % d === 0) return false;
        d++;
    }
    return true;
}

function sum_sq(n) {
    let s = 0;
    let i = 1;
    while (i <= n) {
        s = (s + i * i) % 1000003;
        i++;
    }
    return s;
}

function digit_sum(n) {
    let s = 0;
    while (n > 0) {
        s = s + n % 10;
        n = Math.floor(n / 10);
    }
    return s;
}

function rev_num(n) {
    let r = 0;
    while (n > 0) {
        r = r * 10 + n % 10;
        n = Math.floor(n / 10);
    }
    return r;
}

function fact(n) {
    let r = 1;
    let k = 2;
    while (k <= n) {
        r = r * k % 1000003;
        k++;
    }
    return r;
}

function fib(n) {
    let a = 0;
    let b = 1;
    let k = 0;
    while (k < n) {
        const t = a + b;
        a = b;
        b = t;
        k++;
    }
    return a;
}

function tri(n) { return Math.floor(n * (n + 1) / 2); }

function is_pal(n) { return rev_num(n) === n; }

function pow_mod(a, e, m) {
    let r = 1;
    let base = a % m;
    while (e > 0) {
        if (e % 2 === 1) r = r * base % m;
        base = base * base % m;
        e = Math.floor(e / 2);
    }
    return r;
}

function abs_diff(a, b) {
    if (a > b) return a - b;
    return b - a;
}

function max3(a, b, c) {
    let m = a;
    if (b > m) m = b;
    if (c > m) m = c;
    return m;
}

function min3(a, b, c) {
    let m = a;
    if (b < m) m = b;
    if (c < m) m = c;
    return m;
}

function bump(x) { return (x + 17) % 1000003; }

function step_kind(n) {
    const k = n % 4;
    if (k === 0) return 3;
    if (k === 1) return 7;
    if (k === 2) return 11;
    return 13;
}

function weighted(n) { return (n * n + n * 3 + 5) % 997; }

let acc = 0;
let fb = 0;
let primes = 0;
let pals = 0;
let i = 0;
while (i < 300) {
    acc = mix(acc, i);
    acc = (acc + clampv(i * 7 - 100, 0, 500)) % 1000003;
    if (classify(i) === "fizzbuzz") fb++;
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
console.log(acc);
console.log(fb);
console.log(primes);
console.log(pals);
