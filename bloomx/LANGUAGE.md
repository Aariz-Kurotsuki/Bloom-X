# BloomX Language Reference
### v1.6.2.5

BloomX is a dynamically-typed scripting language that compiles to bytecode and runs on a stack-based VM written in C. Built for speed and clarity on resource-constrained hardware.

---

## Table of Contents

1. [Basics](#basics)
2. [Types & Values](#types--values)
3. [Variables & Scope](#variables--scope)
4. [Operators](#operators)
5. [Strings](#strings)
6. [Lists](#lists)
7. [Maps](#maps)
8. [Control Flow](#control-flow)
9. [Functions](#functions)
10. [Error Handling](#error-handling)
11. [Built-ins](#built-ins)
12. [Standard Library](#standard-library)
13. [Modules](#modules)
14. [REPL](#repl)
15. [Quick Reference](#quick-reference)

---

## Basics

```
// Single-line comment

/// Multi-line
    comment ///
```

Statements are separated by **newlines**. No semicolons. Blocks use `[ ]`. Code at the top level runs immediately — no `main` function required.

```
write("Hello, world")
```

---

## Types & Values

| Type   | Literal                 | `type()` returns |
|--------|-------------------------|------------------|
| `int`  | `42`, `-7`, `0`         | `"int"`          |
| `float`| `3.14`, `-0.5`, `1.5e10`, `2e-3`, `1.0` | `"float"`        |
| `str`  | `"hello"`, `""`         | `"str"`          |
| `bool` | `true`, `false`         | `"bool"`         |
| `none` | `none`                  | `"none"`         |
| `list` | `/[1, 2, 3]`            | `"list"`         |
| `map`  | `#{"key": val}`         | `"map"`          |
| `func` | defined with `func`     | `"func"`         |

```
write(type(42))        // int
write(type("hello"))   // str
write(type(/[1, 2]))   // list
write(type(#{}))       // map
```

### Type Conversion

```
num.int("42")        // → 42
num.float("3.14")    // → 3.14
str.from(99)         // → "99"
// num.int("abc") raises a runtime error; use parse_int/parse_float
// from stdlib/str.bx for a none-returning variant.
```

Arithmetic between `int` and `float` promotes to `float` automatically.

### none and ??

`none` is BloomX's null — a real value that can be stored and passed. Use `??` to provide a fallback:

```
val = map.get(m, "key") ?? "default"
```

Returns `val` if not `none`, otherwise `"default"`. Only triggers on `none` — not on `false` or `0`.

---

## Variables & Scope

Variables must be declared before use. `letx` declares a name in the current scope; assignment (`=`) updates an existing binding and never creates one.

```
letx x: 10
letx name: "Kuro"
letx flag: true
letx nums: /[1, 2, 3]

x = x + 1        // updates the declared x
```

Declarations are checked top to bottom. Reading or assigning a name that has not been declared yet is a compile-time error (`E200`): the program does not start, and every undeclared occurrence in the unit is reported.

```
write(x)         // error[E200] undeclared variable 'x' (declare it first with 'letx x: ...')
letx x: 10
```

Function parameters, `cycle each` variables, and `catch` variables count as declarations for their scope. Declaring the same name again in the same scope is allowed (the latest declaration wins).

Inner scopes can read and write outer variables that were declared first:

```
letx total: 0
cycle each n in /[1, 2, 3]: [
    total = total + n    // writes to outer total
]
write(total)    // 6
```

### Scoped binding (`letx`)

`letx` declares a new binding in the current scope. If a name already exists in an outer scope, the new declaration shadows it:

```
letx x: 10
if true: [
    letx x: 20   // new local, outer x untouched
    write(x)     // 20
]
write(x)         // 10
```

> Note: some older illustrative snippets in this document omit `letx`. Under the current compiler every first use needs a declaration — write `letx name: value` before `name = value`.

### Lexical Scoping & Closures

Functions capture the scope where they are defined, not the scope where they are
called. A returned function keeps its captured variables alive and can mutate
them:

```
func make_counter(start: int) -> func: [
    letx n: start
    func inc() -> int: [
        n = n + 1
        <~ n
    ]
    <~ inc
]

letx c: make_counter(10)
write(c())    // 11
write(c())    // 12
```

Captured variables are shared by reference: later assignments inside the closure
are visible to other closures over the same scope. Use `letx` to shadow an outer
variable without changing it. A function's own name is declared in the enclosing
scope before its body is compiled, so recursion works. Two functions that call
each other need a forward declaration first (for example `letx is_odd: none`
before defining `is_even` and `is_odd`).

### Value Semantics for Lists and Maps

Lists and maps behave as **values**, not shared references: binding (`letx`),
assignment, indexing, passing to a function, and returning from a function all
copy the contents, so mutating one variable never changes another.

```
letx a: /[1, 2, 3]
letx b: a
list.push(b, 4)
write(a, b)       // [1, 2, 3] [1, 2, 3, 4]

letx m1: #{"k": 1}
letx m2: m1
m2["k"] = 99
write(m1["k"], m2["k"])   // 1 99
```

In-place operations (`list.push`, `list.pop`, `list.sort`, `map.del`,
`m["k"] = v`) modify the variable they are applied to. The VM uses
copy-on-write internally, so copying is cheap and repeated concatenation does
not become quadratic. This is an anti-aliasing default: there are no shared
mutable containers except through closure-captured variables.

---

### Debugging Scope

```
probe x      // prints [x : int] = 10
probe *      // dumps entire scope chain
```

---

## Operators

### Arithmetic

```
x + y    // addition (also string concat; `s = s + R` appends into s's buffer in place when s is unshared)
x - y    // subtraction
x * y    // multiplication
x / y    // division
x % y    // modulo
-x       // negation
```

### Comparison

BloomX uses `<|` and `|>` instead of `<` and `>` to avoid ambiguity with angle-bracket syntax.

| Operator | Meaning               |
|----------|-----------------------|
| `<\|`    | less than             |
| `\|>`    | greater than          |
| `<=`     | less than or equal    |
| `>=`     | greater than or equal |
| `==`     | equal                 |
| `!=`     | not equal             |

```
if score |> 90: [ write("A") ]
cycle while i <| 10: [ i = i + 1 ]
```

**Equality across types.** `==` and `!=` never raise on mismatched types: values
of different types are simply not equal (`1 == "1"` is `false`, `true == 1` is
`false`, `none == 0` is `false`, `none != 0` is `true`). This is the same rule
`switch`/`case` uses, so any value can be compared safely. Ordering comparisons
(`<|`, `|>`, `<=`, `>=`) still raise a catchable type mismatch when the operands
are unrelated types (for example an int and a string). Comparing `int` and
`float` compares numeric values (`1 == 1.0` is `true`); lists and maps compare by
contents.

**No chained comparisons.** `a <| b <| c` is a compile error (E200): comparisons
do not chain like Python's. Combine them with `and` (`a <| b and b <| c`) or
parenthesize each comparison when you really mean to compare the boolean result
(`(a <| b) == false`). `not` still binds looser than a single comparison.

**Display of floats.** A float always prints with a decimal point or an exponent
when converted to text (`write`, `str.from`, string interpolation): `10.0` prints
as `10.0`, `-0.0` as `-0.0`. Exponents, `inf` and `nan` are unchanged. Integers
print without a decimal point.

**Integer literals.** Integer literals must fit in a signed 64-bit integer
(`-9223372036854775808` to `9223372036854775807`). A literal outside that range
is a parse error (E100); write it as a float literal (`1e19`) when you need a
larger approximate value. `-9223372036854775808` is accepted because the unary
minus is folded into the literal.

### Logical

```
x and y    // both truthy — short-circuits
x or y     // either truthy — short-circuits
not x      // invert
```

`and`/`or` return the deciding operand, like Python: `0 or "x"` is `"x"`,
`"a" and "b"` is `"b"`, `0 and "x"` is `0`, `none or 42` is `42`. Truthiness of
the result is unchanged (`0 or ""` is falsy), so conditions behave as before.
Short-circuit evaluation applies: the right operand is not evaluated when the
left one decides.

`not` binds looser than comparisons: `not 2 == 1` is `not (2 == 1)` → `true`.
Precedence: `or` → `??` → `and` → `not` → comparisons → `+ -` → `* / %` → unary
`-` → postfix. `not 2 <| 1` is `not (2 <| 1)`; `not a and b == 5` is
`(not a) and (b == 5)`.

### Membership

```
if "hello" in words: [ write("found") ]
```

### Push into (`:>`)

Appends a value to a list, or inserts at an index:

```
list = /[1, 2, 3]
(4) :> list              // list → /[1, 2, 3, 4]
(0, 99) :> list          // list → /[99, 1, 2, 3, 4]
```

With a map, the two-argument form sets a key-value pair:

```
map = #{}
("name", "Kuro") :> map  // map → #{"name": "Kuro"}
```

---

## Strings

```
greeting = "Hello, BloomX"
empty    = ""
```

Escape sequences: `\n` `\t` `\\` `\"`

Strings are **UTF-8**. Character-based operations — `str.len`, `str.char`,
`str.index`, `s[i]`, and loop bounds over character positions — count Unicode
code points, so `str.len("héllo")` is `5` and `str.char("héllo", 1)` is `"é"`.
Byte length (for binary/network data) is `str.bytes(s)`. Invalid UTF-8 bytes
are decoded leniently, one character per byte. Combining marks and emoji
sequences count as one code point per code point (a precomposed `é` is one
character; `e` + combining accent is two).

### Multi-line Strings

Use triple double quotes `"""..."""` to write a string across several lines:

```
letx text: """Hello
World"""
write(text)                 // two lines: Hello then World
```

Newlines and blank lines are kept exactly as written. Escapes work the same as
normal strings. A run of quotes at the end uses the last three as the closer, so
raw quotes can end the string: `"""a""""` is `a"`. Unterminated `"""` is a
lexer error.

### Interpolated Strings

Embed any expression inside `</" ... "/>` using `{ }`:

```
letx name: "Kuro"
letx n: 7
write(</"Hello, {name}!"/>)           // Hello, Kuro!
write(</"n doubled = {n * 2}"/>)      // n doubled = 14
write(</"type: {type(name)}"/>)       // type: str
```

### String Built-ins

```
str.len(s)               // character count (UTF-8 code points)
str.bytes(s)             // byte length (binary/network data)
str.upper(s)             // uppercase
str.lower(s)             // lowercase
str.char(s, i)           // character (UTF-8 code point) at index i; negative counts from the end
str.from(val)            // any value → string
str.split(s, sep)        // split by separator → list
str.join(lst, sep)       // join list with separator → string
str.trim(s)              // strip whitespace
str.replace(s, old, new) // replace all occurrences
str.starts_with(s, pre)  // bool
str.ends_with(s, suf)    // bool
str.index(s, sub)        // character index of first occurrence, or -1
str.has(s, sub)          // bool — contains?
str.repeat(s, n)         // repeat string n times (limit 64 MB result)
str.fmt(tpl, args)       // fill {} / {N} placeholders from a list of values
str.sprintf(tpl, args)   // alias of str.fmt
```

`str.fmt(template, args)` is always available (no `resonate str` needed; the
stdlib `fmt` and `sprintf` functions are thin wrappers around it). It fills a
template from the items of the list `args`:

- `{}` takes the next positional argument, left to right.
- `{N}` takes the argument at zero-based index `N` (`{0}`, `{1}`, …). `{}` and
  `{0}` both mean the first argument; `{}` after `{1}` still means the first
  *unused* positional argument, so mixing both styles is not recommended.
- `{{` and `}}` produce literal `{` and `}`.
- Any other brace sequence is copied through unchanged.
- Values are converted like `str.from`. A missing argument raises a catchable
  runtime error: `str.fmt(): missing argument at index N (got M argument(s))`.

```
write(str.fmt("Hello, {}! You have {} new messages.", /["Kuro", 3]))
// Hello, Kuro! You have 3 new messages.
write(str.fmt("{1} before {0}", /["second", "first"]))
// first before second
write(str.fmt("{{not a placeholder}}", /[]))
// {not a placeholder}
```

---

## Lists

Ordered, mutable, any-type collections.

```
nums   = /[1, 2, 3, 4, 5]
mixed  = /["hello", 42, true, none]
empty  = /[]
nested = /[/[1, 2], /[3, 4]]
```

The `/[` prefix distinguishes list literals from block `[`.

### Indexing

```
nums[0]     // first item
nums[-1]    // last item
nums[1][0]  // nested access
nums[0] = 99  // assignment
```

### List Built-ins

```
list.len(lst)           // count
list.push(lst, val)     // append in-place
list.pop(lst)           // remove and return last
list.first(lst)         // peek first
list.last(lst)          // peek last
list.sort(lst)          // sort in-place (numbers ascending, then strings; ints compared as 64-bit)
list.slice(lst, s, e)   // new list from index s to e (exclusive)
list.merge(a, b)        // new list: a + b combined
list.at(lst, i)         // item at index i, or none when i is out of range (negative i counts from the end)
list.type(lst)          // "empty", the shared item type name ("int", "float", "str", ...), or "mixed"
list.typed(lst, t)      // error unless every item is type t; returns the list (t: any, int, float, str, bool, none, list, map, func, mixed)
```

```
letx toks: /["1", "+", "1", "+"]
write(list.at(toks, 0))          // 1
write(list.at(toks, 9))          // none (out of range, no error)
write(list.at(toks, -1))         // +   (last item)
write(list.type(toks))           // str
write(list.type(/[1, 2.5]))      // mixed
write(list.type(/[]))            // empty
```

`list.type` looks only at the item types: an empty list is `"empty"`, a list where every
item has the same `type()` is that name, anything else is `"mixed"` (so `/[1, 2.5]` and
`/[1, "+"]` are both `"mixed"`). `list.typed(lst, t)` checks the same way and raises a
catchable error naming the first wrong item — `list.typed(): expected int, got str at
index 1` — and an empty list passes every type. `typed` checks at the call; it does not
lock the list afterwards. `list.typed` rejects type names that contain a NUL byte.

`walk(lst, f)` calls `f(cur, next, i)` for each item in order; `next` is `none` on the last
item. It requires a list and a function (`walk() requires a list` / `walk() requires a function`).
`f`'s argument count is checked when it is first called, so walking an empty list never reports
a wrong-arity callback.

```
walk(/["1", "+", "1", "+"], func(cur, nxt, i): [
    if cur == "+" and nxt == none: [ write("syntax error: operator at end") ]
])
```

```
letx a: /[3, 1, 4, 1, 5]
list.sort(a)
write(a)                          // [1, 1, 3, 4, 5]
write(list.slice(a, 1, 3))        // [1, 3]
```

`list.sort` orders numbers (int and float together, ascending) before strings
(lexicographic). Only ints, floats and strings can be sorted: any other item
type raises a catchable `list.sort(): only int/float/str supported` error and
leaves the list unchanged. Ints are compared exactly as 64-bit integers; a
comparison involving a float uses the float value.

---

## Maps

Ordered hash tables — string keys, any-type values.

```
config = #{"host": "localhost", "port": 8080}
empty  = #{}
```

Map literals may span multiple lines: newlines are allowed after `#{`, after
`:` (the value may start on the next line), after a value, after a comma and
before `}`. A trailing comma before `}` is allowed, and comments and blank
lines may appear between entries.

```
letx m: #{
    "a": 1,
    "b": 2,
}
```

### Access

```
host = config["host"]       // read
config["port"] = 9000       // update
config["timeout"] = 30      // add new key
```

### Map Built-ins

```
map.get(m, key)     // value or none if missing
map.has(m, key)     // bool
map.del(m, key)     // delete key in-place
map.keys(m)         // list of keys (insertion order)
map.vals(m)         // list of values (insertion order)
map.len(m)          // key count
map.merge(a, b)     // new map: a + b (b wins on conflict)
```

Safe access with fallback:
```
timeout = map.get(config, "timeout") ?? 30
```

### Iterating Maps

```
cycle each key, val in config: [
    write(</"  {key}: {val}"/>)
]
```

### Maps as Dispatch Tables

```
letx ops: #{
    "add": func(a, b) -> any: [ <~ a + b ],
    "mul": func(a, b) -> any: [ <~ a * b ]
}
letx fn: map.get(ops, "add")
write(fn(3, 4))    // 7
```

---

## Control Flow

### if / else

```
if x |> 10: [
    write("big")
] else: [
    write("small")
]
```

Chained:
```
if x |> 90: [
    write("A")
] else: [
    if x |> 80: [ write("B") ] else: [ write("C") ]
]
```

Falsy values: `false`, `none`, `0`, `0.0`, `""`, `[]` (empty list), `#{}` (empty map). Everything else is truthy.

### switch / case

```
switch value: [
    case 1: [ write("one") ]
    case "a": [ write("letter a") ]
    else: [ write("other") ]
]
```

- The subject after `switch` is evaluated once.
- Cases are checked top to bottom using `==`; the first match runs.
- Different types simply do not match: `case 1` does not match subject `"a"` and does not raise a type-mismatch error, so cases can mix types freely (the same rule `==` uses).
- Duplicate case values are allowed; the first match wins.
- No fallthrough — only the matching case block runs.
- `else:` is optional and must be last.
- An empty switch or an else-only switch is a parser error.
- Each case block has its own scope. `return` works inside cases.
- Inside a loop, `break` and `continue` in a case affect that loop.
- `match` is not a keyword, so existing variables named `match` still work.

### cycle while

```
letx i: 0
cycle while i <| 10: [
    write(i)
    i = i + 1
]
```

### cycle each — list

```
cycle each item in /[10, 20, 30]: [
    write(item)
]
```

With index:
```
cycle each i, item in /[10, 20, 30]: [
    write(</"[{i}] {item}"/>)
]
```

`cycle each @throttle item in list:` sleeps 1 ms per iteration so a tight loop
does not hog the CPU. The hint goes after `each`; throttled loops always run on
the VM (the JIT declines them).

The JIT is an optimisation only: anything it cannot compile natively falls back
to the bytecode VM with identical results and identical error messages. Functions
whose body ends in a `switch` or `if`/`else` where every branch returns compile
natively, as do `cycle each` loops and `cycle N` loops. Shapes it declines
include throttled loops, string-returning arithmetic-heavy callees, and
functions with very many locals (more than 31). Run with `--profile` to see
which sites ran on the VM and why.

### cycle each — map

```
cycle each key, val in mymap: [
    write(</"  {key} → {val}"/>)
]
```

Adding or deleting keys while the map is being iterated raises a catchable
`map modified during iteration` error. Updating the value of an existing key is
allowed.

### break / continue

```
cycle while true: [
    x = x + 1
    if x == 5: [ break ]
    if x == 3: [ continue ]
    write(x)
]
```

`break` and `continue` outside a loop are compile-time errors.

---

## Functions

```
func add(a: int, b: int) -> int: [
    <~ a + b
]

write(add(3, 4))    // 7
```

- `<~` returns a value. A function that falls off returns `none`.
- Type annotations are documentation — not enforced at runtime.
- `<~` outside a function is a compile-time error.
- Functions are first-class values.
- **Parameters receive a copy.** Mutating a list, map or string parameter
  inside a function (`m["k"] = v`, `list.push(l, x)`) does not affect the
  caller's original — pass state back through the return value. This is the
  same anti-aliasing value semantics described under *Value Semantics for
  Lists and Maps*: the only shared mutable state is a variable captured by a
  closure.

### Default Parameters

Trailing parameters may have default values, evaluated at call time in the
function's scope (in order, so a default can use earlier parameters):

```
func greet(name: str, greeting: str = "Hello") -> str: [
    <~ greeting + ", " + name
]

write(greet("Kuro"))            // Hello, Kuro
write(greet("Kuro", "Hi"))      // Hi, Kuro

func add(a: int = 1, b: int = a + 1) -> int: [ <~ a + b ]
write(add())        // 3
write(add(5))       // 11
write(add(5, 10))   // 15
```

- Omitting a defaulted argument runs its default expression at each call.
- Passing `none` counts as an explicit argument and does not trigger the default.
- A parameter without a default cannot follow one with a default (compile error).
- Anonymous functions/lambdas support defaults the same way.

### Anonymous Functions (Lambda)

```
letx double: func(x) -> any: [ <~ x * 2 ]
write(double(5))    // 10
```

Lambdas can be passed inline:

```
// the list helpers load on first use, so no resonate line is needed
letx nums: /[1, 2, 3, 4, 5]
letx evens: filter(nums, func(x) -> any: [ <~ x % 2 == 0 ])
write(evens)    // [2, 4]
```

### Recursion

```
func fib(n: int) -> int: [
    if n <= 1: [ <~ n ]
    <~ fib(n - 1) + fib(n - 2)
]

write(fib(10))    // 55
```

Calls nested deeper than 4096 frames raise a catchable runtime error
(`call stack overflow`) instead of crashing the interpreter. Use iteration for
work that needs more depth than that.

### Functions as Arguments

```
func apply(lst: list, f: func) -> list: [
    result = /[]
    cycle each x in lst: [
        list.push(result, f(x))
    ]
    <~ result
]

squares = apply(/[1, 2, 3], func(x) -> any: [ <~ x * x ])
write(squares)    // [1, 4, 9]
```

---

## Error Handling

### try / catch

```
try: [
    x = num.int("bad")
] catch err: [
    write("caught:", err)
]

write("still running")
```

Caught errors are completely silent — nothing prints to stderr. `err` holds the error message as a string.

### assert

```
assert(x |> 0, "x must be positive")
assert(list.len(items) == 2)    // raises "assertion failed" if false
```

On failure, assert shows the condition and both operand values.

### Error Format

BloomX errors follow a Rust-style format:

```
error[E200] undeclared variable 'x' (declare it first with 'letx x: ...')
  --> compiler:1:1
      |
    1 | write(x)
      | ^
      |
```

```
error[E300] undefined variable 'namme'
  --> runtime:12:5
      |
  12  |     write(namme)
      |           ^
      = hint: check spelling, or define the variable before this line
```

| Code range | Stage    |
|------------|----------|
| E001–E099  | Lexer    |
| E100–E199  | Parser   |
| E200–E299  | Compiler |
| E300–E399  | Runtime  |

`E200` is the declare-before-use error: every undeclared occurrence is printed
and the program never starts. A runtime `E300 undefined variable` only happens
for dynamic lookups — in practice, a misspelled name in a scope kept open by a
plain `resonate` (see Modules), or a variable used outside the block that bound
it.

---

## Built-ins

Always available — no resonate needed.

Built-in namespaces (`num.`, `str.`, `list.`, `map.`, `io.`, `sys.`) are
resolved at compile time: an unknown name or wrong argument count is a compile
error (for example `unknown builtin 'str.nope'`). Built-ins compile directly to
instructions and are not first-class values.

### Output & Input

```
write(val)           // print + newline
write(a, b, c)       // multiple values separated by spaces
write()              // blank line
read(prompt)         // print prompt, read line → str
```

### Type & Inspection

```
type(val)            // → str type name
probe x              // print variable
probe *              // dump entire scope
```

### Control

```
exit()               // terminate
exit(1)              // terminate with code
swap(a, b)           // swap two variables in-place
assert(cond, msg?)   // runtime assertion
```

### Evaluation

```
eval("1 + 2")        // → 3
letx x: 1
eval("x = 5")        // runs in the caller's current scope; returns none
write(x)             // 5
eval("letx y: 2")    // declares y in the caller's scope (persists after eval)
write(eval("y"))     // 2 — read it via eval; direct write(y) needs y declared in this code
```

`eval(source)` lexes, parses, compiles and runs a BloomX source string in the
caller's current scope. Assignments and function definitions affect the caller's
variables, and caller-local variables are visible. It returns the value of the
last statement/expression (assignment-only code returns `none`). Syntax,
compile and runtime errors inside the evaluated string are catchable with
`try`/`catch`, as are non-string arguments and exceeding the nested-eval limit
(256 levels, reported as `E200`).

`eval` follows the same declare-before-use rule. Names already declared in the
caller's scope can be read and assigned; `letx` inside the evaluated string
declares in the caller's scope and persists afterwards; reading or assigning an
undeclared name inside the string is an `E200` compile error for that string,
raised when `eval` runs and catchable with `try`/`catch`.

### num.*

```
num.abs(x)           // absolute value
num.sqrt(x)          // square root (x must be >= 0)
num.pow(base, exp)   // exponentiation
num.floor(x)         // round down
num.ceil(x)          // round up
num.round(x)         // round to nearest
num.rand()           // random float 0.0–1.0
num.int(x)           // convert to int (invalid strings raise a runtime error)
num.float(x)         // convert to float (invalid strings raise a runtime error)
num.log(x)           // natural log (x must be > 0)
num.exp(x)           // e^x
num.sigmoid(x)       // 1 / (1 + e^-x)
num.tanh(x)          // hyperbolic tangent
num.relu(x)          // max(0, x)
```

### str.*  list.*  map.*

See [Strings](#strings), [Lists](#lists), [Maps](#maps) sections above.

### io.*

```
io.read_file(path)       // read entire file → str
io.write_file(path, s)   // write string (overwrites)
io.append_file(path, s)  // append string (cached handle per path; flushed before read/write/delete of the same path and at exit)
io.exists(path)          // bool
io.delete_file(path)     // delete file → bool
io.time()                // wall clock time as float (Unix epoch seconds, not CPU time)
```

### sys.*

```
sys.mem_free()       // free RAM in MB → int
sys.sleep(ms)        // sleep N milliseconds
sys.cpu_count()      // logical CPU cores → int
sys.time_ms()        // monotonic time in ms → int
sys.args()           // command-line args → list of str
```

### net.* (Linux/POSIX only)

Blocking TCP sockets with a framed packet layer (src/net.c). No TLS, UDP, HTTP or async.

    srv = net.bind("127.0.0.1", 0)   port = net.local_port(srv)   net.listen(srv, 4)
    cli = net.connect("127.0.0.1", port)            # or net.connect(host, port, 512) = FORCE
    acc = net.accept(srv)                          # does the CONNECT/CONNECT_OK handshake
    net.send(cli, "hi")   net.flush(cli)           net.recv(acc, 100)   # "" timeout, none EOF
    net.send_file(cli, path)   net.recv_file(acc, path)   # -> #{"name": str, "bytes": int}
    net.close(cli)                                 # auto-flushes a pending transfer, DISCONNECT, frees the handle

Also: `net.tcp()`, `net.bind(sock, host, port)`, `net.settimeout(sock, seconds)` (default 5; 0 = don't wait),
`net.setheartbeat(sock, seconds)` (0 = off), `net.chunk(sock)`, `net.negotiate(list_a, list_b)`.
Handles are opaque ints 1..256 (connection cap); any failure is a catchable runtime error.

Wire format (big-endian): `[type:1][tag:4][next_tag:4][length:4][payload]` (13-byte header).
Types (numeric codes never change): 1 CONNECT, 2 CONNECT_OK, 3 PING, 4 PONG, 5 DATA, 6 DATA_ACK,
7 FILE_START, 8 FILE_START_OK, 9 FILE_END, 10 FILE_END_OK, 11 DISCONNECT, 12 DISCONNECT_OK, 13 ERROR,
14 PACKAGE ('P'), 15 PACKAGE_LIST ('L'), 16 MISSING_LIST ('M'), 17 DONE, 18 TRANSFER_OK, 19 PKG_ACK.

Package ACK protocol (the normal `net.send()` / `net.flush()` path): `net.send()` splits data into
PACKAGE frames (payload `'P'[tid:4][pkg_id:4][data]`, each carrying at most chunk − 9 bytes) and queues
them without per-package ACKs. `net.flush()` closes the transfer with DONE (`[flags:1][tid:4][total:4]`)
plus PACKAGE_LIST parts (`'L'[tid:4][part:2][parts:2][total:4][count:2][id:4 × count]`, at most 16380 ids
per part). A transfer of zero or one package sets DONE flag bit 0 = SINGLE and sends no list. The receiver
stores packages by (tid, pkg_id), hands the contiguous prefix to `net.recv()` in order, ignores duplicates,
verifies against the list, and for anything absent sends one batched MISSING_LIST
(`'M'[tid:4][part:2][parts:2][count:2][id:4 × count]`, at most 16381 ids per part). Each package resent
after a MISSING_LIST is answered with PKG_ACK (`[tid:4][pkg_id:4]`); when everything is present the
receiver sends TRANSFER_OK (`[tid:4][total:4]`) and retires the transfer (a duplicate DONE is answered
from a tombstone). `net.flush()` answers MISSING_LIST from its retained copies and waits for TRANSFER_OK;
if that wait times out it re-sends DONE + the full list (after 3 retries the socket is force-closed with
TIMEOUT_FORCED_DISCONNECT). `net.flush()` is required after `net.send()` for a transfer to be confirmed and
retried on loss. `net.close()` now attempts this automatically as a fallback: if a transfer is still pending or
unconfirmed on the socket, close() runs one flush() cycle first (same bounded retry/timeout rules as a manual
flush() — it is not an infinite wait; the socket timeout and the 3-retry force-close still apply). If the
transfer cannot be confirmed, close() still frees the handle and raises a catchable error
(`net.close: auto-flush failed: ...`) instead of leaking the retained package memory. Header tags never gate
dispatch in package mode (no TAG_GAP): a missing tag
never causes later frames to be dropped — packages are identified only by (tid, pkg_id). Transfer ids start at 1 and increase by exactly 1 per completed
transfer. `net.flush()` with nothing queued returns immediately (zero-package transfer).
File transfers carry the body as PACKAGE frames, send FILE_START_OK immediately, and replace DONE with
FILE_END(byte_count) plus a PACKAGE_LIST; FILE_END_OK is the final confirmation.
Pending `net.send()` data that arrives while no file transfer is active is buffered in the receive queue (and
ACKed), not rejected, so a message sent just before `net.send_file()` stays readable with `net.recv()`.
`net.recv_file()` refuses to overtake unread buffered data: it raises
`net.recv_file: unread data pending; call net.recv() first` (no error frame; the connection stays usable).
A transfer whose packages were already consumed from the receive buffer is allowed to complete first.
Limits: 131072 packages, 64 MiB per transfer, 16380 ids per PACKAGE_LIST part, 16381 per MISSING_LIST part.

Chunk sizes: 512, 1024, 4096, 16384, 65536. 512 is the mandatory minimum; 65536 is a hard ceiling enforced
in C before any allocation (`packet length N exceeds hard ceiling 65536`). Normal CONNECT carries a list and
the SERVER picks the largest common size. FORCE (connect with a size) sends one size; the server accepts it
verbatim or replies ERROR SIZE_MISMATCH (no fallback). `net.connect` validates a forced size up front: a
size outside 512..65536 raises `forced chunk size N out of range (512..65536)`, and a size in range that is
not one of the standard sizes (512, 1024, 4096, 16384, 65536) raises `forced chunk size N is not a supported
standard size (512, 1024, 4096, 16384, 65536) (SIZE_MISMATCH)` before any handshake bytes are sent. ERROR codes: 1 SIZE_MISMATCH,
2 TIMEOUT_FORCED_DISCONNECT, 3 CAPACITY_MISMATCH, 4 TAG_GAP, 5 PROTOCOL, 6 UNKNOWN_TRANSFER,
7 UNKNOWN_PACKAGE, 8 LIST_INVALID, 9 TRANSFER_TOO_LARGE. After 3 unanswered resends the
socket is force-closed with TIMEOUT_FORCED_DISCONNECT. File cap 64 MiB; unread buffer 1 MiB.
Legacy mode: `net.test_legacy(sock, 1)` (test hook, set on both ends before the handshake) switches a
socket back to per-chunk DATA/DATA_ACK with sequence-tag checks, TAG_GAP and per-chunk resends — used only
by the raw-frame compatibility tests.
Test hooks: `net.test_drop`, `net.test_dup`, `net.test_fd`, `net.test_raw`, `net.test_legacy`.

### proc.* (Linux/POSIX only)

Run a program once, wait for it to exit, and collect its output (src/proc.c). "Run and wait" only —
no background jobs, no streaming, and no way to write to the child's stdin.

    r = proc.run("echo", ["hello", "world"])
    r["stdout"]      // "hello world\n"   (str)
    r["stderr"]      // ""                (str)
    r["exit_code"]   // 0                 (int)

`proc.run(program, args)` takes the program name and a list of string arguments — never a single
command-line string — and starts the program directly (posix_spawnp). No shell is involved: `|`, `;`,
`&`, `*`, `$HOME`, backticks and quotes in the arguments are passed to the program as ordinary
characters; nothing is expanded, split or globbed. A program with no arguments is
`proc.run("true", [])`. `program` is looked up in `PATH` unless it contains a `/`. If you actually
need shell features, run a shell explicitly — `proc.run("sh", ["-c", "echo $((6*7)) | tr 4 X"])` — and
quote carefully yourself; there is deliberately no convenience wrapper for that.

The result is a map with exactly three keys: `stdout` (str), `stderr` (str) and `exit_code` (int).
The child's stdin is `/dev/null`. stdout and stderr are captured in full while the child runs (both
pipes are drained together, so a child writing heavily to both streams cannot deadlock) and copied
into ordinary BloomX strings; the call returns only after the child has exited and been reaped. No OS
handle is ever exposed to BloomX code.

`exit_code` is the program's exit status. A non-zero exit is a normal result, not an error — check
`r["exit_code"]` yourself. A child killed by signal N reports `128 + N` (SIGTERM → 143, SIGKILL →
137). Failing to start the program (not found, not executable, a directory, ...) raises a catchable
runtime error such as `proc.run(): cannot run 'nosuch': No such file or directory`, and the
interpreter keeps running afterwards. Wrong argument types (`program` not a str, `args` not a list,
or a list element that is not a str) are catchable runtime errors too.

Limits: 65536 arguments, and 64 MiB of captured output per stream (exceeding it kills the child and
raises a catchable error). Program names and arguments must not contain NUL bytes: a BloomX string
can hold one (captured binary output), and instead of letting the C string truncate silently
(`"ls\0-junk"` would run `ls`) the call raises a catchable error (`proc.run(): program name
contains a NUL byte` / `proc.run(): argument N contains a NUL byte`). Captured output is raw bytes: NUL bytes and non-UTF-8 bytes are kept and
`str.bytes()` reports the true byte length, but BloomX's text operations see a string up to its first
NUL byte — redirect binary output to a file if you need to process it further.

What the child is guaranteed to get — and not get:

- **Arguments**: each list item is one argv element, byte for byte. Shell metacharacters (`;`, `|`,
  `&&`, `$()`, backticks, globs, quotes), newlines, `%s`/`%n`, ANSI escapes and unicode are ordinary
  characters; nothing is ever interpreted.
- **Environment and working directory**: inherited unchanged. A program name without `/` is looked up
  through `PATH` from that environment; a name with `/` is run as given (relative to the working
  directory). There is no shell, so no tilde/glob/variable expansion.
- **Descriptors**: stdin is `/dev/null`, stdout and stderr are the capture pipes, and every other
  descriptor above 2 is closed before exec — an open `io.append_file` handle, a `net.*` socket or a
  descriptor the interpreter itself inherited never reach the child.
- **Signals**: an empty signal mask, and `SIGPIPE`, `SIGXFZ` and `SIGXFSZ` are reset to their default
  actions even when the interpreter runs with them ignored. Other inherited *ignored* signals stay
  ignored, as with any `exec`.
- **Errors are single-line**: a program name containing control bytes or non-ASCII is shown with
  `\xNN` escapes in error messages, so `proc.run("bad\nname", [])` reports
  `proc.run(): cannot run 'bad\x0aname': No such file or directory` on one line.

`proc.run` is a built-in and is always available; `stdlib/proc.bx` (`resonate proc`) only adds small
convenience wrappers.

### json.*

JSON is built in (portable scalar C99 parser/stringifier in `src/json.c`; a
`json_backend.h` interface leaves room for a SIMD backend later). Both
functions are always available; `resonate json` adds convenience wrappers.

```
json.parse(text)            // parse a JSON document → value (catchable errors)
json.parse(text, true)      // strict mode: duplicate object keys raise an error
json.stringify(value)       // serialize a value → compact JSON string
```

Mapping: object → map, array → list, string → str, number → int or float
(integer-looking values that fit in `int` stay `int`, otherwise `float`),
`true`/`false` → bool, `null` → `none`. Input must be exactly one JSON value
with only whitespace around it. JSON grammar is strict: no `NaN`/`Infinity`,
no leading zeros, no trailing commas, no comments. Strings decode `\" \\ \/ \b
\f \n \r \t` and `\uXXXX` (including surrogate pairs → UTF-8); raw control
characters and lone surrogates are rejected. `\u0000` is rejected because
BloomX strings are NUL-terminated. Nesting is capped at 256 levels.

`json.stringify` writes compact JSON, preserves map insertion order, encodes
`none` as `null`, writes floats with round-trip precision (always with a
decimal point or exponent, e.g. `2.0`), and rejects non-finite floats and
functions/internal values with a catchable runtime error. It does not escape
`/`.

Errors from `json.parse` and `json.stringify` (invalid JSON, non-string input,
unsupported values, depth limit) are ordinary catchable runtime errors:

```
try: [ json.parse("{bad") ] catch e: [ write("bad json: " + e) ]
```

| Condition | Result |
|---|---|
| Wrong argument type (non-string text, non-bool strict) | catchable error |
| Wrong number of arguments | compile-time error |
| Empty input, trailing data, bad grammar (`{bad`, `01`, `+1`, `1.`, `NaN`, `Infinity`, trailing comma, …) | catchable error |
| Bad string escape, raw control character (< 0x20), lone/misplaced surrogate | catchable error |
| `\u0000` | catchable error (BloomX strings are NUL-terminated) |
| Number too large (`1e309`, non-finite) | catchable error |
| Integer outside 64-bit range (`2^63`, `-2^63-1`) | parsed as `float` (not an error, in JSON text; a BloomX source literal that large is a parse error) |
| Nesting deeper than 256 levels | catchable error |
| Input or output larger than 64 MB | catchable error |
| `json.stringify` of a function/internal value or a non-finite float | catchable error |
| Duplicate key, permissive mode | warning on stderr, tagged key, parsing continues |
| Duplicate key, `strict = true` | catchable error, no warning |

After a caught error the interpreter is in a clean state and can keep parsing
and stringifying. Input bytes inside a quoted string that are not valid UTF-8
are passed through unchanged (not validated). The 64 MB ceiling applies to both
input and output (`BX_JSON_MAX_BYTES`).

**Duplicate object keys (BloomX extension).** Standard JSON parsers either
keep the last value or reject duplicates; BloomX's default is permissive and
keeps *every* occurrence so no data is lost:

- The first occurrence stays under the original key.
- A repeated key is stored under the internal key
  `~bx_json_dup_<n>_<key>` (`n` = 2, 3, … in encounter order), so each value
  stays separately addressable, e.g. `doc["~bx_json_dup_2_name"]`.
- A warning is printed to stderr (`warning: duplicate key 'name' in object,
  stored separately as '~bx_json_dup_2_name'`). Parsing continues normally —
  this is a warning, not an error, and needs no `try`/`catch`.
- The prefix `~bx_json_` is reserved. A real key that begins with that prefix
  is stored as `~bx_json_esc_<key>` so it can never collide with a tag.
- `json.stringify` reverses both forms: duplicate-tagged keys are written back
  as literal duplicate keys in insertion order (`{"k":1,"k":2}` round-trips
  unchanged), and escaped keys are unescaped.
- Strict mode, `json.parse(text, true)`, rejects any duplicate key with a
  catchable runtime error — no tagging and no warning. `strict` is the optional
  second positional argument (BloomX calls do not take named arguments).

Because this is non-standard, code that reads a parsed map directly (rather
than passing it to `json.stringify`) must know about the `~bx_json_dup_` /
`~bx_json_esc_` keys.

### help

```
help()               // overview
help("list")         // list built-ins
help("map")          // map built-ins
help("str")          // string built-ins
help("num")          // numeric built-ins
help("io")           // file I/O
help("sys")          // system built-ins
help("net")          // TCP sockets, Package ACK, file transfer, test hooks
help("syntax")       // syntax cheatsheet
```

---

## Standard Library

Load with `resonate`. All stdlib files live in `/usr/local/lib/bloomx/stdlib/`.

> Note: the snippets in this section list the functions only. Load the module
> first (e.g. `resonate math`) and remember that variables still need `letx`.
> The `list` helpers are the exception: they load lazily on first use and need
> no `resonate list` line.

### math

```
resonate math
```

```
PI                          // 3.14159265358979
degrees(r)                  // radians → degrees
clamp(x, lo, hi)            // clamp value
min(a, b) / max(a, b)       // min/max of two values
sq(x) / cube(x)             // x² / x³
sign(x)                     // -1, 0, or 1
gcd(a, b) / lcm(a, b)       // number theory
factorial(n)                // n!
softmax(lst)                // list → probabilities summing to 1
dot(a, b)                   // dot product of two lists
```

### list

```
resonate list               // optional: the helpers below load on first use
```

```
sum(lst)                    // sum all numeric items
reverse(lst)                // new reversed list
range(start, stop)          // list of ints
map(lst, f)                 // apply f to every item → new list
filter(lst, f)              // keep items where f(item) is true
reduce(lst, f, init)        // fold into single value
any(lst, f)                 // true if f(item) for at least one
all(lst, f)                 // true if f(item) for all
min_val(lst) / max_val(lst) // smallest / largest value
has_deep(lst, needle)       // value-equality membership check
zip(a, b)                   // list of [a[i], b[i]] pairs
flatten(lst)                // flatten one level of nesting
```

> These 13 list helpers load lazily: `stdlib/list.bx` is loaded the first time
> a script, module, REPL session or `-e` expression actually reads one of these
> names, so they work without any `resonate list` line and programs that never
> use them pay no extra startup cost. A plain `resonate list` is still accepted
> and is a no-op for names that are already loaded with the same definition.
> Declare-before-use is unchanged for assignment: use `letx` (or another
> declaration) before assigning to one of these names, and a user definition
> of one of these names shadows the helper.

### str

```
resonate str
```

```
pad_left(s, n, ch)          // pad to length n from left
pad_right(s, n, ch)         // pad to length n from right
is_digit(s)                 // single char is digit?
is_alpha(s)                 // single char is letter?
count(s, sub)               // count occurrences
parse_int(s)                // safe parse → int or none
parse_float(s)              // safe parse → float or none
chr(code)                   // Unicode code point → one-char string, or none
ord(s)                      // first character's Unicode code point, or none
```

### time

```
resonate time
```

```
now()                       // monotonic timestamp ms → int
elapsed(start)              // ms since timestamp → int
bench(f)                    // call f(), return duration ms → int
fmt(ms)                     // "42ms" or "1.3s"
sleep(ms)                   // pause N milliseconds
```

### io

```
resonate io
```

```
read_lines(path)            // file → list of lines
read_int(prompt)            // prompt + read → int
read_float(prompt)          // prompt + read → float
clear_screen()              // ANSI clear terminal
```

### os

```
resonate os
```

```
join(a, b)                  // join path segments with /
basename(path)              // last component
dirname(path)               // path without final component
exists(path)                // wraps io.exists
args()                      // wraps sys.args()
```

### json

```
resonate json
```

Thin wrappers around the built-in `json.parse` / `json.stringify` (which work
even without `resonate`):

```
json_parse(text)            // json.parse(text)
json_parse_strict(text)     // json.parse(text, true) — rejects duplicate keys
json_stringify(value)       // json.stringify(value)
json_roundtrip(value)       // json.parse(json.stringify(value))
```

See [json.*](#json) above for duplicate-key tagging and error behavior.

### proc

```
resonate proc
```

Thin wrappers around the built-in `proc.run` (which works even without `resonate`):

```
proc_run(program, args)     // proc.run(program, args)
proc_ok(result)             // result["exit_code"] == 0
proc_signal(result)         // signal number that killed the child (0 if it exited normally)
proc_output(result)         // result["stdout"]; a non-zero exit_code raises a catchable error
proc_check(result, label)   // result if exit_code == 0, else raises "<label> failed (exit code N): <stderr>"
proc_lines(result)          // stdout split into a list of lines (one trailing newline dropped)
```

Example:

```
resonate proc
letx r: proc_check(proc_run("git", /["status", "--short"]), "git status")
letx changed: proc_lines(r)
write(str.fmt("{} changed file(s)", /[list.len(changed)]))
```

See [proc.*](#proc-linuxposix-only) above for the safety rules (never a shell, run-and-wait only).

### sigil

```
resonate sigil
resonate "stdlib/sigil.bx"   // same module, full path form
```

Pure-BloomX SHA-256, HMAC-SHA256, HKDF-SHA256, HChaCha20, ChaCha20, Poly1305,
ChaCha20-Poly1305 and XChaCha20-Poly1305 over byte lists (`0..255`).

```
sigil_sha256(msg)                                  // 32 bytes
sigil_hmac_sha256(key, msg)                        // 32 bytes
sigil_hkdf_sha256(salt, ikm, info, length)         // length bytes, or none
sigil_hchacha20(key, nonce16)                      // 32 bytes, or none
sigil_chacha20_block(key, counter, nonce12)        // 64 bytes, or none
sigil_chacha20_xor(key, counter, nonce12, data)    // bytes, or none
sigil_poly1305(key, msg)                           // 16 bytes, or none
sigil_poly1305_verify(key, msg, tag)               // bool
sigil_chacha20_poly1305_seal(key, nonce12, aad, pt) // #{"ciphertext", "tag"} or none
sigil_chacha20_poly1305_open(key, nonce12, aad, ct, tag) // bytes, or none
sigil_xchacha20_poly1305_seal(key, nonce24, aad, pt)     // same as seal
sigil_xchacha20_poly1305_open(key, nonce24, aad, ct, tag) // bytes, or none
sigil_hex(bytes) / sigil_unhex(text) / sigil_text_bytes(text)
```

**Security notes.** Pure BloomX with no bitwise operators, so XOR/AND go
through a 65,536-entry XOR table built at load. It is **not constant-time**
and **has not been audited** — do not use it to protect real secrets; use a
vetted native crypto library (or atlas-sigil's C engine) for that. It is also
slow: every step runs in the interpreter.

---

## Modules

### Full resonate

```
resonate "stdlib/math.bx"   // classic form, still works
resonate math               // short form — preferred
```

**Declare-before-use exception.** A plain `resonate` (no `as`, no `from`) merges
the module's names into scope only at runtime, so the compiler cannot know what
the module exports. A plain `resonate` therefore leaves its scope *open* for the
rest of the unit: unresolved names are still allowed there and are looked up by
name at runtime. A typo after a plain `resonate` is reported only when that line
runs, as a runtime `error[E300] undefined variable` — this is the one case where
declare-before-use is not enforced at compile time. The namespaced form
(`resonate ... as name`) and the selective form (`resonate a, b from ...`)
declare their names at compile time, so the usual check applies after them.

**Name collisions.** Plain `resonate` merges every exported name into the same
scope. If a name is already defined there with a *different* value, the second
`resonate` fails with a catchable `resonate conflict` error and writes nothing
from that module (no partial merge):

```
resonate io                 // sleep(seconds: float)
resonate time               // sleep(ms: int) — different function
// error: resonate conflict: 'sleep' is already defined with a different
// value; import the module as a namespace (...) or import only the names
// you need (...)
```

Re-resonating the same module (or a module exporting the same function value
under the same name) is a no-op. To load modules that share a name, use the
namespaced form with a quoted path (`resonate "stdlib/io.bx" as io_mod`,
`resonate "stdlib/time.bx" as time_mod`, then `io_mod.sleep(0.02)` /
`time_mod.sleep(20)`) or the selective form with a quoted path
(`resonate sleep from "stdlib/io.bx"`). Namespaced/selective forms need the
quoted path — the short name (`resonate io as x`) is not accepted. After a
plain `resonate io`, `io.sleep(...)` is not valid either (`unknown builtin
'io.sleep'`).

### Short form

Any stdlib name without quotes or extension resolves automatically:

```
resonate str
resonate math
resonate time
resonate list
resonate io
resonate os
```

### Relative path

```
resonate "mylib/utils.bx"   // relative to current script
```

### Absolute path

```
resonate "/home/kuro/libs/mylib.bx"
```

### Namespaced resonate

```
resonate "stdlib/math.bx" as math
write(math.sq(5))     // 25
write(math.PI)        // 3.14159265358979
```

`as name` binds a snapshot map of the module's globals under `name`. Use
`name.field` for values and `name.fn(args)` for functions; `name["field"]` also
works. Mutating the namespace map does not change the module's own bindings.

### Selective resonate

Load only specific names — nothing else enters scope:

```
resonate softmax, dot from "stdlib/math.bx"
resonate now, fmt from "stdlib/time.bx"
```

Selectively imported functions keep access to their module's globals through
their captured closure. Module variables/constants can be imported too (values
are copied into the importing scope). Requesting a missing symbol raises an
error.

### Caching and cycles

Modules are cached by canonical file path, so importing the same file through
different relative spellings executes it only once. A module that directly or
indirectly imports itself raises a catchable `cyclic import detected` error. If
a module fails to load, its cache entry is rolled back so it can be imported
again later.

### Resolution order

1. Absolute path — used as-is
2. Relative to calling script's directory
3. `BLOOMX_STDLIB` environment variable
4. `/usr/local/lib/bloomx/stdlib/`

### Compiled-program cache (`.bxc`)

The front end (lexer + parser) can be skipped on later runs by caching the
parsed program. The cache holds the AST, not raw bytecode, and it is validated
against the exact source bytes (length + FNV-1a hash), the cache format version
and the compiler build signature. On a hit the stored AST is handed to the
normal compiler, so bytecode, JIT runners, error positions, `--debug`
disassembly and `--profile` output are identical to an uncached run. Main
scripts and resonated/imported modules are cached separately; `-e`, the REPL
and `eval()` are not.

- Location: `$BLOOMX_CACHE_DIR`, else `$XDG_CACHE_HOME/bloomx`, else
  `$HOME/.cache/bloomx`. Entries are `<name>-<path-hash>.bxc` and are written
  atomically (temp file + rename).
- Disable: pass `--no-cache` or set `BLOOMX_NO_CACHE=1`.
- Inspect: set `BLOOMX_CACHE_DEBUG=1` to print `hit` / `miss` / `saved` lines
  to stderr.
- Any invalid, truncated or unreadable entry is a silent miss: the source is
  parsed normally and the entry is rewritten. A broken cache never fails a run.

---

## Runtime Limits

| Limit | Value | Behaviour when exceeded |
|---|---|---|
| Call depth | 4096 nested calls | catchable runtime error `call stack overflow` |
| Source integer literal | signed 64-bit (`-2^63` .. `2^63-1`) | parse error (E100) |
| Single allocation request (`malloc`/`calloc`/`realloc`) | 512 MB by default | catchable runtime error `memory request too large ... (limit is N MB)` |
| `str.repeat` result | 64 MB (fixed) | catchable runtime error |
| `json.parse` / `json.stringify` input or output | 64 MB | catchable runtime error |
| Constants per function chunk | 65536 entries (16-bit index) | compile error (E200) |
| Names per function chunk | 256 entries (8-bit index) | compile error (E200) |

The 512 MB ceiling is **per allocation request, not a total-memory limit**: it
caps how large a single `malloc`/`calloc`/`realloc` call may be, so a program
can still hold many allocations each under the cap and use more than 512 MB in
total. It is a guard against runaway single allocations, not a memory budget.

**Constants** are deduplicated per function chunk: equal literals (ints,
floats, bools, `none`, strings by value, functions by identity) share one pool
entry, so the limit counts distinct literals, not occurrences. The first 256
pool entries are referenced with a 1-byte index (`OP_CONST`); entries 256 and
above use a 2-byte index (`OP_CONST16`), so ordinary code pays nothing for the
wider form and a single function can hold up to 65536 distinct literals. The
same 65536 ceiling applies to function definitions in one chunk
(`OP_CLOSURE16`). Code that defines more than 256 *names* in one chunk
(variables, functions, parameters) hits the separate 256-name limit.

The default can be changed with the `BLOOMX_MAX_ALLOC_MB` environment
variable, an integer from 1 to 65536 (for example `BLOOMX_MAX_ALLOC_MB=2048
./bloomx script.bx` for 2 GB). Unset, malformed or out-of-range values keep the
512 MB default. `str.repeat` has its own fixed 64 MB result ceiling that does
not change with `BLOOMX_MAX_ALLOC_MB` (a lower general limit still applies to
the actual allocation).

---

## REPL

Start with no arguments:

```bash
./bloomx
```

State persists across inputs — variables, functions, and resonated modules survive between prompts. REPL input follows declare-before-use too: declare a name with `letx` before assigning to it.

```
>> letx x: 10
>> func double(n) -> any: [ <~ n * 2 ]
>> write(double(x))
20
```

Multi-line input — keep typing when a block is open:

```
>> func greet(name) -> any: [
..     write("Hello", name)
.. ]
>> greet("Kuro")
Hello Kuro
```

Runtime errors recover gracefully — the environment is preserved:

```
>> letx x: 42
>> x = x / 0
error[E300] division by zero
>> write(x)
42
```

Exit with `exit()` or Ctrl+D on an empty line; Ctrl+C cancels the current line.

On a terminal the REPL keeps command history across sessions in
`~/.bloomx_history` (override: `BLOOMX_HISTORY_FILE`; 500 entries max, 4096
bytes each, blank lines and consecutive duplicates skipped, older duplicates
moved to newest). Editing keys: Up/Down history (Down past newest restores the
draft), Left/Right, Home/End (Ctrl+A/Ctrl+E), Backspace/Delete, Ctrl+K
(kill to end), Ctrl+U (kill to start), Ctrl+L (clear screen).

---

## Quick Reference

Every form in the language at a glance. Details for each are in the sections above.

```
// ── Comments ────────────────────────────────────────────────────────────────
// single-line comment
/// multi-line
    comment ///

// ── Literals ────────────────────────────────────────────────────────────────
42   -7   0                      // int (signed 64-bit)
3.14   1e10   2e-3              // float
"text\n\t\"\\"                   // str (escapes: \n \t \\ \")
"""multi
line"""                          // str across several lines
</"x = {x + 1}"/>                // interpolated str (any expression in { })
true   false   none              // bool, none
/[1, 2, 3]                       // list
#{"name": "Kuro", "n": 1}        // map (string keys)

// ── Variables ───────────────────────────────────────────────────────────────
letx x: 10                       // declare (new binding in this scope; before use)
x = 11                           // update an existing binding
xs[0] = 99                       // list index assign
m["k"] = 1                       // map key assign / add

// ── Operators (loosest → tightest) ──────────────────────────────────────────
// or → ?? → and → not → comparisons / in → + - → * / % → unary - → postfix
a + b   a - b   a * b   a / b   a % b   -a
a <| b   a |> b   a <= b   a >= b   a == b   a != b
a and b   a or b   not a         // short-circuit; return the deciding operand
x ?? fallback                    // fallback when x is none
v in list                        // membership (list or map)
(4) :> xs                        // push into list: append
(0, 99) :> xs                    // push into list: insert at index
("k", v) :> m                    // push into map: set key (statement form)

// ── if / elif / else ────────────────────────────────────────────────────────
if cond: [ ... ] elif cond: [ ... ] else: [ ... ]

// ── switch / case ───────────────────────────────────────────────────────────
switch value: [
    case 1: [ ... ]
    case "a": [ ... ]
    else: [ ... ]                // optional, must be last
]

// ── Loops ───────────────────────────────────────────────────────────────────
cycle 5: [ ... ]                          // repeat 5 times
cycle while cond: [ ... ]                 // while condition
cycle each item in list: [ ... ]          // list, string or map keys
cycle each i, item in list: [ ... ]       // index, item
cycle each key, val in map: [ ... ]       // key, value
cycle each ch in "text": [ ... ]          // characters of a string
cycle each @throttle item in list: [ ... ]// yield 1 ms per iteration
break                                     // leave the innermost loop
continue                                  // skip to the next iteration

// ── Functions ───────────────────────────────────────────────────────────────
func add(a: int, b: int = 2) -> int: [    // trailing parameters may have defaults
    <~ a + b                              // <~ returns a value
]
letx double: func(x) -> any: [ <~ x * 2 ] // anonymous function (lambda)
write(add(3, 4))    // 7

// ── Errors ──────────────────────────────────────────────────────────────────
try: [ ... ] catch err: [ write("caught:", err) ]
assert(cond, "message")
assert(cond)

// ── Statements and helpers ──────────────────────────────────────────────────
pulse: [ ... <~ value ]                   // run this block now as an anonymous function
probe x     probe x, y     probe *        // debug: value and type, or whole scope
swap(a, b)                                // swap two variables in place
eval("1 + 2")                             // run source in the current scope → 3
exit()   exit(1)                          // terminate with exit code 0 / 1
</>                                       // terminate the program (statement)

// ── Modules ─────────────────────────────────────────────────────────────────
resonate math                             // short stdlib name
resonate "stdlib/math.bx"                 // full form (path relative to this file)
resonate "stdlib/math.bx" as math         // namespace map: math.PI, math.sq(5)
resonate sq, dot from "stdlib/math.bx"    // selected names only

// ── Foreign functions (FFI, top level only) ─────────────────────────────────
foreign "libm.so": [
    func cos(x: float64) -> float64
]

// ── Keywords (reserved) ─────────────────────────────────────────────────────
// func if elif else switch case cycle each while in true false none and or not
// break continue resonate foreign as try catch probe pulse letx
// int float str bool void
// `from` is contextual (resonate only); `match` is not a keyword.
```

See the **Built-ins** and **Standard Library** sections above for `write`, `read`,
`len`, `type`, `assert`, `swap`, `probe`, `eval`, `exit`, `help`, the
`num.` / `str.` / `list.` / `map.` / `io.` / `sys.` / `net.` / `proc.` / `json.` /
`ffi.` namespaces, and `bench` / `fmt`.
