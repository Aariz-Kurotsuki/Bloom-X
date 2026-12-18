# BloomX Language Documentation
### v1.3.0.0 — Complete Reference

---

## Table of Contents

1. [What is BloomX](#1-what-is-bloomx)
2. [Architecture](#2-architecture)
3. [Quick Start](#3-quick-start)
4. [Syntax Rules](#4-syntax-rules)
5. [Types & Values](#5-types--values)
6. [Variables & Scope](#6-variables--scope)
7. [Operators](#7-operators)
8. [Strings](#8-strings)
9. [Lists](#9-lists)
10. [Maps](#10-maps)
11. [Control Flow](#11-control-flow)
12. [Functions](#12-functions)
13. [Error Handling](#13-error-handling)
14. [Built-in Functions](#14-built-in-functions)
15. [Standard Library](#15-standard-library)
16. [Modules](#16-modules)
17. [REPL](#17-repl)
18. [Performance Guide](#18-performance-guide)
19. [VM Internals](#19-vm-internals)

---

## 1. What is BloomX

BloomX is a statically-compiled, dynamically-typed scripting language built from scratch in C. Its primary goal is to run complex, heavy workloads on old and resource-constrained hardware — fast, efficiently, and without crashing under load.

> **v1.3.0.0** — adds a whole-loop native JIT for `cycle while` loops (native int/float arithmetic, `break`/`continue`, numeric conversions). Earlier: **v1.1/v1.2** added `switch`/`case`, default parameters, multi-line strings and maps, `eval`, JSON, networking, and `--debug`/`--check`/`--profile`; **v1.0.1.0** added `letx` scoped bindings, `:>` smart push operator, computed goto VM dispatch (~8% faster), string interning, scientific notation support, and 5 bug fixes.

It is not trying to be Python. It is not trying to be Lua. It has its own syntax, its own philosophy, and its own way of doing things. Every design decision — from the `<|`/`|>` comparison operators to the `<~` return arrow — exists to keep the language unambiguous, readable at a glance, and free of the parser headaches that come with angle brackets or semicolons.

BloomX compiles source code to bytecode at runtime and executes it on a purpose-built stack-based virtual machine. The entire implementation — lexer, parser, compiler, VM, standard library — lives in a single small binary that starts instantly and stays out of the way.

---

## 2. Architecture

Understanding how BloomX works internally makes everything else click. Source code passes through four stages before anything executes.

```
Source (.bx file)
      │
      ▼
  [ Lexer ]          lexer.c
  Converts raw text to a flat stream of tokens.
  Tracks line/column for precise error reporting.
      │
      ▼
  [ Parser ]         parser.c
  Consumes tokens and builds an Abstract Syntax Tree (AST).
  Handles precedence, block structure, and all language constructs.
      │
      ▼
  [ Compiler ]       vm.c (compile_node)
  Walks the AST and emits bytecode instructions into a Chunk.
  Performs constant folding, name pool deduplication, and
  resolves all builtin dispatch at compile time — not runtime.
      │
      ▼
  [ Virtual Machine ]  vm.c (vm_run)
  Executes bytecode on a stack-based VM.
  Manages a scope chain of hash-table environments (Env).
  Handles I/O, error recovery, and stdlib calls.
```

### Key Data Structures

**BloomValue** (`value.h`) — a tagged union representing any value in the language. Every variable, argument, return value, and stack slot is a `BloomValue`. The tag field identifies the type; the union holds the actual data. Strings are heap-allocated and reference-counted. Lists store values in a flat contiguous array for cache locality.

**Chunk** — a compiled function or script body. Contains the bytecode array, a constant pool (for literal values and name strings), and line number information for error reporting.

**Env** (`env.c`) — a variable scope implemented as an open-addressing hash table. Each function call or block creates a child Env that chains to its parent. Variable lookup walks up the chain. Because it's a hash table, lookup is O(1) average — critical for tight loops.

**VM** (`vm.h`) — the execution engine. Holds the instruction pointer, a value stack, the current Env chain, a try-frame stack for error recovery, and metadata like script arguments.

**Error system** (`error.c`) — all errors go through a single path. The error function fills a message buffer, prints a Rust-style source snippet with a caret indicator, and calls `longjmp` to unwind to either the nearest try-frame or the top-level `setjmp` in `main.c`. No exceptions, no heap allocation on the error path.

---

## 3. Quick Start

```bash
# Build
make

# Run a file
./bloomx hello.bx

# Start the REPL
./bloomx

# Pass arguments to a script
./bloomx script.bx arg1 arg2

# Evaluate an expression
./bloomx -e 'write("hello")'

# Version and help
./bloomx --version
./bloomx --help

# Developer flags (may be combined before the script path)
./bloomx --check script.bx      # parse and compile only; prints "script.bx: ok"
./bloomx --debug script.bx      # dump compiled bytecode chunks to stderr, then run (-d works too)
./bloomx --profile script.bx    # profile report (opcodes, calls, timings) to stderr on exit
```

**hello.bx**
```
name = "Kuro"
write("Hello", name)
```

Output:
```
Hello Kuro
```

BloomX files use the `.bx` extension. There are no required imports, no main function, no ceremony. Code at the top level runs immediately.

---

## 4. Syntax Rules

### Comments

```
// Single-line comment

/// This is a
    multi-line comment
    spanning several lines ///
```

### Blocks

Blocks use square brackets. There are no curly braces, no `begin`/`end`, no indentation requirement.

```
if x == 1: [
    write("one")
]
```

### Newlines

Statements are separated by newlines. There are no semicolons. Blank lines are ignored. A statement must fit on one logical line — continuations are not supported.

### Identifiers

Names start with a letter or `_` and may contain letters, digits, and underscores. Names are case-sensitive.

```
my_var    result2    _private    MAX
```

### Keywords

```
func  if  elif  else  switch  case  cycle  each  while  in  from
true  false  none  and  or  not  break  continue
resonate  try  catch  assert  swap  probe  exit
letx
```

Note: `match` is not a keyword (it may be used as a variable name).

---

## 5. Types & Values

BloomX has eight types. The `type()` builtin returns the type name as a string.

| Type   | Literal                  | `type()` returns |
|--------|--------------------------|------------------|
| `int`  | `42`, `-7`, `0`          | `"int"`          |
| `float`| `3.14`, `-0.5`, `1.5e10`, `2e-3`, `1.0` | `"float"`        |
| `str`  | `"hello"`, `""`          | `"str"`          |
| `bool` | `true`, `false`          | `"bool"`         |
| `none` | `none`                   | `"none"`         |
| `list` | `/[1, 2, 3]`             | `"list"`         |
| `map`  | `#{"key": val}`          | `"map"`          |
| `func` | defined with `func`      | `"func"`         |

### Type Conversions

Explicit conversion is done with builtin functions:

```
num.int("42")       // → 42
num.float("3.14")   // → 3.14
str.from(99)        // → "99"
```

Arithmetic between `int` and `float` automatically promotes to `float`:

```
write(1 + 2.0)   // 3.0
```

### The `none` value

`none` is BloomX's null. It is a real value — it can be stored, passed, and returned. Use `??` to provide a fallback when a value might be `none`:

```
val = map.get(m, "key") ?? "default"
```

---

## 6. Variables & Scope

Variables must be declared before use. `letx` declares a name in the current scope; assignment (`=`) updates an existing binding and never creates one.

```
letx x: 10
x = x + 1    // updates the same x
```

Declarations are checked top to bottom. Reading or assigning a name that has not been declared yet is a compile-time error (`E200`); the program does not start, and every undeclared occurrence in the file is reported:

```
write(x)     // error[E200] undeclared variable 'x' (declare it first with 'letx x: ...')
letx x: 10
```

Function parameters, `cycle each` variables, and `catch` variables count as declarations for their scope. Declaring the same name twice in one scope is allowed — the latest declaration wins.

### Scope Rules

Each function call and each block creates a new scope. Functions are lexically scoped: a function's parent scope is the scope where it was defined, not the scope where it is called. Inner scopes can read and write variables from outer scopes once they are declared. Variables declared inside a block are visible only within it.

```
letx total: 0
cycle each n in /[1, 2, 3]: [
    total = total + n    // writes to outer 'total'
    letx inner: n * 2    // 'inner' only exists here
]
write(total)    // 6
```

### Scoped Binding (`letx`)

`letx` declares a new binding in the current scope, shadowing any outer variable with the same name:

```
letx x: 10
if true: [
    letx x: 20   // new local, outer x untouched
    write(x)     // 20
]
write(x)          // 10
```

Assignment (`=`) walks up the scope chain and updates an existing variable if found; it never creates a binding.

> Note: some older illustrative snippets in this reference omit `letx`. Under the current compiler every first use needs a declaration — write `letx name: value` before `name = value`.

### Debugging Scope

```
probe x         // prints [x : int] = 10
probe *         // dumps all variables in current + parent scopes
```

`probe` is a development tool. It prints to stdout and has no effect on program execution. Remove it before production use.

---

## 7. Operators

### Arithmetic

```
x + y    // addition (also string concatenation)
x - y    // subtraction
x * y    // multiplication
x / y    // division (int / int → int, any float → float)
x % y    // modulo
```

### Comparison

BloomX uses `<|` and `|>` instead of `<` and `>`. This eliminates ambiguity with angle-bracket constructs in the lexer and makes comparisons scannable at a glance.

| Operator | Meaning               |
|----------|-----------------------|
| `<|`     | less than             |
| `|>`     | greater than          |
| `<=`     | less than or equal    |
| `>=`     | greater than or equal |
| `==`     | equal                 |
| `!=`     | not equal             |

```
if score |> 90: [ write("A") ]
cycle while i <| list.len(items): [ ... ]
```

### Logical

```
x and y    // both truthy
x or y     // either truthy
not x      // invert
```

Short-circuit evaluation applies: `and` stops at the first falsy value, `or` stops at the first truthy value. The result is the deciding operand (as in Python): `0 or "x"` is `"x"`, `"a" and "b"` is `"b"`, `0 and "x"` is `0`, `none or 42` is `42`.

`not` binds looser than comparisons: `not 2 == 1` parses as `not (2 == 1)` → `true`. Precedence is `or` → `??` → `and` → `not` → comparisons → `+ -` → `* / %` → unary `-` → postfix.

### Nullish Coalescing

```
result = value ?? fallback
```

Returns `value` if it is not `none`, otherwise returns `fallback`. Does not trigger on `false` or `0` — only on `none`.

### Push Into (`:>`)

The `:>` operator (smart push) inserts a value into a list or map. The target is always a variable — the operator acts on the value *in place*.

**List append** — one argument:
```
nums = /[1, 2, 3]
(4) :> nums     // nums → [1, 2, 3, 4]
```

**List insert** — two arguments (index, value):
```
nums = /[1, 2, 3]
(0, 99) :> nums // nums → [99, 1, 2, 3]
```

**Map key-value set** — two arguments:
```
m = #{}
("name", "Kuro") :> m   // m → #{"name": "Kuro"}
```

Parentheses around the value(s) are required. `:>` checks the target type at runtime:
- List + 1 val → `append`
- List + 2 val → `insert` at index
- Map + 2 val → `set` key-value (key must be string)
- Anything else → runtime error

### Negation

```
y = -x
```

---

## 8. Strings

### Literals

```
greeting = "Hello, world"
empty    = ""
path     = "stdlib/math.bx"
```

Escape sequences: `\n` (newline), `\t` (tab), `\\` (backslash), `\"` (quote).

### Multi-line Strings

Write a string across several lines with triple double quotes `"""..."""`:

```
message = """Hello
World"""
write(message)
```

Real newlines and blank lines are preserved exactly as written. Escape
sequences work the same as in normal strings. At the end of a string, the last
three quotes of a run close it, so raw quote characters can end the content:
`"""a""""` equals `a"`. An unterminated `"""` reports a lexer error.

### Interpolated Strings

Embed expressions directly inside a string with `</" ... "/>`:

```
name = "Kuro"
age  = 3
write(</"Hello {name}, you are {age} years old"/>)
```

Any expression can appear inside `{ }` — not just variable names:

```
write(</"Result: {x * 2 + 1}"/>)
write(</"Type: {type(val)}"/>)
```

### String Built-ins

All string operations are called via the `str` namespace:

```
str.len(s)              // length in characters (UTF-8 code points)
str.bytes(s)            // length in bytes (binary/network data)
str.upper(s)            // uppercase copy
str.lower(s)            // lowercase copy
str.char(s, i)          // single character (UTF-8 code point) at index i; negative counts from the end
str.split(s, delim)     // split by delimiter → list
str.join(lst, sep)      // join list with separator → string
str.trim(s)             // remove leading/trailing whitespace
str.replace(s, old, new)// replace all occurrences
str.starts_with(s, pre) // bool
str.ends_with(s, suf)   // bool
str.index(s, sub)       // character index of first occurrence, or -1
str.has(s, sub)         // bool — contains substring
str.from(val)           // convert any value to string
str.repeat(s, n)        // repeat string n times (results over 64 MB raise a runtime error)
```

Strings are UTF-8. Character-based operations (`str.len`, `str.char`,
`str.index`, `s[i]`) count Unicode code points: `str.len("héllo")` is 5 and
`str.char("héllo", 1)` is `"é"`. For raw byte lengths (network/binary data) use
`str.bytes(s)`. Invalid UTF-8 bytes decode leniently as one character per byte.

### String Concatenation

```
full = "Hello" + " " + "world"
```

`+` between two strings concatenates them. Between a string and a number, convert first with `str.from()`.

---

## 9. Lists

Lists are ordered, mutable, and can hold values of any type including other lists.

### Creating Lists

```
nums   = /[1, 2, 3, 4, 5]
mixed  = /["hello", 42, true, none]
empty  = /[]
nested = /[/[1, 2], /[3, 4]]
```

The `/[` prefix distinguishes list literals from block `[` — it means "this is a list, not a block."

### Accessing Elements

```
first = nums[0]       // 1
last  = nums[4]       // 5
```

Indices start at 0. Out-of-range access raises a runtime error.

### List Built-ins

```
list.len(lst)           // number of items
list.push(lst, val)     // append val in-place
list.pop(lst)           // remove and return last item
list.first(lst)         // peek first item (no removal)
list.last(lst)          // peek last item (no removal)
list.sort(lst)          // sort in-place (numbers, then strings)
list.slice(lst, s, e)   // new list from index s to e (exclusive)
list.merge(a, b)        // new list combining a and b
```

`list.sort` sorts numerically for numbers, lexicographically for strings. Mixed-type lists sort numbers first.

### Common Patterns

```
// Build a list from a loop
result = /[]
cycle each n in /[1, 2, 3, 4, 5]: [
    if n % 2 == 0: [
        list.push(result, n)
    ]
]
write(result)   // [2, 4]

// Indexed iteration (Stage 16)
cycle each i, val in result: [
    write(</"[{i}] = {val}"/>)
]
```

### `in` Operator

```
if "hello" in words: [ write("found") ]
```

Tests membership. Works on lists. Uses reference equality for non-primitive types.

---

## 10. Maps

Maps are ordered hash tables that associate string keys with any value.

### Creating Maps

```
config = #{"host": "localhost", "port": 8080, "debug": true}
empty  = #{}
```

Keys must be strings. Values can be any type.

### Accessing and Modifying

```
host = config["host"]          // read
config["port"] = 9000          // update existing key
config["timeout"] = 30         // add new key
```

### Map Built-ins

```
map.get(m, key)        // get value or none if missing
map.has(m, key)        // bool — key exists?
map.del(m, key)        // delete key in-place
map.keys(m)            // list of all keys (insertion order)
map.vals(m)            // list of all values (insertion order)
map.len(m)             // number of key-value pairs
map.merge(a, b)        // new map: all of a, then b (b wins on conflict)
```

`map.get` is the safe accessor — it returns `none` instead of erroring when a key is missing. Combine with `??` for a clean default:

```
timeout = map.get(config, "timeout") ?? 30
```

### Iterating Maps

```
cycle each key, val in config: [
    write(</"  {key}: {val}"/>)
]
```

Iteration order matches insertion order.

Adding or deleting keys during iteration raises a catchable runtime error:
`map modified during iteration`. Updating the value of an existing key does not
count as a structural change and is allowed.

### Maps as Dispatch Tables

Because functions are first-class values, maps can act as dispatch tables — a clean alternative to long `if/else` chains:

```
ops = #{
    "add": func(a, b) -> any: [ <~ a + b ],
    "sub": func(a, b) -> any: [ <~ a - b ],
    "mul": func(a, b) -> any: [ <~ a * b ]
}

fn = map.get(ops, "add")
write(fn(10, 5))   // 15
```

---

## 11. Control Flow

### If / Else

```
if x == 0: [
    write("zero")
] else: [
    write("nonzero")
]
```

Else-if is written by chaining:

```
if grade |> 90: [
    write("A")
] else: [
    if grade |> 80: [
        write("B")
    ] else: [
        write("C")
    ]
]
```

The condition can be any expression. `0`, `false`, `none`, and empty string are falsy. Everything else is truthy.

### Switch / Case

```
switch value: [
    case 1: [ write("one") ]
    case "a": [ write("letter a") ]
    else: [ write("other") ]
]
```

- The subject after `switch` is evaluated exactly once.
- Cases are tested top to bottom with normal `==` equality; first match wins.
- Different types never match and never raise a type-mismatch error (`case 1` against subject `"a"` just falls through), so cases can mix types.
- Duplicate case values are allowed; the first one wins.
- No fallthrough — only the matching case block runs.
- `else:` is optional and must be last.
- Empty switch or else-only switch is a parser error.
- Each case block gets its own scope; `return` works in a case.
- `break`/`continue` in a case inside a loop affect that loop.
- `match` is not reserved, so existing variables named `match` still work.

### Cycle While

```
i = 0
cycle while i <| 10: [
    write(i)
    i = i + 1
]
```

`cycle while` is the primary loop construct. The `cycle` keyword prefixes all loop forms — it signals "this block repeats."

### Cycle Each (List)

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

### Cycle Each (Map)

```
cycle each key, val in mymap: [
    write(</"  {key} → {val}"/>)
]
```

### Break and Continue

```
cycle while true: [
    input = read("Enter: ")
    if input == "quit": [ break ]
    if str.len(input) == 0: [ continue ]
    write("You said:", input)
]
```

`break` exits the innermost loop immediately. `continue` skips to the next iteration.

---

## 12. Functions

### Definition

```
func add(a: int, b: int) -> int: [
    <~ a + b
]
```

Type annotations on parameters and return type are optional but recommended. They serve as documentation and improve error messages — BloomX does not enforce them at runtime in Phase 2.

### Calling

```
result = add(10, 20)
```

### Return

```
<~          // return none (early exit)
<~ value    // return a value
```

`<~` is the return arrow. A function that falls off the end returns `none` implicitly.

### Anonymous Functions

```
double = func(x) -> any: [ <~ x * 2 ]
write(double(5))   // 10
```

Anonymous functions are values. They can be stored in variables, passed as arguments, and stored in maps.

### Functions as Arguments

```
func apply(lst: list, f: func) -> list: [
    result = /[]
    cycle each x in lst: [
        list.push(result, f(x))
    ]
    <~ result
]

squares = apply(/[1, 2, 3, 4], func(x) -> any: [ <~ x * x ])
write(squares)   // [1, 4, 9, 16]
```

### Recursion

```
func fib(n: int) -> int: [
    if n <= 1: [ <~ n ]
    <~ fib(n - 1) + fib(n - 2)
]

write(fib(10))   // 55
```

### Closures

A function value captures the environment where it was defined. Returned
functions keep their captured variables alive, and multiple closures over the
same scope share those variables by reference:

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
write(c())     // 11
write(c())     // 12
```

Use `letx` when you want a new local binding that shadows a captured variable
without modifying it. A function's own name is declared in the enclosing scope
before its body is compiled, so recursion works. Mutual recursion needs a forward
declaration first (for example `letx is_odd: none` before defining `is_even` and
`is_odd`).

### Default Parameters

Trailing parameters can declare default values, evaluated at call time in the
function's scope (in order, so a default can reference earlier parameters):

```
func greet(name: str, prefix: str = "Hello") -> str: [
    <~ prefix + ", " + name
]

write(greet("Kuro"))          // Hello, Kuro
write(greet("Kuro", "Hi"))    // Hi, Kuro
```

Explicit `none` is a real argument and does not trigger the default. Requiring a
parameter after a defaulted one is a compile error.

---

## 13. Error Handling

### Try / Catch

```
try: [
    result = num.int("not_a_number")
] catch err: [
    write("Failed:", err)
]

write("program continues")
```

When an error occurs inside a `try` block, the error message is bound to the catch variable and execution continues from the `catch` block. The program does not crash.

`catch` captures the error as a string — the same message that would have been printed to stderr. Use it for logging, recovery, or user-facing error display.

`try`/`catch` also catches runtime memory errors. A single allocation request is
capped at 64 MB, and failed allocations raise a normal runtime error instead of
terminating the interpreter — for example `str.repeat("x", 999999999)` can be
caught and handled without crashing the program.

### Nested Try

Try blocks can be nested. Each level catches only errors from its own block:

```
try: [
    try: [
        x = 1 / 0
    ] catch inner: [
        write("inner:", inner)
        // handle or re-raise by triggering another error
    ]
] catch outer: [
    write("outer:", outer)
]
```

### Assert

```
assert(x |> 0, "x must be positive")
assert(list.len(items) == 2, "expected exactly 2 items")
```

`assert` takes a condition and a message. If the condition is falsy, it raises a runtime error with that message. Use it to catch programming mistakes early.

Without a message:

```
assert(x != none)   // raises "assertion failed" if x is none
```

### Error Messages

### New in v1.0.1.0 — `:>` Operator Errors

The `:>` operator introduces new runtime errors:

```
error[E300] ':>' target variable 'mylist' not defined
  --> runtime:3:1

error[E300] ':'> operator not supported for this type
  --> runtime:5:1
      = hint: ':'> works with lists (append/insert) and maps (key-value set)

error[E300] map key must be a string for ':>'
error[E300] list insert index out of range
error[E300] ':>' operator requires 1 or 2 values
```

### Error Format

BloomX error output is modeled after Rust — it includes the error code, the source file, line and column, the offending source line, and a caret pointing at the problem. Runtime errors include contextual hints:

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
      |
      = hint: check spelling, or define the variable before this line
```

---

## 14. Built-in Functions

These are always available without any `resonate` statement.

Namespaced built-ins (`num.*`, `str.*`, `list.*`, `map.*`, `io.*`, `sys.*`) are
checked at compile time: unknown names and wrong argument counts are compile
errors (for example `unknown builtin 'str.nope'`). Built-ins compile to direct
instructions and cannot be used as first-class function values.

### Output & Input

```
write(val)               // print value + newline
write(a, b, c)           // print multiple values separated by spaces
read(prompt)             // print prompt, read line from stdin → str
```

### Type & Inspection

```
type(val)                // → str: "int", "float", "str", etc.
probe name               // print [name : type] = value
probe *                  // dump entire scope to stdout
```

### Control

```
exit()                   // terminate immediately
exit(1)                  // terminate with exit code
swap(a, b)               // swap two variable values in-place
```

`swap` is a statement, not an expression:

```
a = 1
b = 2
swap(a, b)
write(a, b)   // 2 1
```

### Evaluation

```
eval(source)             // parse and run source in caller's scope → value
```

`eval` takes a source string and runs it in the caller's current scope, so
assignments and function definitions persist and caller-local variables are
visible:

```
letx x: 1
eval("x = 5")
write(x)                 // 5
write(eval("1 + 2"))     // 3
eval("letx y: 2")        // declares y in the caller's scope (persists after eval)
write(eval("y"))         // 2 — read via eval; direct write(y) needs y declared in this code
```

It returns the value of the last statement or expression; assignment-only code
returns `none`. Syntax, compile and runtime errors in the evaluated string are
catchable with `try`/`catch`. Nesting is capped at 256 levels (reported as
`E200`); a non-string argument raises a runtime error.

`eval` follows declare-before-use: names already declared in the caller's scope
can be read and assigned, `letx` inside the string declares in the caller's scope
and persists afterwards, and reading or assigning an undeclared name inside the
string is an `E200` compile error for that string, raised when `eval` runs and
catchable with `try`/`catch`.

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

### JSON

```text
json.parse(text)            // parse one JSON document → value
json.parse(text, true)      // strict mode: duplicate keys raise an error
json.stringify(value)       // serialize → compact JSON string
```

JSON support is built in (portable scalar C99 parser/stringifier in
`src/json.c`; `src/json_backend.h` defines the backend interface for a possible
future SIMD backend). Both functions are always available; `resonate json`
additionally provides the thin wrappers listed under `stdlib/json.bx`.

```text
doc = json.parse(" {\"a\":[1,true,null],\"b\":2.5} ")
write(doc["a"][1])                 // true
write(json.stringify(doc))         // {"a":[1,true,null],"b":2.5}
```

**Mapping:** object → map, array → list, string → str, number → int when it is
integer-looking and fits in `int` (otherwise float), `true`/`false` → bool,
`null` → `none`. `json.stringify(2.0)` writes `2.0`; floats use round-trip
precision; non-finite floats and functions/internal values are rejected with a
catchable runtime error. Map insertion order is preserved.

**Validation:** the input must contain exactly one JSON value with only
whitespace around it. The number grammar is strict (no `NaN`, `Infinity`,
leading zeros, or incomplete fractions/exponents). Strings decode the standard
escapes (`\"`, `\\`, `\/`, `\b`, `\f`, `\n`, `\r`, `\t`, `\uXXXX` including
surrogate pairs → UTF-8) and reject raw control characters, bad escapes, and
lone surrogates. `\u0000` is rejected because BloomX strings are
NUL-terminated. Nesting is capped at 256 levels. Every failure (including
non-string input to `json.parse`, a non-bool strict flag, and the depth limit)
is a normal catchable runtime error, so `try`/`catch` works. The full list of
conditions and results:

| Condition | Result |
|---|---|
| Wrong argument type (non-string text, non-bool strict) | catchable error |
| Wrong number of arguments | compile-time error |
| Empty input, trailing data, bad grammar (`{bad`, `01`, `+1`, `1.`, `NaN`, `Infinity`, trailing comma, …) | catchable error |
| Bad string escape, raw control character (< 0x20), lone/misplaced surrogate | catchable error |
| `\u0000` | catchable error (BloomX strings are NUL-terminated) |
| Number too large (`1e309`, non-finite) | catchable error |
| Integer outside 64-bit range (`2^63`, `-2^63-1`) | parsed as `float` (not an error) |
| Nesting deeper than 256 levels | catchable error |
| Input or output larger than 64 MB | catchable error |
| `json.stringify` of a function/internal value or a non-finite float | catchable error |
| Duplicate key, permissive mode | warning on stderr, tagged key, parsing continues |
| Duplicate key, `strict = true` | catchable error, no warning |

After a caught error the interpreter can keep parsing/stringifying. Non-UTF-8
bytes inside a quoted string are passed through unchanged (not validated).

**Duplicate object keys — BloomX extension.** The default parser is permissive
and keeps every occurrence instead of overwriting:

- First occurrence: stored under the original key.
- Repeated occurrences: stored under `~bx_json_dup_<n>_<key>` (`n` = 2, 3, …),
  so all values remain separately addressable
  (`doc["~bx_json_dup_2_name"]`).
- A warning is printed to stderr (`warning: duplicate key 'name' in object,
  stored separately as '~bx_json_dup_2_name'`); parsing continues — it is not
  an error and needs no `try`/`catch`.
- The `~bx_json_` prefix is reserved. Real keys that start with it are stored
  as `~bx_json_esc_<key>` to avoid collisions with tags.
- `json.stringify` reverses the tagging and emits literal duplicate keys in
  insertion order, so `{"k":1,"k":2}` round-trips unchanged.
- `json.parse(text, true)` is the opt-in strict mode: any duplicate key raises
  a catchable runtime error, with no tagging and no warning. `strict` is the
  optional second positional argument (BloomX has no named call arguments).

Code that reads parsed maps directly (not via `json.stringify`) must know
about the `~bx_json_dup_` and `~bx_json_esc_` keys.

```text
doc = json.parse("{\"k\":1,\"k\":2}")
write(doc["k"])                       // 1
write(doc["~bx_json_dup_2_k"])        // 2
write(json.stringify(doc))            // {"k":1,"k":2}
try: [ json.parse("{\"k\":1,\"k\":2}", true) ] catch e: [ write(e) ]
```

### Help

```
help()           // show overview
help("list")     // list built-ins reference
help("map")      // map built-ins reference
help("str")      // string built-ins reference
help("num")      // numeric built-ins reference
help("io")       // file I/O reference
help("sys")      // system built-ins reference
help("net")      // TCP sockets, Package ACK, file transfer, test hooks
help("syntax")   // language syntax cheatsheet
```

---

## 15. Standard Library

Standard library files are loaded with `resonate`. They extend the language with commonly needed functions implemented in BloomX itself — no magic, just code you could write yourself.

---

### `stdlib/math.bx`

```
resonate "stdlib/math.bx"
```

**Constants**

```
PI          // 3.14159265358979
```

**Functions**

```
degrees(r)              // radians to degrees
clamp(x, lo, hi)        // clamp x within [lo, hi]
min(a, b)               // smaller of two values
max(a, b)               // larger of two values
sq(x)                   // x²
cube(x)                 // x³
sign(x)                 // -1, 0, or 1
gcd(a, b)               // greatest common divisor
lcm(a, b)               // least common multiple
factorial(n)            // n!
sigmoid(x)              // 1 / (1 + e^-x)
relu(x)                 // max(0, x)
tanh_fn(x)              // hyperbolic tangent
leaky_relu(x, alpha)    // x if x > 0, else alpha*x
softmax(lst)            // list → list of probabilities summing to 1
dot(a, b)               // dot product of two equal-length lists
```

**Built-in num.* (always available, no resonate needed)**

```
num.abs(x)              // absolute value
num.sqrt(x)             // square root
num.pow(base, exp)      // exponentiation
num.floor(x)            // round down
num.ceil(x)             // round up
num.round(x)            // round to nearest int
num.rand()              // random float 0.0–1.0
num.int(x)              // convert to int ("42" → 42; invalid strings raise a runtime error)
num.float(x)            // convert to float ("3.14" → 3.14; invalid strings raise a runtime error)
num.log(x)              // natural log
num.exp(x)              // e^x
num.sigmoid(x)          // sigmoid
num.tanh(x)             // tanh
num.relu(x)             // relu
```

---

### `stdlib/list.bx`

```
resonate "stdlib/list.bx"
```

```
sum(lst)                // sum all numeric items
reverse(lst)            // new reversed list
range(start, stop)      // list of ints from start to stop (exclusive)
has_deep(lst, val)      // value-equality membership check
map(lst, f)             // apply f to every item → new list
filter(lst, f)          // keep items where f(item) is true → new list
reduce(lst, f, init)    // fold list into single value
any(lst, f)             // true if f(item) is true for at least one
all(lst, f)             // true if f(item) is true for all
min_val(lst)            // smallest value in list
max_val(lst)            // largest value in list
zip(a, b)               // list of [a[i], b[i]] pairs
flatten(lst)            // flatten one level of nested lists
```

`map`, `filter`, and `reduce` are the foundation of functional-style list processing in BloomX:

```
nums     = /[1, 2, 3, 4, 5, 6]
evens    = filter(nums, func(x) -> any: [ <~ x % 2 == 0 ])
doubled  = map(evens, func(x) -> any: [ <~ x * 2 ])
total    = reduce(doubled, func(a, b) -> any: [ <~ a + b ], 0)
write(total)   // 24
```

---

### `stdlib/str.bx`

```
resonate "stdlib/str.bx"
```

```
pad_left(s, n, ch)      // pad string to length n from the left
pad_right(s, n, ch)     // pad string to length n from the right
is_digit(s)             // true if s is a single digit character
is_alpha(s)             // true if s is a single letter
count(s, sub)           // count occurrences of substring
parse_int(s)            // safe int parse → int or none
parse_float(s)          // safe float parse → float or none
```

`parse_int` and `parse_float` are the safe alternative to `num.int()`/`num.float()` — they return `none` instead of raising a runtime error on bad input:

```
val = parse_int(user_input) ?? 0
```

---

### `stdlib/time.bx`

```
resonate "stdlib/time.bx"
```

```
now()                   // current monotonic timestamp in ms → int
elapsed(start)          // ms since a timestamp → int
bench(f)                // call f(), return duration in ms → int
fmt(ms)                 // human-readable duration → str ("42ms", "1.3s")
sleep(ms)               // pause execution for N milliseconds
```

Typical usage:

```
resonate "stdlib/time.bx"

t = now()

// ... do work ...

write(fmt(elapsed(t)))   // "312ms"
```

Benchmarking:

```
ms = bench(func() -> any: [
    i = 0
    cycle while i <| 1000000: [ i = i + 1 ]
])
write(</"Loop: {fmt(ms)}"/>)
```

---

### `stdlib/io.bx`

```
resonate "stdlib/io.bx"
```

```
read_lines(path)        // read file → list of lines
read_int(prompt)        // prompt + read → int
read_float(prompt)      // prompt + read → float
clear_screen()          // ANSI clear terminal
```

**Built-in io.* (always available)**

```
io.read_file(path)      // read entire file → str
io.write_file(path, s)  // write string to file (overwrites)
io.append_file(path, s) // append string to file (cached handle per path; flushed before read/write/delete of the same path and at exit)
io.exists(path)         // bool — file/dir exists
io.delete_file(path)    // delete file → bool (true = success)
io.time()               // wall clock time as float (Unix epoch seconds)
```

---

### `stdlib/os.bx`

```
resonate "stdlib/os.bx"
```

Path manipulation and environment utilities:

```
join(a, b)              // join two path segments with /
basename(path)          // last component of path
dirname(path)           // path without final component
exists(path)            // wraps io.exists
args()                  // wraps sys.args()
```

---

### `stdlib/json.bx`

```text
resonate json
```

Thin wrappers over the built-in JSON engine (`json.parse` / `json.stringify`
are always available, even without `resonate`):

```text
json_parse(text)            // json.parse(text)
json_parse_strict(text)     // json.parse(text, true) — duplicates raise an error
json_stringify(value)       // json.stringify(value)
json_roundtrip(value)       // json.parse(json.stringify(value))
```

See "JSON" in section 14 for value mapping, duplicate-key tagging
(`~bx_json_dup_<n>_<key>`), strict mode, and catchable error behavior.

---

### `sys.*` Built-ins (always available)

```
sys.mem_free()          // free RAM in MB → int
sys.sleep(ms)           // sleep for N milliseconds
sys.cpu_count()         // number of logical CPU cores → int
sys.time_ms()           // monotonic time in milliseconds → int
sys.args()              // command-line arguments → list of str
```

`sys.args()` returns the arguments passed after the script name:

```bash
./bloomx script.bx foo bar
```

```
args = sys.args()
write(args[0])   // "foo"
write(args[1])   // "bar"
```

---

## 16. Modules

### Full Resonate

`resonate` loads and executes a BloomX file, making all its functions and variables available in the current scope:

```
resonate "stdlib/math.bx"
resonate "stdlib/time.bx"
resonate "mylib/utils.bx"
```

Resonate is resolved at runtime. The file is compiled and executed once per canonical path; subsequent `resonate` calls to the same file (including via different relative spellings) are no-ops.

**Declare-before-use exception.** A plain `resonate` (no `as`, no `from`) merges the module's names into scope only at runtime, and the compiler cannot know what a module exports. A plain `resonate` therefore leaves its scope *open* for the rest of the unit: unresolved names are still allowed there and are looked up by name at runtime. A misspelled name after a plain `resonate` is reported only when that line runs, as a runtime `error[E300] undefined variable` — the one case where declare-before-use is not enforced at compile time. The namespaced form (`resonate ... as name`) and the selective form (`resonate a, b from ...`) declare their names at compile time, so the normal check applies after them.

### Namespaced Resonate

`resonate "path" as name` binds a snapshot map of the module's globals under `name`. Access values with `name.field` and call functions with `name.fn(...)`; `name["field"]` also works:

```
resonate "stdlib/math.bx" as math
write(math.sq(5))      // 25
write(math.PI)         // 3.14159265358979
```

### Selective Resonate

When you only need specific names from a file, selective resonate loads only those names — nothing else from the file enters scope. On weak hardware, this directly reduces memory usage and env lookup time.

```
resonate softmax, dot from "stdlib/math.bx"
resonate now, fmt from "stdlib/time.bx"
```

Functions imported this way keep access to their module's globals through their captured closure. Variables and constants from the module can also be imported selectively (their values are copied into the importing scope). Requesting a symbol that does not exist raises an error.

### Cycles and Failed Imports

If a module imports itself directly or indirectly, the loader raises a catchable `cyclic import detected` error instead of recursing. A module that fails while loading (for example due to a missing dependency) is removed from the cache, so a later `resonate` attempt runs it again rather than reusing a broken entry.

### Module Files

Any `.bx` file can act as a module. The convention is to put reusable code in a `lib/` or `stdlib/` directory:

```
// lib/config.bx
default_host = "localhost"
default_port = 8080

func make_config(host: str, port: int) -> map: [
    <~ #{"host": host, "port": port}
]
```

```
// main.bx
resonate make_config from "lib/config.bx"
cfg = make_config("0.0.0.0", 9000)
```

---

## 17. REPL

Start the REPL by running `./bloomx` with no arguments:

```
$ ./bloomx
BloomX v1.3.0.0 — type 'help()' or 'exit()'
>>
```

The REPL maintains state across inputs. Variables, functions, and resonated modules persist across prompts. Input follows declare-before-use: declare a name with `letx` before assigning to it.

```
>> letx x: 10
>> func double(n) -> any: [ <~ n * 2 ]
>> write(double(x))
20
>> 
```

Multi-line input is supported by ending a line with `[`:

```
>> func greet(name) -> any: [
..     write("Hello", name)
.. ]
>> greet("Kuro")
Hello Kuro
```

Runtime errors in the REPL recover gracefully — the error is displayed and the prompt returns. The environment is preserved:

```
>> letx x: 42
>> x = x / 0
error[E300] division by zero
  --> runtime:1:5
>> write(x)    // x still holds 42
42
```

Use `exit()` or Ctrl+C to quit.

---

## 18. Performance Guide

BloomX is designed for weak hardware. Here is how to get the most out of it.

### Use `letx` for Hot Loops

`letx` guarantees a local binding — the compiler can optimize access since it never walks the scope chain. Use it inside tight loops instead of plain assignment:

```
cycle while i <| 1000000: [
    letx acc: 0       // local to this iteration
    // ... work with acc ...
]
```

### Use Selective Resonate

Loading all of `math.bx` when you only need `dot` wastes env space and adds names to every subsequent scope lookup.

```
// Don't
resonate "stdlib/math.bx"

// Do
resonate dot, softmax from "stdlib/math.bx"
```

### Minimize Allocations in Hot Loops

Avoid creating new lists or maps inside tight loops — each allocation is a `malloc`. Pre-allocate outside the loop and reuse:

```
// Slower
cycle while running: [
    buf = /[]
    // fill and process buf
]

// Faster
buf = /[]
cycle while running: [
    // clear and reuse buf
    cycle while list.len(buf) |> 0: [ list.pop(buf) ]
    // fill and process buf
]
```

### Use `throttle` for Background Work

If a BloomX script runs heavy computation alongside other processes, add `sys.sleep(0)` (a 0ms sleep) in the loop body to yield the CPU periodically. On constrained hardware this keeps the system responsive.

### Profile with `bench`

```
resonate bench, fmt from "stdlib/time.bx"

ms = bench(func() -> any: [
    // your hot section
])
write(</"Hot section: {fmt(ms)}"/>)
```

### Prefer Built-ins Over Stdlib

Built-in functions (everything in `num.*`, `list.*`, `str.*`, `io.*`, `sys.*`, `map.*`) are compiled to single opcodes and execute without function call overhead. Stdlib functions (defined in `.bx` files) go through the full function call mechanism. For tight loops, prefer builtins.

### Check Available Memory

On constrained hardware, check headroom before large allocations:

```
mb = sys.mem_free()
if mb <| 10: [
    write("Warning: low memory")
    exit(1)
]
```

---

## 19. VM Internals

This section is for contributors and the curious.

### Bytecode

BloomX compiles directly to a flat byte array. Each instruction is one byte (the opcode), optionally followed by one or two argument bytes. The full instruction set is defined in `vm.h`.

Representative opcodes:

| Opcode        | Args       | Effect                                       |
|---------------|------------|----------------------------------------------|
| `OP_CONST`    | `u8: idx`  | Push constant pool entry                     |
| `OP_GET`      | `u8: idx`  | Push variable value (walks scope chain)      |
| `OP_SET`      | `u8: idx`  | Pop and write to nearest scope that has name |
| `OP_DEFINE`   | `u8: idx`  | Pop and define in current scope              |
| `OP_ADD`      | —          | Pop two, push sum                            |
| `OP_CALL`     | `u8: argc` | Pop argc args + func, push return value      |
| `OP_JMP`      | `u16: off` | Unconditional forward jump                   |
| `OP_LOOP`     | `u16: off` | Unconditional backward jump                  |
| `OP_JMP_FALSE`| `u16: off` | Pop, jump if falsy                           |
| `OP_TRY`      | `u16: off` | Push try frame, set catch ip                 |
| `OP_IMPORT`   | `u8: idx`  | Load and exec module file                    |
| `OP_PUSH_INTO`| —          | Pop 1 or 2 vals, push into list or map       |
| `OP_LETX`     | `u8: idx`  | Define new local in current scope only        |
| `OP_GET_SLOT` | `d: u8, o: u8, idx: u8` | Fast local read: scope depth, creation ordinal, name index |
| `OP_SET_SLOT` | `d: u8, o: u8, idx: u8` | Fast local write: same operands                  |

### The Scope Chain

Every function call and every `[ ]` block creates a new `Env`. Each `Env` is an open-addressing hash table (FNV-1a, power-of-2 capacity, 75% load factor, tombstone delete). Variable lookup probes the current table, then walks parent pointers until found or the chain ends.

This means:

- Reading a global from inside a deeply nested function is slightly slower than reading a local
- Deeply nested loops with many variables in scope are fast because the innermost scope's table stays small
- `probe *` shows the full chain, parent by parent

Because the compiler now knows every declaration, a reference to a variable in the
same function body compiles to `OP_GET_SLOT`/`OP_SET_SLOT` carrying `(scope depth,
creation ordinal, name index)` and skips the hash lookup. The runtime validates the
slot on every access (scope depth, ordinal still holds that name) and falls back to
a name lookup if the live environment does not match — for example after a plain
`resonate` merged names in, or for closures, `eval` and REPL units, which use the
name path. `env.c`'s hash table remains authoritative. Build with
`-DBLOOMX_SLOT_FASTPATH=0` to compile the slot path out (declare-before-use checks
remain in force); `make test-slot-diff` runs the differential check between the two.

### Value Representation

`BloomValue` is a tagged union:

```c
typedef struct {
    ValueType type;      // VAL_INT, VAL_FLOAT, VAL_STR, ...
    union {
        long        i;   // VAL_INT
        double      f;   // VAL_FLOAT
        char       *s;   // VAL_STR (heap-allocated)
        BloomList  *lst; // VAL_LIST
        BloomMap   *map; // VAL_MAP
        BloomFunc  *fn;  // VAL_FUNC
    };
} BloomValue;
```

Lists use a flat `BloomValue *items` array — all values are stored inline, adjacent in memory. This gives the CPU cache a straight shot through the data during iteration, which matters for the AI math workloads.

Maps store keys and values in parallel flat arrays with a separate `uint8_t *states` array marking each slot as `EMPTY`, `LIVE`, or `DEAD` (tombstone). A separate `order[]` index array preserves insertion order for deterministic iteration.

### Error Recovery

All errors funnel through `error_runtime()` in `error.c`. Before jumping, the function saves the error message to `g_bx_last_error`. It then checks `g_bx_try_depth` — if positive, it jumps to the innermost try frame's `jmp_buf`. Otherwise it jumps to the top-level `setjmp` in `main.c`, which in file mode calls `exit(1)` and in REPL mode resets the prompt.

This means try/catch adds zero overhead to the happy path — there is no stack unwinding, no object construction. It is a plain C `setjmp`/`longjmp` with a small bookkeeping struct.

### String Interning (v1.0.1.0)

String literals in the compiled bytecode are interned — every unique string constant is stored exactly once in an intern table. This saves memory and enables pointer-equality checks. The intern table lives in `value.c` and is a dynamic array of `char*` entries. Cleanup at shutdown frees non-interned strings; interned strings are immortal.

### Computed Goto Dispatch (v1.0.1.0)

The VM uses GCC's computed goto extension for threaded code dispatch — each opcode is a label in a `dispatch_table[]` array, and the main loop dispatches via `goto *dispatch_table[op]`. This eliminates the conventional `switch`/`while` overhead, yielding ~8% faster execution across most workloads.

### Constant Folding

The compiler folds arithmetic on literal values at compile time. `2 * 1024` emits a single `OP_CONST 2048` rather than two pushes and a multiply. This is done in `compile_node` for `NODE_BINOP` when both children are `NODE_INT_LIT` or `NODE_FLOAT_LIT`. String concatenation on two string literals is also folded.

### Debugging the VM

Pass `-d` (or `--debug`) to dump the bytecode disassembly to stderr before execution, then run normally. The disassembler in `vm.c` prints each chunk (the top level followed by every nested function chunk, named `script.bx :: func`), one instruction per line with its byte offset, source line, opcode name and decoded operands: constants are shown with their values (`K[1] 20`), names with the variable name (`n[0] fib`), and jump operands with their target address (`off=9 ; -> 0017`). `--debug` also works with `-e` (the chunk is labelled `<eval>`).

`--profile` (and `--check`, which parses and compiles without running) are described in the CLI section near the top of this document.

### Language server (`bloomx-lsp`)

`make` also builds `bloomx-lsp`, a small editor-independent Language Server Protocol server that speaks JSON-RPC 2.0 over stdin/stdout with `Content-Length` framing. It links the real lexer, parser and compiler, so its diagnostics are the same errors the interpreter reports — without executing the script.

| Message | Behaviour |
|---|---|
| `initialize` / `initialized` | textDocumentSync = 1 (full text), hover, completion with `.` trigger |
| `textDocument/didOpen`, `didChange`, `didSave` | compile the document and publish diagnostics (`textDocument/publishDiagnostics`): at most the first compile error, with its code, line/column, severity 1 and the plain message |
| `textDocument/didClose` | forget the document and clear its diagnostics |
| `textDocument/hover` | markdown docs for keywords and builtins (dotted names such as `str.upper` resolve as a whole), otherwise the trimmed `func ...` or variable-binding line from the document |
| `textDocument/completion` | keywords, builtins, and identifiers found in the document |
| `shutdown` / `exit` | standard handshake (exit code 0 after shutdown, 1 otherwise) |

Diagnostics are compile-only: nothing runs, imports are not loaded, and the coloured error text the CLI prints is suppressed, so stdout carries only protocol frames and stderr stays quiet. Unknown requests receive JSON-RPC error `-32601`. The test client is `tools/test_lsp.py` (`make test-lsp`, needs `python3`).

---

*BloomX — built from scratch, built to last.*
