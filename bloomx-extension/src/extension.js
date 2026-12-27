const vscode = require("vscode");

const KEYWORDS = [
  "func", "cycle", "if", "elif", "else", "switch", "case", "while", "each", "in",
  "resonate", "foreign", "break", "continue", "probe", "pulse", "as", "from",
  "try", "catch", "letx", "@throttle",
  "true", "false", "none", "and", "or", "not"
];

const TYPES = ["int", "float", "str", "bool", "void", "any", "list", "func", "map"];
const BUILTINS = [
  "write", "read", "len", "type", "eval", "exit", "help", "assert", "swap", "push", "time",
  "sqrt", "pow", "abs", "floor", "ceil", "read_file", "write_file",
  "ffi.errno",
  "list.len", "list.push", "list.pop", "list.first", "list.last", "list.sort", "list.slice",
  "list.merge", "list.at", "list.type", "list.typed",
  "str.len", "str.bytes", "str.upper", "str.lower", "str.char", "str.from", "str.split",
  "str.has", "str.trim", "str.replace", "str.starts_with", "str.ends_with", "str.index",
  "str.join", "str.repeat", "str.fmt", "str.sprintf",
  "num.int", "num.float", "num.abs", "num.sqrt", "num.pow", "num.floor", "num.ceil",
  "num.round", "num.rand", "num.log", "num.exp", "num.sigmoid", "num.tanh", "num.relu",
  "map.get", "map.has", "map.del", "map.keys", "map.vals", "map.len", "map.merge",
  "json.parse", "json.stringify",
  "io.time", "io.read_file", "io.write_file", "io.exists", "io.delete_file", "io.append_file",
  "sys.mem_free", "sys.sleep", "sys.cpu_count", "sys.time_ms", "sys.args",
  "net.tcp", "net.bind", "net.listen", "net.accept", "net.connect", "net.send", "net.recv",
  "net.close", "net.settimeout", "net.setheartbeat", "net.flush", "net.send_file",
  "net.recv_file", "net.local_port", "net.chunk", "net.negotiate",
  "proc.run"
];

// Builtin namespace members, offered for dot completion (`str.` -> `str.len` ...).
const LIB_MEMBERS = {
  list: ["len", "push", "pop", "first", "last", "sort", "slice", "merge", "at", "type", "typed"],
  str: ["upper", "lower", "len", "bytes", "split", "join", "trim", "replace", "starts_with", "ends_with", "index", "char", "from", "has", "repeat", "fmt", "sprintf"],
  io: ["read_file", "write_file", "append_file", "exists", "delete_file", "time"],
  num: ["abs", "sqrt", "pow", "floor", "ceil", "round", "rand", "int", "float", "log", "exp", "sigmoid", "tanh", "relu"],
  sys: ["mem_free", "sleep", "cpu_count", "time_ms", "args"],
  map: ["get", "has", "del", "keys", "vals", "len", "merge"],
  json: ["parse", "stringify"],
  net: ["tcp", "bind", "listen", "accept", "connect", "send", "recv", "close", "settimeout", "setheartbeat", "flush", "send_file", "recv_file", "local_port", "chunk", "negotiate"],
  proc: ["run"],
  ffi: ["errno"]
};

// Public helpers of stdlib/list.bx that the VM loads into the root scope
// lazily, so they work without `resonate list` (is_preloaded_list_name in
// bloomx/src/vm.c).  `map` and `any` are type names too; hover tells them
// apart by a following `(`.
const PRELOADED_LIST_HELPERS = [
  "sum", "reverse", "range", "has_deep", "map", "filter", "reduce", "walk", "any",
  "all", "min_val", "max_val", "zip", "flatten"
];

// Functions exported by each bundled stdlib module.  A short resonate such as
// `resonate json` makes these names available in the current scope; the
// scanner uses this table to offer them in completion and hover.
const STDLIB_MODULES = {
  json: ["json_parse", "json_parse_strict", "json_stringify", "json_roundtrip"],
  math: ["degrees", "clamp", "max", "min", "sq", "cube", "sign", "gcd", "lcm",
         "factorial", "sigmoid", "relu", "tanh_fn", "leaky_relu", "softmax", "dot"],
  list: ["sum", "reverse", "range", "has_deep", "map", "filter", "reduce", "walk",
         "any", "all", "min_val", "max_val", "zip", "flatten"],
  str: ["repeat", "pad_left", "pad_right", "is_digit", "is_alpha", "count",
        "parse_int", "parse_float", "chr", "ord", "fmt", "sprintf"],
  io: ["read_lines", "read_int", "read_float", "clear_screen", "sleep"],
  net: ["net_send_all", "net_recv_exact", "net_recv_until_eof", "net_send_file",
        "net_recv_file", "net_server"],
  os: ["join", "basename", "dirname", "exists", "args"],
  proc: ["proc_run", "proc_ok", "proc_output", "proc_signal", "proc_check", "proc_lines"],
  time: ["now", "elapsed", "bench", "fmt", "sleep"],
  sigil: ["sigil_sha256", "sigil_hmac_sha256", "sigil_hkdf_sha256", "sigil_hchacha20",
          "sigil_chacha20_block", "sigil_chacha20_xor", "sigil_poly1305",
          "sigil_poly1305_verify", "sigil_chacha20_poly1305_seal",
          "sigil_chacha20_poly1305_open", "sigil_xchacha20_poly1305_seal",
          "sigil_xchacha20_poly1305_open", "sigil_hex", "sigil_unhex", "sigil_text_bytes"]
};

const HOVER_DOCS = {
  "cycle each": "Loop over each item in a list.\n\nExample:\n`cycle each item in nums: [ ... ]`",
  "in": "Membership operator or loop keyword.\n\n- Loop: `cycle each item in nums: [ ... ]`\n- Membership: `item in nums`",
  "func": "Define a function.\n\nExample:\n`func add(a: int, b: int) -> int: [ <~ a + b ]`",
  "letx": "Declare a new local variable in the current scope (never walks up, shadows outer names).\n\nExample:\n`letx acc: 0`",
  "resonate": "Import and execute another `.bx` file into current scope.\n\nExample:\n`resonate \"stdlib/list.bx\"`\n\nShort form for the bundled stdlib (no quotes, no `.bx`):\n`resonate json`",
  "from": "Selective resonate — import only named functions from a stdlib file.\n\nExample:\n`resonate softmax, dot from \"stdlib/math.bx\"`",
  "as": "Namespace alias for resonator: binds the module's globals as a map under the given name.\n\nExample:\n`resonate \"stdlib/math.bx\" as math`\n`write(math.dot(a, b))`",
  "try": "Start a protected block that catches runtime errors.\n\nExample:\n`try: [ ... ] catch err: [ ... ]`",
  "catch": "Catch clause for a preceding `try` block.",
  "map": "Hash map type. Literal: `#{\"key\": val}`. Access: `m[\"key\"]`.",
  "sys": "System builtins: sys.sleep(ms), sys.time_ms(), sys.mem_free(), sys.cpu_count(), sys.args()",
  "??": "Nullish coalescing. Returns right side if left is `none`.\n\n`val = map.get(m, \"x\") ?? \"default\"`",
  "probe *": "Dump entire current scope to stdout.",
  "#{}": "Map literal syntax.\n\nExample:\n`m = #{\"name\": \"BloomX\", \"v\": 1}`",
  "<~": "Return from function.",
  "</>": "Exit token.",
  "swap": "Swap the values of two variables.\n\nExample:\n`swap(a, b)`",
  "assert": "Assert a condition, raise error if false.\n\nExample:\n`assert(x > 0, \"x must be positive\")`",
  "@throttle": "Loop hint to prevent CPU hogging in tight loops.\n\nExample:\n`@throttle\ncycle each item in items: [ ... ]`",
  "list.slice": "Extract a slice from a list.\n\nExample:\n`sub = list.slice(nums, 0, 3)`",
  "sys.args": "Get command line arguments as a list.\n\nExample:\n`args = sys.args()`",

  // Type names (shown when hovering an annotation or a type in `TYPES`)
  "int": "**int** — 64-bit signed integer.\n\nExample: `letx total: 0`",
  "float": "**float** — double-precision floating-point number.\n\nExample: `letx ratio: 0.5`",
  "str": "**str** — immutable, reference-counted UTF-8 string.\n\nExample: `name = \"Kuro\"`",
  "bool": "**bool** — `true` or `false`.",
  "void": "**void** — a function that returns no value.",
  "any": "**any** — any BloomX value.",
  "list": "**list** — ordered sequence of values.\n\nLiteral: `/[1, 2, 3]`. Stdlib module: `resonate list`. Its helpers (`map`, `filter`, `reduce`, `sum`, `walk`, ...) are preloaded, so they work without `resonate list`.",
  "func": "**func** — first-class function value.\n\nExample: `func add(a: int, b: int) -> int: [ <~ a + b ]`",
  "none": "**none** — the absence of a value.",

  // Short-resonate stdlib modules
  "json": "**json** — stdlib module, load with `resonate json` (or `resonate \"stdlib/json.bx\"`).\n\nAdds `json_parse`, `json_parse_strict`, `json_stringify`, `json_roundtrip`. The builtins `json.parse` / `json.stringify` are always available without it.",
  "math": "**math** — stdlib module, load with `resonate math` (or `resonate \"stdlib/math.bx\"`).\n\nAdds `degrees`, `clamp`, `max`, `min`, `sq`, `cube`, `sign`, `gcd`, `lcm`, `factorial`, `sigmoid`, `relu`, `tanh_fn`, `leaky_relu`, `softmax`, `dot`.",
  "io": "**io** — builtin namespace (`io.time`, `io.read_file`, ...). The stdlib module `resonate io` adds `read_lines`, `read_int`, `read_float`, `clear_screen`, `sleep`.",
  "num": "**num** — builtin numeric namespace: `num.abs`, `num.sqrt`, `num.pow`, `num.floor`, `num.ceil`, `num.round`, `num.rand`, `num.int`, `num.float`, `num.log`, `num.exp`, `num.sigmoid`, `num.tanh`, `num.relu`.",
  "os": "**os** — stdlib module, load with `resonate os` (or `resonate \"stdlib/os.bx\"`).\n\nAdds `join`, `basename`, `dirname`, `exists`, `args`.",
  "time": "**time** — stdlib module, load with `resonate time` (or `resonate \"stdlib/time.bx\"`).\n\nAdds `now`, `elapsed`, `bench`, `fmt`, `sleep`.",
  "net": "**net** — TCP namespace: `net.tcp`, `net.bind`, `net.listen`, `net.accept`, `net.connect`, `net.send`, `net.recv`, `net.close`, `net.flush`, `net.settimeout`, `net.setheartbeat`, `net.send_file`, `net.recv_file`, `net.local_port`, `net.chunk`, `net.negotiate`. The stdlib module `resonate net` adds `net_send_all`, `net_recv_exact`, `net_recv_until_eof`, `net_send_file`, `net_recv_file`, `net_server`.",
  "proc": "**proc** — builtin namespace with `proc.run(program, args)`. The stdlib module `resonate proc` adds `proc_run`, `proc_ok`, `proc_output`, `proc_signal`, `proc_check`, `proc_lines`.",
  "ffi": "**ffi** — foreign-function namespace: `ffi.errno()` returns the C `errno` left by the last failed foreign call.",

  // Language forms added since 0.0.6
  "switch": "**switch / case** — multi-way branch compared with `==`, no fallthrough.\n\n```bloomx\nswitch value: [\n    case 1: [ write(\"one\") ]\n    case \"a\": [ write(\"letter a\") ]\n    else: [ write(\"other\") ]\n]\n```",
  "case": "**case** — a branch of `switch`: `case value: [ ... ]`. Compared with the subject using `==`, first match wins.",
  "foreign": "**foreign** — declare C functions from a shared library (FFI). Top level of a script or a resonated bridge module only.\n\n```bloomx\nforeign \"libm.so\": [\n    func cos(x: float64) -> float64\n]\n```",
  ":>": "**push into a list or map** — `(4) :> xs` appends, `(0, 99) :> xs` inserts at index 0, `(\"k\", v) :> m` sets a map key.",

  // Builtin namespace members
  "ffi.errno": "**ffi.errno()** — C `errno` from the last failed foreign call, as an int.",
  "list.merge": "**list.merge(a, b)** — new list combining a and b.",
  "list.at": "**list.at(lst, i)** — item at index i, or `none` when i is out of range. A negative i counts from the end.",
  "list.type": "**list.type(lst)** — `\"empty\"`, the shared item type name (`int`, `float`, `str`, ...), or `\"mixed\"`.",
  "list.typed": "**list.typed(lst, type)** — raise an error unless every item has the given type; returns the list. Valid type names: `any`, `int`, `float`, `str`, `bool`, `none`, `list`, `map`, `func`, `mixed`.",
  "str.bytes": "**str.bytes(s)** — length of the string in bytes.",
  "str.fmt": "**str.fmt(tpl, args)** — fill `{}` / `{N}` placeholders from a list of values.\n\n`str.fmt(\"Hello, {}! You have {} new messages.\", /[\"Kuro\", 3])`",
  "str.sprintf": "**str.sprintf(tpl, args)** — alias of `str.fmt`.",
  "io.time": "**io.time()** — current wall-clock time in seconds since the Unix epoch.",
  "io.read_file": "**io.read_file(path)** — read a file as a string.",
  "io.write_file": "**io.write_file(path, text)** — write (overwrite) text to a file.",
  "io.append_file": "**io.append_file(path, text)** — append text to a file.",
  "io.exists": "**io.exists(path)** — true if the path exists.",
  "io.delete_file": "**io.delete_file(path)** — delete a file; true on success.",
  "proc.run": "**proc.run(program, args)** — run a program directly (no shell) and wait for it. Returns `#{\"stdout\": str, \"stderr\": str, \"exit_code\": int}`; death by signal is reported as `128 + N`. A start failure raises a catchable error.",
  "net.tcp": "**net.tcp()** — create a TCP socket.",
  "net.bind": "**net.bind(sock, host, port)** — bind a socket to host:port (port 0 picks a free port).",
  "net.listen": "**net.listen(sock, backlog)** — start listening.",
  "net.accept": "**net.accept(sock)** — accept one connection (runs the CONNECT/CONNECT_OK handshake).",
  "net.connect": "**net.connect(host, port)** — connect to a TCP server. A third argument forces the chunk size.",
  "net.send": "**net.send(sock, data)** — queue data for sending.",
  "net.recv": "**net.recv(sock [, max])** — receive data (`\"\"` on timeout, `none` on EOF).",
  "net.close": "**net.close(sock)** — flush any pending transfer, disconnect and free the socket.",
  "net.settimeout": "**net.settimeout(sock, seconds)** — set the socket timeout (default 5; 0 = don't wait).",
  "net.setheartbeat": "**net.setheartbeat(sock, seconds)** — heartbeat interval in seconds (0 = off).",
  "net.flush": "**net.flush(sock)** — flush queued data.",
  "net.send_file": "**net.send_file(sock, path)** — send a file over the socket.",
  "net.recv_file": "**net.recv_file(sock, path)** — receive a file into path. Returns `#{\"name\": str, \"bytes\": int}`.",
  "net.local_port": "**net.local_port(sock)** — port the socket is bound to.",
  "net.chunk": "**net.chunk(sock)** — the socket's negotiated (or forced) chunk size in bytes, 0 if unset.",
  "net.negotiate": "**net.negotiate(list_a, list_b)** — largest common chunk size from two lists of sizes, 0 if none."
,
  // Bare literal builtins (k_literal_builtins in bloomx/src/vm.c): same
  // opcodes as the num.* / io.* names, no lsp.c doc entry of their own.
  "sqrt": "**sqrt(x)** — square root (same as `num.sqrt`).",
  "pow": "**pow(x, y)** — x raised to the power y (same as `num.pow`).",
  "abs": "**abs(x)** — absolute value (same as `num.abs`).",
  "floor": "**floor(x)** — round down (same as `num.floor`).",
  "ceil": "**ceil(x)** — round up (same as `num.ceil`).",
  "read_file": "**read_file(path)** — read a file as a string (same as `io.read_file`).",
  "write_file": "**write_file(path, text)** — write text to a file (same as `io.write_file`).",

  // Remaining builtin docs, copied from bloomx/src/lsp.c (k_builtin_docs) so
  // every top-level builtin and every namespace member offered by completion
  // also has hover text.
  "write": "**write(...values)** — print values to stdout, separated by spaces, ending with a newline.",
  "read": "**read()** — read one line from stdin.",
  "len": "**len(x)** — length of a string, list or map.",
  "type": "**type(x)** — name of a value's type as a string (`\"int\"`, `\"str\"`, `\"list\"`, ...).",
  "push": "**push(list, value)** — append `value` to the list variable (same as `list.push`).",
  "eval": "**eval(source)** — parse and run BloomX source in the current scope.",
  "help": "**help(topic)** — show built-in help: `help()`, `help(\"str\")`, `help(my_func)`.",
  "exit": "**exit([code])** — terminate immediately, optionally with an exit code.",

  "num.int": "**num.int(x)** — convert to integer.",
  "num.float": "**num.float(x)** — convert to float.",
  "num.abs": "**num.abs(x)** — absolute value.",
  "num.sqrt": "**num.sqrt(x)** — square root.",
  "num.pow": "**num.pow(x, y)** — x to the power of y.",
  "num.floor": "**num.floor(x)** — round down.",
  "num.ceil": "**num.ceil(x)** — round up.",
  "num.round": "**num.round(x)** — round to the nearest integer.",
  "num.rand": "**num.rand()** — random float between 0.0 and 1.0.",
  "num.log": "**num.log(x)** — natural logarithm.",
  "num.exp": "**num.exp(x)** — e raised to x.",
  "num.sigmoid": "**num.sigmoid(x)** — logistic sigmoid.",
  "num.tanh": "**num.tanh(x)** — hyperbolic tangent.",
  "num.relu": "**num.relu(x)** — max(0, x).",
  "str.len": "**str.len(s)** — length of the string in characters (UTF-8 code points).",
  "str.upper": "**str.upper(s)** — convert to uppercase.",
  "str.lower": "**str.lower(s)** — convert to lowercase.",
  "str.char": "**str.char(s, i)** — character (UTF-8 code point) at index i; negative counts from the end.",
  "str.from": "**str.from(x)** — convert any value to a string.",
  "str.split": "**str.split(s, sep)** — split the string into a list.",
  "str.has": "**str.has(s, sub)** — true if s contains sub.",
  "str.trim": "**str.trim(s)** — remove leading and trailing whitespace.",
  "str.replace": "**str.replace(s, old, new)** — replace all occurrences of old with new.",
  "str.starts_with": "**str.starts_with(s, prefix)** — true if s starts with prefix.",
  "str.ends_with": "**str.ends_with(s, suffix)** — true if s ends with suffix.",
  "str.index": "**str.index(s, sub)** — character index of sub in s, or -1 if not found.",
  "str.join": "**str.join(list, sep)** — join a list into a string with a separator.",
  "str.repeat": "**str.repeat(s, n)** — repeat the string n times.",
  "list.len": "**list.len(lst)** — number of items.",
  "list.push": "**list.push(lst, x)** — append x to the list.",
  "list.pop": "**list.pop(lst)** — remove and return the last item.",
  "list.first": "**list.first(lst)** — first item (no removal).",
  "list.last": "**list.last(lst)** — last item (no removal).",
  "list.sort": "**list.sort(lst)** — sort the list in place (numbers, then strings).",
  "map.get": "**map.get(m, key)** — value for key, or `none` when missing.",
  "map.has": "**map.has(m, key)** — true if the key exists.",
  "map.del": "**map.del(m, key)** — delete a key in place.",
  "map.keys": "**map.keys(m)** — list of all keys (insertion order).",
  "map.vals": "**map.vals(m)** — list of all values (insertion order).",
  "map.len": "**map.len(m)** — number of entries.",
  "map.merge": "**map.merge(a, b)** — new map with all of a, then b (b wins on conflict).",
  "sys.mem_free": "**sys.mem_free()** — free RAM in MB.",
  "sys.sleep": "**sys.sleep(ms)** — sleep for the given number of milliseconds.",
  "sys.cpu_count": "**sys.cpu_count()** — number of logical CPU cores.",
  "sys.time_ms": "**sys.time_ms()** — monotonic time in milliseconds.",
  "json.parse": "**json.parse(text [, strict])** — parse one JSON document into a value. With `strict = true`, duplicate keys raise an error.",
  "json.stringify": "**json.stringify(value)** — serialize a value as compact JSON.",
};

// Hover docs for the preloaded stdlib/list.bx helpers.  Shown when the name is
// called (`walk(xs, f)`), so a type name like `map` or `any` keeps its type
// doc everywhere else.
const PRELOADED_LIST_DOCS = {
  "sum": "**sum(lst)** — sum of the numbers in lst.",
  "reverse": "**reverse(lst)** — new list with the items in reverse order.",
  "range": "**range(start, stop)** — list of integers from start up to stop (exclusive).",
  "has_deep": "**has_deep(lst, val)** — true if any item equals val (value equality, nested lists and maps included).",
  "map": "**map(lst, f)** — new list with f(item) for each item.",
  "filter": "**filter(lst, f)** — new list of the items where f(item) is true.",
  "reduce": "**reduce(lst, f, init)** — fold the list into one value; f(acc, item) returns the new accumulator.",
  "walk": "**walk(lst, f)** — call f(cur, next, i) for each item in order; next is `none` on the last item. Returns `none`.\n\nPreloaded from `stdlib/list.bx`; no `resonate list` needed.",
  "any": "**any(lst, f)** — true if f(item) is true for at least one item.",
  "all": "**all(lst, f)** — true if f(item) is true for every item.",
  "min_val": "**min_val(lst)** — smallest numeric value in the list.",
  "max_val": "**max_val(lst)** — largest numeric value in the list.",
  "zip": "**zip(a, b)** — pair items from two lists into a list of 2-item lists.",
  "flatten": "**flatten(lst)** — flatten one level of nested lists."
};

// Return types of builtin calls that are obvious from the name, used for
// hover on `x = num.int(...)` style initialisers.
const CALL_RETURN_TYPES = {
  "num.int": "int", "num.round": "int", "num.floor": "int", "num.ceil": "int",
  "num.float": "float", "num.abs": "any", "num.sqrt": "float", "num.pow": "float",
  "num.rand": "float", "num.log": "float", "num.exp": "float",
  "num.sigmoid": "float", "num.tanh": "float", "num.relu": "float",
  "len": "int", "str.len": "int", "list.len": "int", "map.len": "int",
  "str.index": "int", "str.char": "str", "str.upper": "str", "str.lower": "str",
  "str.trim": "str", "str.replace": "str", "str.join": "str", "str.repeat": "str",
  "str.from": "str", "str.split": "list", "str.has": "bool",
  "str.starts_with": "bool", "str.ends_with": "bool",
  "type": "str", "list.first": "any", "list.last": "any", "list.pop": "any",
  "list.slice": "list", "list.merge": "list", "map.keys": "list", "map.vals": "list",
  "map.get": "any", "map.has": "bool", "map.merge": "map",
  "io.time": "float", "io.read_file": "str", "io.exists": "bool", "io.delete_file": "bool",
  "sys.mem_free": "int", "sys.sleep": "none", "sys.cpu_count": "int",
  "sys.time_ms": "int", "sys.args": "list", "time": "float",
  "json.parse": "any", "json.stringify": "str",
  "list.at": "any", "list.type": "str", "list.typed": "list", "walk": "none",
  "str.bytes": "int", "str.fmt": "str", "str.sprintf": "str",
  "proc.run": "map", "proc_run": "map", "proc_ok": "bool", "proc_output": "str",
  "proc_signal": "int", "proc_check": "map", "proc_lines": "list"
};

function getConfig() {
  return vscode.workspace.getConfiguration("bloomx");
}

function activate(context) {
  const diagnostics = vscode.languages.createDiagnosticCollection("bloomx");
  context.subscriptions.push(diagnostics);
  context.subscriptions.push(
    vscode.commands.registerCommand("bloomx.runFile", () => runCurrentBloomxFile())
  );

  if (getConfig().get("enableCompletions", true)) {
    context.subscriptions.push(
      vscode.languages.registerCompletionItemProvider(
        { language: "bloomx", scheme: "file" },
        createCompletionProvider(),
        "."
      )
    );
  }

  if (getConfig().get("enableHover", true)) {
    context.subscriptions.push(
      vscode.languages.registerHoverProvider(
        { language: "bloomx", scheme: "file" },
        createHoverProvider()
      )
    );
  }

  if (getConfig().get("enableDiagnostics", true)) {
    const refresh = (doc) => {
      if (doc.languageId !== "bloomx") return;
      diagnostics.set(doc.uri, computeDiagnostics(doc));
    };
    context.subscriptions.push(
      vscode.workspace.onDidOpenTextDocument(refresh),
      vscode.workspace.onDidChangeTextDocument((e) => refresh(e.document)),
      vscode.workspace.onDidSaveTextDocument(refresh),
      vscode.workspace.onDidCloseTextDocument((doc) => diagnostics.delete(doc.uri))
    );
    vscode.workspace.textDocuments.forEach(refresh);
  }

  context.subscriptions.push(
    vscode.workspace.onDidChangeConfiguration((e) => {
      if (e.affectsConfiguration("bloomx")) {
        vscode.window.showInformationMessage("BloomX settings changed. Reload window to fully reinitialize providers.");
      }
    })
  );
}

function deactivate() {}

async function runCurrentBloomxFile() {
  const editor = vscode.window.activeTextEditor;
  if (!editor || editor.document.languageId !== "bloomx") {
    vscode.window.showWarningMessage("Open a BloomX (.bx) file to run.");
    return;
  }

  const config = getConfig();
  const shouldSave = config.get("saveBeforeRun", true);
  const executablePath = config.get("executablePath", "bloomx");
  const doc = editor.document;

  if (shouldSave && doc.isDirty) {
    const ok = await doc.save();
    if (!ok) {
      vscode.window.showErrorMessage("Could not save file before running BloomX.");
      return;
    }
  }

  const filePath = doc.uri.fsPath;
  const cwd = vscode.workspace.getWorkspaceFolder(doc.uri)?.uri.fsPath;
  const terminal = vscode.window.createTerminal({
    name: "BloomX Run",
    cwd
  });

  terminal.show(true);
  terminal.sendText(`${shellQuote(executablePath)} ${shellQuote(filePath)}`);
}

function shellQuote(value) {
  if (!value) return "''";
  return `'${String(value).replace(/'/g, `'\\''`)}'`;
}

/* ── Source scanning and type inference ──────────────────────────────────── */

// Split `text` on `sep` at nesting depth 0, ignoring separators inside
// strings and brackets.  Used for parameter lists (`a: int, b: str = "x"`).
function splitTopLevel(text, sep) {
  const out = [];
  let cur = "";
  let depth = 0;
  let quote = null;
  for (let i = 0; i < text.length; i++) {
    const ch = text[i];
    if (quote) {
      cur += ch;
      if (ch === "\\" && i + 1 < text.length) {
        cur += text[++i];
        continue;
      }
      if (ch === quote) quote = null;
      continue;
    }
    if (ch === "\"") { quote = ch; cur += ch; continue; }
    if (ch === "(" || ch === "[" || ch === "{") depth++;
    if (ch === ")" || ch === "]" || ch === "}") depth--;
    if (ch === sep && depth === 0) { out.push(cur); cur = ""; continue; }
    cur += ch;
  }
  if (cur.trim() !== "") out.push(cur);
  return out;
}

// Parse a `func` parameter list into [{name, type, hasDefault, defaultText}].
function parseParams(paramText) {
  const params = [];
  for (const raw of splitTopLevel(paramText || "", ",")) {
    const text = raw.trim();
    if (!text) continue;
    const eq = text.match(/^([^=]*?)\s*=(?!=)\s*(.*)$/);
    const decl = (eq ? eq[1] : text).trim();
    const def = eq ? eq[2].trim() : null;
    const m = decl.match(/^([A-Za-z_][A-Za-z0-9_]*)\s*(?::\s*([A-Za-z_][A-Za-z0-9_]*))?$/);
    if (!m) continue;
    let type = m[2] || null;
    if (!type && def !== null) type = inferTypeFromExpr(def, null);
    params.push({
      name: m[1],
      type: type || "any",
      hasDefault: eq !== null,
      defaultText: def
    });
  }
  return params;
}

// Best-effort static type of a right-hand-side expression.  Deliberately
// small and literal-driven: BloomX types are not enforced at runtime, so
// hover shows these as hints only.  `known` maps names to earlier variables.
function inferTypeFromExpr(expr, known) {
  if (expr === null || expr === undefined) return null;
  let e = String(expr).trim();
  if (!e) return null;

  // Drop a trailing line comment that is not inside a string.
  let quote = null;
  for (let i = 0; i < e.length; i++) {
    const ch = e[i];
    if (quote) {
      if (ch === "\\") { i++; continue; }
      if (ch === quote) quote = null;
      continue;
    }
    if (ch === "\"") { quote = ch; continue; }
    if (ch === "/" && e[i + 1] === "/") { e = e.slice(0, i).trim(); break; }
  }
  if (!e) return null;

  if (e.startsWith("</\"")) return "str";                 // interpolated string
  if (e.startsWith("\"")) return "str";
  if (/^-?\d+$/.test(e)) return "int";
  if (/^-?\d+\.\d+([eE][+-]?\d+)?$/.test(e) || /^-?\d+[eE][+-]?\d+$/.test(e)) return "float";
  if (/^(true|false)$/.test(e)) return "bool";
  if (/^none$/.test(e)) return "none";
  if (e.startsWith("#{")) return "map";
  if (e.startsWith("/[") || e.startsWith("[")) return "list";
  if (/^func\b/.test(e)) return "func";

  const call = e.match(/^([A-Za-z_][A-Za-z0-9_.]*)\s*\(/);
  if (call) {
    const rt = CALL_RETURN_TYPES[call[1]];
    if (rt) return rt;
    return null;
  }

  const ident = e.match(/^([A-Za-z_][A-Za-z0-9_]*)$/);
  if (ident && known instanceof Map) {
    const info = known.get(ident[1]);
    if (info && info.type) return info.type;
  }
  return null;
}

// Return the doc comment block immediately above line `i` (lines starting
// with `//`, not the `///` block-comment marker), or "".
function collectDocAbove(lines, i) {
  const docs = [];
  for (let j = i - 1; j >= 0; j--) {
    const t = lines[j].trim();
    if (t.startsWith("//") && !t.startsWith("///")) {
      docs.unshift(t.replace(/^\/\/\s?/, ""));
    } else {
      break;
    }
  }
  return docs.join("\n");
}

function scanDocumentSymbols(document) {
  const variables = new Set();
  const functions = new Set();
  const libraries = new Set(["list", "str", "io", "num", "sys", "map", "json", "net", "proc", "ffi"]);
  const dynamicMembers = new Map();
  const funcInfo = new Map();     // name -> {name, params, returnType, line, doc}
  const varInfo = new Map();      // name -> {type, line}
  const shortModules = new Set(); // modules loaded via `resonate <name>`
  const text = document.getText();
  const lines = text.split(/\r?\n/);

  for (let i = 0; i < lines.length; i++) {
    const line = lines[i];

    const fnMatch = line.match(/^\s*func\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\)\s*(?:->\s*([A-Za-z_][A-Za-z0-9_]*))?/);
    if (fnMatch) {
      const fnName = fnMatch[1];
      functions.add(fnName);
      const params = parseParams(fnMatch[2]);
      for (const param of params) variables.add(param.name);
      funcInfo.set(fnName, {
        name: fnName,
        params,
        returnType: fnMatch[3] || null,
        line: i,
        doc: collectDocAbove(lines, i)
      });
      continue;
    }

    const letxMatch = line.match(/^\s*letx\s+([A-Za-z_][A-Za-z0-9_]*)\s*:(.*)$/);
    if (letxMatch) {
      const name = letxMatch[1];
      variables.add(name);
      const type = inferTypeFromExpr(letxMatch[2], varInfo);
      varInfo.set(name, { type, line: i });
      continue;
    }

    const assignMatch = line.match(/^\s*([A-Za-z_][A-Za-z0-9_]*)\s*=(?!=)\s*(.*)$/);
    if (assignMatch) {
      const name = assignMatch[1];
      variables.add(name);
      const type = inferTypeFromExpr(assignMatch[2], varInfo);
      const prev = varInfo.get(name);
      // Keep a known type; learn one from the first typed initialiser.
      if (!prev || (!prev.type && type)) varInfo.set(name, { type: type || (prev ? prev.type : null), line: prev ? prev.line : i });
    }

    const eachMatch = line.match(/\bcycle\s+each\s+([A-Za-z_][A-Za-z0-9_]*)(?:\s*,\s*([A-Za-z_][A-Za-z0-9_]*))?\s+in\b/);
    if (eachMatch) {
      variables.add(eachMatch[1]);
      varInfo.set(eachMatch[1], { type: "any", line: i });
      if (eachMatch[2]) {
        variables.add(eachMatch[2]);
        varInfo.set(eachMatch[2], { type: "int", line: i });
      }
    }

    const importAlias = line.match(/^\s*resonate\s+"[^"]+"\s+as\s+([A-Za-z_][A-Za-z0-9_]*)/);
    if (importAlias) libraries.add(importAlias[1]);

    const importPath = line.match(/^\s*resonate\s+"([^"]+)"/);
    if (importPath) {
      const lastPart = importPath[1].split("/").pop();
      const base = lastPart ? lastPart.replace(/\.bx$/i, "") : "";
      if (base) libraries.add(base);
      continue;
    }

    const selectiveImport = line.match(/^\s*resonate\s+([\w\s,]+)\s+from\s+"([^"]+)"/);
    if (selectiveImport) {
      const names = selectiveImport[1].split(",").map((s) => s.trim()).filter(Boolean);
      for (const n of names) functions.add(n);
      const lastPart = selectiveImport[2].split("/").pop();
      const base = lastPart ? lastPart.replace(/\.bx$/i, "") : "";
      if (base) libraries.add(base);
      continue;
    }

    // Short resonate: `resonate json` (bare stdlib module name).
    const shortImport = line.match(/^\s*resonate\s+([A-Za-z_][A-Za-z0-9_]*)\s*(?:\/\/.*)?$/);
    if (shortImport) {
      const mod = shortImport[1];
      shortModules.add(mod);
      libraries.add(mod);
      const exports = STDLIB_MODULES[mod];
      if (exports) for (const fnName of exports) functions.add(fnName);
      continue;
    }

    const memberCall = line.match(/\b([A-Za-z_][A-Za-z0-9_]*)\.([A-Za-z_][A-Za-z0-9_]*)\s*\(/);
    if (memberCall) {
      const lib = memberCall[1];
      const member = memberCall[2];
      if (!dynamicMembers.has(lib)) dynamicMembers.set(lib, new Set());
      dynamicMembers.get(lib).add(member);
      libraries.add(lib);
    }
  }

  return { variables, functions, libraries, dynamicMembers, funcInfo, varInfo, shortModules };
}

function getDotCompletionContext(document, position) {
  const linePrefix = document.lineAt(position.line).text.slice(0, position.character);
  const m = linePrefix.match(/([A-Za-z_][A-Za-z0-9_]*)\.[A-Za-z0-9_]*$/);
  if (!m) return null;
  return { lib: m[1] };
}

function getMembersForLibrary(lib, info) {
  const members = new Set(LIB_MEMBERS[lib] || []);
  const dynamic = info.dynamicMembers.get(lib);
  if (dynamic) {
    for (const m of dynamic) members.add(m);
  }
  return [...members];
}

function createCompletionProvider() {
  return {
    provideCompletionItems(document, position) {
      const info = scanDocumentSymbols(document);
      const dotContext = getDotCompletionContext(document, position);
      const items = [];

      if (dotContext) {
        const members = getMembersForLibrary(dotContext.lib, info);
        for (const name of members) {
          const item = new vscode.CompletionItem(name, vscode.CompletionItemKind.Method);
          item.detail = `${dotContext.lib} member`;
          items.push(item);
        }
        return items;
      }

      for (const kw of KEYWORDS) {
        const item = new vscode.CompletionItem(kw, vscode.CompletionItemKind.Keyword);
        item.detail = "BloomX keyword";
        items.push(item);
      }
      for (const t of TYPES) {
        const item = new vscode.CompletionItem(t, vscode.CompletionItemKind.TypeParameter);
        item.detail = "BloomX type";
        items.push(item);
      }
      for (const fn of BUILTINS) {
        const item = new vscode.CompletionItem(fn, vscode.CompletionItemKind.Function);
        item.detail = "BloomX builtin";
        items.push(item);
      }
      for (const fn of PRELOADED_LIST_HELPERS) {
        // `resonate list` already adds these to info.functions; skip those and
        // the two names that are also type keywords so labels stay unique.
        if (info.functions.has(fn) || TYPES.includes(fn)) continue;
        const item = new vscode.CompletionItem(fn, vscode.CompletionItemKind.Function);
        item.detail = "BloomX list helper (preloaded)";
        items.push(item);
      }
      for (const name of info.variables) {
        const item = new vscode.CompletionItem(name, vscode.CompletionItemKind.Variable);
        item.detail = "BloomX variable";
        items.push(item);
      }
      for (const fnName of info.functions) {
        const item = new vscode.CompletionItem(fnName, vscode.CompletionItemKind.Function);
        item.detail = "BloomX function";
        items.push(item);
      }
      for (const lib of info.libraries) {
        const item = new vscode.CompletionItem(lib, vscode.CompletionItemKind.Module);
        item.detail = "BloomX library/module";
        items.push(item);
      }
      // One entry per label, first wins: keywords and types come before
      // stdlib exports, so `resonate list` does not duplicate `map` / `any`
      // (and `func` is offered once, as a keyword).
      const seen = new Set();
      return items.filter((item) => {
        if (seen.has(item.label)) return false;
        seen.add(item.label);
        return true;
      });
    }
  };
}

/* ── Hover ───────────────────────────────────────────────────────────────── */

// Signature line shown for a user function, including parameter and return
// type annotations when present.
function formatFuncSignature(fi) {
  const params = fi.params.map((p) => {
    let s = p.name + (p.type ? ": " + p.type : "");
    if (p.hasDefault) s += " = ...";
    return s;
  }).join(", ");
  return `func ${fi.name}(${params})${fi.returnType ? " -> " + fi.returnType : ""}`;
}

function formatFuncHover(fi) {
  let md = "```bloomx\n" + formatFuncSignature(fi) + "\n```\n\nBloomX function declared in this file";
  if (fi.returnType) md += `, returns \`${fi.returnType}\``;
  md += ".";
  if (fi.doc) md += "\n\n" + fi.doc;
  return md;
}

// Closest function declared at or above `line` (best-effort enclosing scope).
function findEnclosingFunc(funcInfo, line) {
  let best = null;
  for (const fi of funcInfo.values()) {
    if (fi.line <= line && (!best || fi.line > best.line)) best = fi;
  }
  return best;
}

function findModuleExport(shortModules, word) {
  for (const mod of shortModules) {
    if ((STDLIB_MODULES[mod] || []).includes(word)) return mod;
  }
  return null;
}

function createHoverProvider() {
  return {
    provideHover(document, position) {
      const range = document.getWordRangeAtPosition(position, /[A-Za-z_][A-Za-z0-9_.]*/);
      if (!range) return null;
      const word = document.getText(range);
      const doc = HOVER_DOCS[word];
      const lineText = document.lineAt(position.line).text;
      const helperDoc = /^\s*\(/.test(lineText.slice(range.end.character)) ? PRELOADED_LIST_DOCS[word] : null;
      // A plain HOVER_DOCS hit (`int`, `map` as a type, `list.at`, ...) wins
      // unless the word is a preloaded helper being called and the doc is not
      // that helper's own.
      if (doc && !(helperDoc && doc !== helperDoc)) return new vscode.Hover(doc, range);

      const info = scanDocumentSymbols(document);

      const fi = info.funcInfo.get(word);
      if (fi) return new vscode.Hover(formatFuncHover(fi), range);
      if (helperDoc) return new vscode.Hover(helperDoc, range);

      const enclosing = findEnclosingFunc(info.funcInfo, position.line);
      if (enclosing) {
        const param = enclosing.params.find((p) => p.name === word);
        if (param) {
          return new vscode.Hover(
            `**${param.name}**: \`${param.type || "any"}\`\n\nParameter of \`${enclosing.name}\`` +
            (param.hasDefault ? `\n\nDefault: \`${param.defaultText}\`` : ""),
            range
          );
        }
      }

      const mod = findModuleExport(info.shortModules, word);
      if (mod) {
        return new vscode.Hover(
          `**${word}** — function from \`stdlib/${mod}.bx\` (loaded with \`resonate ${mod}\`)`,
          range
        );
      }

      const vi = info.varInfo.get(word);
      if (vi) {
        const type = vi.type || "any";
        return new vscode.Hover(
          `**${word}**: \`${type}\`\n\nBloomX variable (line ${vi.line + 1})`,
          range
        );
      }

      const line = document.lineAt(position.line).text;
      if (/\bcycle\s+each\b/.test(line) && /\bin\b/.test(line)) {
        return new vscode.Hover(HOVER_DOCS["cycle each"], range);
      }
      return null;
    }
  };
}

/* ── Diagnostics ─────────────────────────────────────────────────────────── */

function computeDiagnostics(document) {
  const maxDiagnostics = getConfig().get("maxDiagnostics", 100);
  const diagnostics = [];
  const text = document.getText();
  const lines = text.split(/\r?\n/);

  let openBrackets = 0;
  let blockCommentBalance = 0;

  for (let i = 0; i < lines.length && diagnostics.length < maxDiagnostics; i++) {
    const line = lines[i];

    for (const ch of line) {
      if (ch === "[") openBrackets++;
      if (ch === "]") openBrackets--;
    }

    const triple = line.match(/\/\/\//g);
    if (triple) blockCommentBalance += triple.length;

    if (line.includes(">") || line.includes("<")) {
      if (!line.includes("|>") && !line.includes("<|") &&
          !line.includes("->") && !line.includes("<~") &&
          !line.includes("</") && !line.includes("/>")) {
        diagnostics.push(
          new vscode.Diagnostic(
            new vscode.Range(i, 0, i, line.length),
            "BloomX uses `<|` and `|>` for comparisons (not raw `<` or `>`).",
            vscode.DiagnosticSeverity.Hint
          )
        );
      }
    }

    if (/\bcycle\s+each\b/.test(line) && !/\bin\b/.test(line)) {
      diagnostics.push(
        new vscode.Diagnostic(
          new vscode.Range(i, 0, i, line.length),
          "Expected `in` in `cycle each` loop. Example: `cycle each item in list: [ ... ]`",
          vscode.DiagnosticSeverity.Warning
        )
      );
    }

    const shortImport = line.match(/^\s*resonate\s+([A-Za-z_][A-Za-z0-9_]*)\s*(?:\/\/.*)?$/);
    if (shortImport && !Object.prototype.hasOwnProperty.call(STDLIB_MODULES, shortImport[1])) {
      diagnostics.push(
        new vscode.Diagnostic(
          new vscode.Range(i, 0, i, line.length),
          `\`resonate ${shortImport[1]}\` is not a bundled stdlib module (known: ${Object.keys(STDLIB_MODULES).join(", ")}). Quote a path to load a file: \`resonate "path.bx"\`.`,
          vscode.DiagnosticSeverity.Hint
        )
      );
    }
  }

  if (openBrackets !== 0 && diagnostics.length < maxDiagnostics) {
    const last = Math.max(0, lines.length - 1);
    diagnostics.push(
      new vscode.Diagnostic(
        new vscode.Range(last, 0, last, lines[last] ? lines[last].length : 0),
        "Unbalanced `[` / `]` block delimiters.",
        vscode.DiagnosticSeverity.Error
      )
    );
  }

  if (blockCommentBalance % 2 !== 0 && diagnostics.length < maxDiagnostics) {
    const last = Math.max(0, lines.length - 1);
    diagnostics.push(
      new vscode.Diagnostic(
        new vscode.Range(last, 0, last, lines[last] ? lines[last].length : 0),
        "Unbalanced `/// ... ///` block comment markers.",
        vscode.DiagnosticSeverity.Warning
      )
    );
  }

  return diagnostics;
}

module.exports = {
  activate,
  deactivate,
  // Exported for the Node test harness (test/extension.test.js).
  _internal: {
    scanDocumentSymbols,
    parseParams,
    inferTypeFromExpr,
    formatFuncSignature,
    formatFuncHover,
    createHoverProvider,
    createCompletionProvider,
    getMembersForLibrary,
    computeDiagnostics,
    STDLIB_MODULES,
    LIB_MEMBERS,
    KEYWORDS,
    BUILTINS,
    HOVER_DOCS,
    CALL_RETURN_TYPES,
    PRELOADED_LIST_HELPERS,
    PRELOADED_LIST_DOCS
  }
};
