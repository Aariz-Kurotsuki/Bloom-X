# 3. Syntax

Every form in the language on one page. For the full rules and examples of each
construct see the [Language Reference](../bloomx_docs.md) or [`LANGUAGE.md`](../../LANGUAGE.md).

## Comments

```bloomx
// single-line comment

/// multi-line
    comment ///
```

## Blocks and newlines

- `[ ... ]` is a block. No curly braces, no `begin`/`end`, no indentation rules.
- Statements are separated by newlines. There are no semicolons.
- One statement fits on one logical line (no line continuations), except map
  literals, which may span lines.

## Literals

```bloomx
42   -7   0                      // int (signed 64-bit)
3.14   1e10   2e-3              // float
"text\n\t\"\\"                   // str (escapes: \n \t \\ \")
"""multi
line"""                          // str across several lines
</"x = {x + 1}"/>                // interpolated str (any expression inside { })
true   false                     // bool
none                             // none
/[1, 2, 3]                       // list
#{"name": "Kuro", "n": 1}        // map (string keys)
```

## Variables

```bloomx
letx x: 10          // declare a new binding in this scope (declare before use)
x = 11              // update an existing binding
xs[0] = 99          // list index assignment
m["k"] = 1          // map key assignment / add
```

`letx` always creates a binding in the current scope. It shadows an outer name
instead of changing it. Plain `=` never creates a name.

## Operators

Loosest to tightest binding:

```
or  →  ??  →  and  →  not  →  comparisons / in  →  + -  →  * / %  →  unary -  →  postfix
```

```bloomx
a + b   a - b   a * b   a / b   a % b   -a
a <| b   a |> b   a <= b   a >= b   a == b   a != b
a and b   a or b   not a
x ?? fallback                    // fallback when x is none
v in list                        // membership test (list or map)
```

- Less-than and greater-than are written `<|` and `|>`.
- `and` / `or` short-circuit and return the deciding operand.
- Comparisons do not chain: write `a <| b and b <| c`.
- `==` / `!=` never raise on mixed types; ordering comparisons do.

### Push into (`:>`)

A statement form. The parentheses are required:

```bloomx
letx xs: /[1, 2, 3]
(4) :> xs              // append → /[1, 2, 3, 4]
(0, 99) :> xs          // insert 99 at index 0 → /[99, 1, 2, 3, 4]

letx m: #{}
("name", "Kuro") :> m  // set key → #{"name": "Kuro"}
```

## if / elif / else

```bloomx
if x |> 10: [
    write("big")
] elif x == 10: [
    write("exact")
] else: [
    write("small")
]
```

Falsy values: `false`, `none`, `0`, `0.0`, `""`, `[]`, `#{}`.

## switch / case

```bloomx
switch value: [
    case 1: [ write("one") ]
    case "a": [ write("letter a") ]
    else: [ write("other") ]       // optional, must be last
]
```

Cases are compared with `==`, top to bottom; the first match runs. No
fallthrough. At least one `case` is required.

## Loops

```bloomx
cycle 5: [ ... ]                           // repeat 5 times
cycle while cond: [ ... ]                  // while condition
cycle each item in list: [ ... ]           // item (list, string or map keys)
cycle each i, item in list: [ ... ]        // index, item
cycle each key, val in map: [ ... ]        // key, value
cycle each ch in "text": [ ... ]           // characters of a string
cycle each @throttle item in list: [ ... ] // yield 1 ms per iteration
break                                      // leave the innermost loop
continue                                   // skip to the next iteration
```

`break` and `continue` outside a loop are compile errors.

## Functions

```bloomx
func add(a: int, b: int = 2) -> int: [    // trailing parameters may have defaults
    <~ a + b                               // <~ returns a value
]

letx double: func(v) -> any: [ <~ v * 2 ]  // anonymous function (lambda)
write(add(3))       // 5
write(double(5))    // 10
```

- Type annotations are documentation, not runtime checks.
- Falling off the end returns `none`.
- Functions are first-class values and capture the scope where they are defined.
- `<~` outside a function is a compile error.

## Errors

```bloomx
try: [
    letx z: 1 / 0
] catch err: [                             // err = error message (str)
    write("caught:", err)
]

assert(cond, "message")                    // runtime assertion
assert(cond)
```

## Statements and helpers

```bloomx
pulse: [ ... <~ value ]                    // run this block now as an anonymous function
probe x   probe x, y   probe *             // debug: value and type, or the whole scope
swap(a, b)                                 // swap two variables in place
eval("1 + 2")                              // run source in the current scope → 3
exit()   exit(1)                           // terminate with exit code 0 / 1
</>                                        // terminate the program (statement)
```

## Modules

```bloomx
resonate math                              // short stdlib name
resonate "stdlib/math.bx"                  // full form (path relative to this file)
resonate "stdlib/math.bx" as math          // namespace map: math.PI, math.sq(5)
resonate sq, dot from "stdlib/math.bx"     // selected names only
```

## Foreign functions (FFI)

Top level of a script or module only:

```bloomx
foreign "libm.so": [
    func cos(x: float64) -> float64
]
write(cos(0.0))    // 1.0
```

See section 20 of the [Language Reference](../bloomx_docs.md) for types,
`struct`, `out`/`in` parameters, `consumes`, and callbacks.

## Keywords

Reserved words (cannot be used as variable names):

```
func  if  elif  else  switch  case  cycle  each  while  in
true  false  none  and  or  not  break  continue
resonate  foreign  as  try  catch  probe  pulse  letx
int  float  str  bool  void
```

`from` is not reserved — it is recognised only inside a `resonate` line. `match`
is not a keyword either. `write`, `read`, `assert`, `swap`, `exit`, `eval`, `len`,
`type`, `help` and the `num.` / `str.` / `list.` / `map.` / `io.` / `sys.` / `net.`
/ `proc.` / `json.` / `ffi.` names are built-ins, not keywords.

---

**Prev:** [Introduction](01-introduction.md) | **Next:** [Full Documentation](../bloomx_docs.md)
