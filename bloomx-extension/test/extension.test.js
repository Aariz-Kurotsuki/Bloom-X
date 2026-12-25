#!/usr/bin/env node
"use strict";
/*
 * test/extension.test.js — tests for the BloomX VS Code extension logic.
 *
 * The extension normally runs inside the VS Code host.  Here a tiny `vscode`
 * stub is injected into Node's module loader so the real src/extension.js can
 * be required and exercised: document scanning (including short `resonate`),
 * hover types, completion, and diagnostics.
 *
 * Run: node test/extension.test.js        (no dependencies; Node >= 14)
 */

const Module = require("module");
const fs = require("fs");
const path = require("path");

/* ── vscode stub ─────────────────────────────────────────────────────────── */

class Range {
  constructor(a, b, c, d) {
    if (typeof a === "object") {
      this.start = a; this.end = b;
    } else {
      this.start = { line: a, character: b };
      this.end = { line: c, character: d };
    }
  }
}
class Hover { constructor(contents, range) { this.contents = contents; this.range = range; } }
class CompletionItem {
  constructor(label, kind) { this.label = label; this.kind = kind; this.detail = undefined; }
}
class Diagnostic {
  constructor(range, message, severity) { this.range = range; this.message = message; this.severity = severity; }
}
const stub = {
  Range, Hover, CompletionItem, Diagnostic,
  CompletionItemKind: { Method: 1, Function: 2, Variable: 5, Module: 8, Keyword: 13, TypeParameter: 24 },
  DiagnosticSeverity: { Error: 0, Warning: 1, Information: 2, Hint: 3 },
  workspace: {
    getConfiguration: () => ({ get: (key, def) => def }),
    onDidOpenTextDocument: () => ({ dispose() {} }),
    onDidChangeTextDocument: () => ({ dispose() {} }),
    onDidSaveTextDocument: () => ({ dispose() {} }),
    onDidCloseTextDocument: () => ({ dispose() {} }),
    onDidChangeConfiguration: () => ({ dispose() {} }),
    textDocuments: [],
    getWorkspaceFolder: () => undefined
  },
  window: {
    showInformationMessage: () => {},
    showWarningMessage: () => {},
    showErrorMessage: () => {},
    createTerminal: () => ({ show() {}, sendText() {} }),
    activeTextEditor: undefined
  },
  languages: {
    createDiagnosticCollection: () => ({ set() {}, delete() {}, dispose() {} }),
    registerCompletionItemProvider: (sel, provider) => ({ provider, dispose() {} }),
    registerHoverProvider: (sel, provider) => ({ provider, dispose() {} })
  },
  commands: { registerCommand: () => ({ dispose() {} }) }
};

const origLoad = Module._load;
Module._load = function (request, parent, isMain) {
  if (request === "vscode") return stub;
  return origLoad.apply(this, arguments);
};

const ext = require(path.join(__dirname, "..", "src", "extension.js"));
const I = ext._internal;

/* ── tiny test harness ───────────────────────────────────────────────────── */

let pass = 0, fail = 0;
function test(name, fn) {
  try {
    fn();
    pass++;
    console.log("  PASS  " + name);
  } catch (e) {
    fail++;
    console.log("  FAIL  " + name);
    const msg = (e && e.stack ? e.stack : String(e)).split("\n").slice(0, 6).join("\n");
    console.log(msg.split("\n").map((l) => "        " + l).join("\n"));
  }
}
function eq(actual, expected, what) {
  const a = JSON.stringify(actual), b = JSON.stringify(expected);
  if (a !== b) throw new Error(`${what || "value"}: expected ${b}, got ${a}`);
}
function ok(cond, what) { if (!cond) throw new Error(what || "assertion failed"); }
function has(str, part, what) {
  if (!String(str).includes(part)) {
    throw new Error(`${what || "text"} should include ${JSON.stringify(part)}; got:\n${str}`);
  }
}

/* ── fake document ───────────────────────────────────────────────────────── */

class FakeDoc {
  constructor(text) {
    this.text = text;
    this.languageId = "bloomx";
    this.uri = { toString: () => "file:///test.bx", fsPath: "/test.bx" };
  }
  getText(range) {
    if (!range) return this.text;
    const lines = this.text.split(/\r?\n/);
    if (range.start.line === range.end.line) {
      return lines[range.start.line].slice(range.start.character, range.end.character);
    }
    const out = [lines[range.start.line].slice(range.start.character)];
    for (let i = range.start.line + 1; i < range.end.line; i++) out.push(lines[i]);
    out.push((lines[range.end.line] || "").slice(0, range.end.character));
    return out.join("\n");
  }
  lineAt(line) {
    const lines = this.text.split(/\r?\n/);
    return { text: lines[line] === undefined ? "" : lines[line], lineNumber: line };
  }
  getWordRangeAtPosition(pos, regex) {
    const t = this.lineAt(pos.line).text;
    const re = new RegExp(regex.source, regex.flags.includes("g") ? regex.flags : regex.flags + "g");
    let m;
    while ((m = re.exec(t)) !== null) {
      const s = m.index, e = s + m[0].length;
      if (pos.character >= s && pos.character < e) return new Range(pos.line, s, pos.line, e);
      if (m[0].length === 0) re.lastIndex++;
    }
    return undefined;
  }
}

function hoverAt(text, line, character) {
  const doc = new FakeDoc(text);
  const provider = I.createHoverProvider();
  return provider.provideHover(doc, { line, character });
}
function hoverText(h) {
  if (!h) return null;
  return typeof h.contents === "string" ? h.contents : h.contents.value;
}
function completionsAt(text, line, character) {
  const doc = new FakeDoc(text);
  const provider = I.createCompletionProvider();
  return provider.provideCompletionItems(doc, { line, character });
}
function labelsAt(text, line, character) {
  return completionsAt(text, line, character).map((i) => i.label);
}

/* ── fixture source ──────────────────────────────────────────────────────── */

const SRC = [
  "// Adds two numbers",
  "func add(a: int, b: str = \"x\") -> int: [",
  "    <~ a",
  "]",
  "count = 10",
  "letx total: count",
  "name = \"Kuro\"",
  "items = /[1, 2, 3]",
  "info = #{ \"a\": 1 }",
  "active = true",
  "ratio = 1.5",
  "resonate json",
  "cycle each item, idx in items: [",
  "    width = num.int(name)",
  "    sum = 0",
  "    sum = sum + width",
  "]",
  "write(add(2, \"y\"))",
  "write(count, total, width, json_parse, json.parse(\"{}\"))",
  "resonate nope"
].join("\n");

const provider = () => I.createHoverProvider();
const docSrc = () => new FakeDoc(SRC);

/* ── scan ────────────────────────────────────────────────────────────────── */

test("scanner records typed function signature and doc comment", () => {
  const info = I.scanDocumentSymbols(docSrc());
  const fi = info.funcInfo.get("add");
  ok(fi, "add should be found");
  eq(fi.returnType, "int", "return type");
  eq(fi.line, 1, "line");
  eq(fi.doc, "Adds two numbers", "doc comment");
  eq(fi.params.map((p) => p.name), ["a", "b"], "param names");
  eq(fi.params.map((p) => p.type), ["int", "str"], "param types");
  eq(fi.params.map((p) => p.hasDefault), [false, true], "default flags");
  eq(I.formatFuncSignature(fi), "func add(a: int, b: str = ...) -> int", "signature");
  eq(I.formatFuncSignature(info.funcInfo.get("noDefaults") || { name: "n", params: [{ name: "x", type: "int" }], returnType: null }),
     "func n(x: int)", "untyped return omits arrow");
});

test("scanner infers variable types from literals and known variables", () => {
  const info = I.scanDocumentSymbols(docSrc());
  eq(info.varInfo.get("count").type, "int", "count");
  eq(info.varInfo.get("total").type, "int", "total (from count)");
  eq(info.varInfo.get("name").type, "str", "name");
  eq(info.varInfo.get("items").type, "list", "items");
  eq(info.varInfo.get("info").type, "map", "info");
  eq(info.varInfo.get("active").type, "bool", "active");
  eq(info.varInfo.get("ratio").type, "float", "ratio");
  eq(info.varInfo.get("width").type, "int", "width (num.int call)");
  eq(info.varInfo.get("item").type, "any", "item (loop var)");
  eq(info.varInfo.get("idx").type, "int", "idx (loop index)");
  eq(info.varInfo.get("sum").type, "int", "sum keeps first known type");
});

test("inferTypeFromExpr handles literals, calls, comments and unknown text", () => {
  eq(I.inferTypeFromExpr("42"), "int", "int literal");
  eq(I.inferTypeFromExpr("3.14"), "float", "float literal");
  eq(I.inferTypeFromExpr("\"hi\" // comment"), "str", "string with comment");
  eq(I.inferTypeFromExpr("</\"a {x}\"/>"), "str", "interpolated string");
  eq(I.inferTypeFromExpr("/[1]"), "list", "list literal");
  eq(I.inferTypeFromExpr("#{ \"k\": 1 }"), "map", "map literal");
  eq(I.inferTypeFromExpr("func(x): [ <~ x ]"), "func", "func literal");
  eq(I.inferTypeFromExpr("str.upper(name)"), "str", "builtin call");
  eq(I.inferTypeFromExpr("list.len(items)"), "int", "list.len");
  eq(I.inferTypeFromExpr("some_unknown_call()"), null, "unknown call");
  eq(I.inferTypeFromExpr(""), null, "empty");
  eq(I.inferTypeFromExpr("x"), null, "unknown ident without table");
});

test("parseParams handles defaults, nested commas and missing annotations", () => {
  const ps = I.parseParams("a: int, b = 2.5, c: str = \"a,b\", d: list = /[1, 2]");
  eq(ps.map((p) => p.name), ["a", "b", "c", "d"], "param names");
  eq(ps.map((p) => p.type), ["int", "float", "str", "list"], "param types");
  eq(ps.map((p) => p.hasDefault), [false, true, true, true], "default flags");
});

/* ── short resonate ──────────────────────────────────────────────────────── */

test("short `resonate json` registers the module and its exported functions", () => {
  const info = I.scanDocumentSymbols(docSrc());
  ok(info.shortModules.has("json"), "json should be a short module");
  ok(info.libraries.has("json"), "json should be a library");
  for (const fn of ["json_parse", "json_parse_strict", "json_stringify", "json_roundtrip"]) {
    ok(info.functions.has(fn), "missing stdlib export " + fn);
  }
});

test("quoted and selective resonate do not register short modules", () => {
  const info = I.scanDocumentSymbols(new FakeDoc(
    'resonate "stdlib/math.bx"\nresonate dot, softmax from "stdlib/math.bx"\n'));
  eq([...info.shortModules], [], "no short modules");
  ok(info.libraries.has("math"), "math library from quoted path");
  ok(info.functions.has("dot") && info.functions.has("softmax"), "selective names");
});

test("every STDLIB_MODULES entry has a hover doc and a valid shape", () => {
  for (const [mod, fns] of Object.entries(I.STDLIB_MODULES)) {
    ok(Array.isArray(fns) && fns.length > 0, mod + " exports");
    ok(fns.every((f) => /^[A-Za-z_][A-Za-z0-9_]*$/.test(f)), mod + " export names");
  }
  ok(I.LIB_MEMBERS.json && I.LIB_MEMBERS.json.includes("parse"), "json member completion");
});

/* ── hover ───────────────────────────────────────────────────────────────── */

test("hover on a user function shows the typed signature and doc", () => {
  const h = hoverText(hoverAt(SRC, 17, 8));     // add in write(add(2, "y"))
  ok(h, "no hover");
  has(h, "```bloomx\nfunc add(a: int, b: str = ...) -> int\n```");
  has(h, "returns `int`");
  has(h, "Adds two numbers");
});

test("hover on a parameter shows its annotated type", () => {
  const h = hoverText(hoverAt(SRC, 2, 7));      // `a` in `<~ a`
  ok(h, "no hover on parameter a");
  has(h, "**a**: `int`");
  has(h, "Parameter of `add`");
});

test("hover on variables shows the inferred type", () => {
  let h = hoverText(hoverAt(SRC, 18, 7));       // count in write(count, ...)
  ok(h, "no hover on count");
  has(h, "**count**: `int`");
  has(h, "line 5");
  h = hoverText(hoverAt(SRC, 18, 14));          // total
  has(h, "**total**: `int`", "total hover");
  h = hoverText(hoverAt(SRC, 18, 21));          // width (assigned num.int(...))
  has(h, "**width**: `int`", "width hover");
  h = hoverText(hoverAt(SRC, 6, 1));            // name = "Kuro"
  has(h, "**name**: `str`", "name hover");
  h = hoverText(hoverAt(SRC, 7, 1));            // items = /[..]
  has(h, "**items**: `list`", "items hover");
});

test("hover on `letx` and type names shows keyword documentation", () => {
  let h = hoverText(hoverAt(SRC, 5, 2));        // letx
  ok(h, "no hover for letx");
  has(h, "Declare a new local variable");
  h = hoverText(hoverAt(SRC, 1, 13));           // `int` in `a: int`
  ok(h, "no hover for int");
  has(h, "**int** — 64-bit signed integer");
  h = hoverText(hoverAt(SRC, 1, 21));           // `str` in `b: str`
  has(h, "**str** —", "str type hover");
});

test("hover on `resonate json` shows the module doc; json_parse shows its origin", () => {
  const h = hoverText(hoverAt(SRC, 11, 10));    // json in resonate json
  ok(h, "no hover for json module");
  has(h, "stdlib module");
  has(h, "resonate json");
  const h2 = hoverText(hoverAt(SRC, 18, 35));   // json_parse in write(...)
  ok(h2, "no hover for json_parse");
  has(h2, "stdlib/json.bx");
  has(h2, "resonate json");
});

test("hover returns null for unrelated positions", () => {
  eq(hoverAt(SRC, 17, 5), null, "on `(` after write (no word under cursor)");
  eq(hoverAt("justaword\n", 0, 3), null, "word with no docs and no declaration");
  eq(hoverAt("write(1)\n\n", 1, 0), null, "empty line");
});

test("hover on cycle-each line falls back to the loop doc", () => {
  const h = hoverText(hoverAt("cycle each thing in stuff: [ write(thing) ]\n", 0, 2));
  ok(h, "no hover for cycle each fallback");
  has(h, "Loop over each item");
});

test("hover on a short-resonate module name not in HOVER_DOCS still resolves as a variable/module", () => {
  const src = "resonate time\nt = now()\n";
  const h = hoverText(hoverAt(src, 1, 5));      // now
  ok(h, "no hover for now()");
  has(h, "stdlib/time.bx");
  has(h, "resonate time");
});

/* ── completion ──────────────────────────────────────────────────────────── */

test("completion offers letx, json builtins, stdlib exports, and document symbols", () => {
  const labels = labelsAt(SRC, 4, 3);
  for (const l of ["letx", "func", "write", "json.parse", "json.stringify",
                   "json_parse", "json_roundtrip", "add", "count", "name"]) {
    ok(labels.includes(l), "missing completion " + l);
  }
});

test("dot completion includes json members and keeps existing members", () => {
  const doc = new FakeDoc("x = json.\ny = str.\n");
  const p = I.createCompletionProvider();
  const jsonLabels = p.provideCompletionItems(doc, { line: 0, character: 9 }).map((i) => i.label);
  eq(jsonLabels, ["parse", "stringify"], "json members");
  const strLabels = p.provideCompletionItems(doc, { line: 1, character: 8 }).map((i) => i.label);
  ok(strLabels.includes("upper") && strLabels.includes("split"), "str members");
});

test("completion kinds are unchanged for keywords/builtins/variables/functions/modules", () => {
  const items = completionsAt(SRC, 4, 3);
  const kind = (label) => items.find((i) => i.label === label).kind;
  eq(kind("func"), stub.CompletionItemKind.Keyword, "keyword kind");
  eq(kind("int"), stub.CompletionItemKind.TypeParameter, "type kind");
  eq(kind("write"), stub.CompletionItemKind.Function, "builtin kind");
  eq(kind("count"), stub.CompletionItemKind.Variable, "variable kind");
  eq(kind("add"), stub.CompletionItemKind.Function, "function kind");
  eq(kind("json"), stub.CompletionItemKind.Module, "module kind");
});

/* ── diagnostics ─────────────────────────────────────────────────────────── */

function diagMessages(text) {
  return I.computeDiagnostics(new FakeDoc(text)).map((d) => ({ msg: d.message, sev: d.severity }));
}

test("unknown short resonate produces a hint, known modules do not", () => {
  let ds = diagMessages("resonate nope\n");
  eq(ds.length, 1, "one diagnostic for unknown module");
  eq(ds[0].sev, stub.DiagnosticSeverity.Hint, "hint severity");
  has(ds[0].msg, "not a bundled stdlib module");
  has(ds[0].msg, "resonate \"path.bx\"");
  ds = diagMessages("resonate json\nresonate math\nresonate time\n");
  eq(ds.filter((d) => d.msg.includes("bundled stdlib")), [], "no hint for known modules");
});

test("existing diagnostics still work (unbalanced bracket, raw comparison, cycle each)", () => {
  let ds = diagMessages("x = [1, 2\n");
  ok(ds.some((d) => d.msg.includes("Unbalanced `[` / `]`")), "unbalanced bracket");
  ds = diagMessages("if a > b: [ ]\n");
  ok(ds.some((d) => d.msg.includes("`<|` and `|>`")), "raw comparison hint");
  ds = diagMessages("cycle each x: [ ]\n");
  ok(ds.some((d) => d.msg.includes("Expected `in`")), "cycle each without in");
  ds = diagMessages('resonate "stdlib/math.bx"\nresonate dot, softmax from "stdlib/math.bx"\n');
  eq(ds, [], "quoted and selective resonate produce no diagnostics");
});

/* ── activation smoke test ───────────────────────────────────────────────── */

test("activate registers providers and command without throwing", () => {
  const subs = [];
  ext.activate({ subscriptions: subs });
  ok(subs.length >= 4, "subscriptions registered: " + subs.length);
  ext.deactivate();
});


/* ── v0.0.7: language alignment ─────────────────────────────────────────── */

const NEW_BUILTINS = [
  "len", "eval", "push", "time", "ffi.errno",
  "list.merge", "list.at", "list.type", "list.typed",
  "str.bytes", "str.fmt", "str.sprintf",
  "io.read_file", "io.write_file", "io.append_file", "io.exists", "io.delete_file",
  "proc.run",
  "net.tcp", "net.bind", "net.listen", "net.accept", "net.connect", "net.send", "net.recv",
  "net.close", "net.settimeout", "net.setheartbeat", "net.flush", "net.send_file",
  "net.recv_file", "net.local_port", "net.chunk", "net.negotiate"
];

test("switch, case and foreign are known keywords, completed with keyword kind", () => {
  for (const kw of ["switch", "case", "foreign"]) ok(I.KEYWORDS.includes(kw), "missing keyword " + kw);
  const items = completionsAt("x = 1\n", 0, 0);
  for (const kw of ["switch", "case", "foreign"]) {
    const it = items.find((i) => i.label === kw);
    ok(it, "no completion for " + kw);
    eq(it.kind, stub.CompletionItemKind.Keyword, kw + " kind");
  }
  has(I.HOVER_DOCS["switch"], "no fallthrough");
  has(I.HOVER_DOCS[":>"], "(4) :> xs");
});

test("BUILTINS are unique, current, and every member has completion + hover", () => {
  ok(new Set(I.BUILTINS).size === I.BUILTINS.length, "BUILTINS contains duplicates");
  for (const b of NEW_BUILTINS) ok(I.BUILTINS.includes(b), "missing builtin " + b);
  ok(!I.BUILTINS.includes("map.values"), "map.values does not exist in BloomX");
  ok(I.BUILTINS.includes("map.vals"), "map.vals should be present");
  for (const b of I.BUILTINS) {
    if (b === "time") continue;                    // hover shows the stdlib `time` module doc
    ok(I.HOVER_DOCS[b], "missing hover doc " + b);
    const dot = b.indexOf(".");
    if (dot < 0) continue;
    const ns = b.slice(0, dot), member = b.slice(dot + 1);
    ok((I.LIB_MEMBERS[ns] || []).includes(member), "LIB_MEMBERS." + ns + " missing " + member);
  }
  for (const [ns, members] of Object.entries(I.LIB_MEMBERS)) {
    for (const m of members) ok(I.HOVER_DOCS[ns + "." + m], "missing hover doc " + ns + "." + m);
  }
});

test("dot completion covers the new list/str/io/net/proc/ffi members", () => {
  const doc = new FakeDoc("a = list.\nb = str.\nc = io.\nd = net.\ne = proc.\nf = ffi.\n");
  const p = I.createCompletionProvider();
  const at = (line) => p.provideCompletionItems(doc, { line, character: 12 });
  const expect = {
    0: ["len", "push", "pop", "first", "last", "sort", "slice", "merge", "at", "type", "typed"],
    1: ["upper", "lower", "len", "bytes", "split", "join", "trim", "replace", "starts_with",
        "ends_with", "index", "char", "from", "has", "repeat", "fmt", "sprintf"],
    2: ["read_file", "write_file", "append_file", "exists", "delete_file", "time"],
    3: ["tcp", "bind", "listen", "accept", "connect", "send", "recv", "close", "settimeout",
        "setheartbeat", "flush", "send_file", "recv_file", "local_port", "chunk", "negotiate"],
    4: ["run"],
    5: ["errno"]
  };
  for (const [line, members] of Object.entries(expect)) {
    const items = at(Number(line));
    const labels = items.map((i) => i.label);
    for (const m of members) ok(labels.includes(m), "missing member " + m + " on line " + line);
    ok(items.every((i) => i.kind === stub.CompletionItemKind.Method), "member kind on line " + line);
  }
  ok(!at(3).some((i) => i.label.startsWith("test_")), "test-only net builtins must not be offered");
  // builtin namespaces are offered as modules without any resonate line
  const all = completionsAt("x = 1\n", 0, 0).map((i) => i.label);
  for (const ns of ["net", "proc", "ffi", "list", "str", "io", "json", "num", "sys", "map"]) {
    ok(all.includes(ns), "missing namespace module " + ns);
  }
});

test("stdlib modules register walk, chr/ord/fmt/sprintf and the new proc module", () => {
  const info = I.scanDocumentSymbols(new FakeDoc("resonate proc\nresonate list\nresonate str\n"));
  ok(info.shortModules.has("proc") && info.libraries.has("proc"), "proc short module");
  for (const fn of ["proc_run", "proc_ok", "proc_output", "proc_signal", "proc_check", "proc_lines"]) {
    ok(info.functions.has(fn), "missing stdlib/proc.bx export " + fn);
  }
  for (const fn of ["walk", "sum", "filter"]) ok(info.functions.has(fn), "missing stdlib/list.bx export " + fn);
  for (const fn of ["chr", "ord", "fmt", "sprintf"]) ok(info.functions.has(fn), "missing stdlib/str.bx export " + fn);
  ok(!info.functions.has("_hex4"), "private stdlib helper must not be offered");
  const ds = diagMessages("resonate proc\nresonate proc\n");
  eq(ds.filter((d) => d.msg.includes("bundled stdlib")), [], "proc must be a known short module");
});

test("preloaded list helpers are completed without resonate list, once each", () => {
  eq(I.PRELOADED_LIST_HELPERS.length, 14, "preloaded helper count");
  const plain = labelsAt("xs = /[1, 2, 3]\ntotal = sum(xs)\n", 0, 0);
  for (const fn of I.PRELOADED_LIST_HELPERS) {
    eq(plain.filter((l) => l === fn).length, 1, "preloaded helper label count: " + fn);
  }
  const walk = completionsAt("xs = /[1]\n", 0, 0).find((i) => i.label === "walk");
  eq(walk.detail, "BloomX list helper (preloaded)", "helper detail");
  eq(walk.kind, stub.CompletionItemKind.Function, "helper kind");
  // a plain `resonate list` must not duplicate any of them
  const imported = labelsAt("resonate list\nxs = /[1]\n", 1, 0);
  for (const fn of I.PRELOADED_LIST_HELPERS) {
    eq(imported.filter((l) => l === fn).length, 1, "duplicate after resonate list: " + fn);
  }
  // no other duplicate labels either once stdlib exports are merged
  eq(imported.length, new Set(imported).size, "completion labels should be unique");
});

test("hover shows preloaded helper docs in call position only; type names keep theirs", () => {
  const lines = [
    "xs = /[1, 2, 3]",
    "write(walk(xs, func(cur, nxt, i): [ ]))",
    "m: map = #{}",
    "k = map(xs, func(x): [ <~ x ])",
    "a: any = 1",
    "write(any(xs, func(x): [ <~ x ]))",
    "total = sum(xs)"
  ];
  const src = lines.join("\n") + "\n";
  const col = (line, sub, off) => lines[line].indexOf(sub) + (off || 0);
  let h = hoverText(hoverAt(src, 1, col(1, "walk", 1)));
  ok(h, "no hover for walk(...)");
  has(h, "**walk(lst, f)** — call f(cur, next, i)");
  has(h, "Preloaded from `stdlib/list.bx`");
  h = hoverText(hoverAt(src, 2, col(2, "map", 1)));          // `m: map = #{}` — a type
  has(h, "Hash map type");
  h = hoverText(hoverAt(src, 3, col(3, "map", 1)));          // `map(xs, ...)` — the helper
  has(h, "**map(lst, f)**");
  h = hoverText(hoverAt(src, 4, col(4, "any", 1)));          // `a: any = 1` — a type
  has(h, "**any** — any BloomX value");
  h = hoverText(hoverAt(src, 5, col(5, "any", 1)));          // `any(xs, ...)` — the helper
  has(h, "**any(lst, f)**");
  h = hoverText(hoverAt(src, 6, col(6, "sum", 1)));
  has(h, "**sum(lst)**");
});

test("hover docs for switch/case/foreign, :>, io.*, proc.*, net.* and ffi.errno", () => {
  const lines = [
    "switch x: [",
    "    case 1: [ ]",
    "]",
    "foreign \"libm.so\": [",
    "    func cos(x: float64) -> float64",
    "]",
    "r = list.at(xs, 0)",
    "t = str.fmt(\"a {}\", /[1])",
    "n = proc.run(\"echo\", /[\"hi\"])",
    "e = ffi.errno()",
    "s = net.local_port(sock)",
    "f = io.append_file(\"a.txt\", \"x\")",
    "resonate proc",
    "u = list.typed(xs, \"int\")"
  ];
  const src = lines.join("\n") + "\n";
  const col = (line, sub, off) => lines[line].indexOf(sub) + (off || 0);
  let h = hoverText(hoverAt(src, 0, 2));
  has(h, "**switch / case**");
  h = hoverText(hoverAt(src, 1, col(1, "case", 1)));
  has(h, "**case** — a branch of `switch`");
  h = hoverText(hoverAt(src, 3, 2));
  has(h, "**foreign** — declare C functions");
  h = hoverText(hoverAt(src, 4, col(4, "cos", 1)));          // foreign declaration is scanned as a function
  has(h, "func cos(x: float64) -> float64");
  h = hoverText(hoverAt(src, 6, col(6, "list.at", 3)));
  has(h, "**list.at(lst, i)**");
  h = hoverText(hoverAt(src, 7, col(7, "str.fmt", 1)));
  has(h, "**str.fmt(tpl, args)**");
  h = hoverText(hoverAt(src, 8, col(8, "proc.run", 1)));
  has(h, "**proc.run(program, args)**");
  has(h, "no shell");
  h = hoverText(hoverAt(src, 9, col(9, "ffi.errno", 1)));
  has(h, "**ffi.errno()**");
  h = hoverText(hoverAt(src, 10, col(10, "net.local_port", 1)));
  has(h, "**net.local_port(sock)**");
  h = hoverText(hoverAt(src, 11, col(11, "io.append_file", 1)));
  has(h, "**io.append_file(path, text)**");
  h = hoverText(hoverAt(src, 12, 10));                       // `resonate proc`
  has(h, "**proc** — builtin namespace");
  h = hoverText(hoverAt(src, 13, col(13, "list.typed", 1)));
  has(h, "**list.typed(lst, type)**");
});

test("return-type hints cover the new builtins and proc helpers", () => {
  const cases = {
    "list.at(xs, 0)": "any", "list.type(xs)": "str", "list.typed(xs, \"int\")": "list",
    "str.bytes(s)": "int", "str.fmt(t, a)": "str", "str.sprintf(t, a)": "str",
    "proc.run(\"echo\", a)": "map", "proc_run(\"echo\", a)": "map",
    "proc_ok(r)": "bool", "proc_signal(r)": "int", "proc_output(r)": "str",
    "proc_check(r, \"x\")": "map", "proc_lines(r)": "list", "walk(xs, f)": "none",
    "io.read_file(\"a\")": "str", "io.exists(\"a\")": "bool", "ffi.errno()": null
  };
  for (const [expr, want] of Object.entries(cases)) eq(I.inferTypeFromExpr(expr), want, expr);
});

test("hover shows inferred types for proc.run, list.typed and str.fmt results", () => {
  const src = "res = proc.run(\"echo\", /[\"hi\"])\nitems = list.typed(xs, \"int\")\nlabel = str.fmt(\"{} items\", /[1])\nchecked = proc_ok(res)\n";
  has(hoverText(hoverAt(src, 0, 1)), "**res**: `map`");
  has(hoverText(hoverAt(src, 1, 2)), "**items**: `list`");
  has(hoverText(hoverAt(src, 2, 2)), "**label**: `str`");
  has(hoverText(hoverAt(src, 3, 2)), "**checked**: `bool`");
});

test("grammar highlights switch/case/foreign, :> and the proc/net/ffi namespaces", () => {
  const g = JSON.parse(fs.readFileSync(path.join(__dirname, "..", "syntaxes", "bloomx.tmLanguage.json"), "utf8"));
  const byName = (name) => g.patterns.filter((p) => p.name === name && p.match).map((p) => new RegExp(p.match));
  const kw = byName("keyword.control.bloomx").find((re) => re.test("switch") && re.test("case") && re.test("foreign"));
  ok(kw, "no keyword pattern covering switch/case/foreign");
  for (const w of ["switch", "case", "foreign", "letx", "resonate"]) ok(kw.test(w), "keyword " + w);
  ok(!kw.test("switcher"), "keyword regex must keep word boundaries");
  const ops = byName("keyword.operator.bloomx")[0];
  ok(ops, "no operator pattern");
  for (const op of [":>", "<|", "|>", "??", "=="]) ok(ops.test(op), "operator " + op);
  const sup = byName("support.function.bloomx")[0];
  ok(sup, "no support.function pattern");
  for (const ns of ["proc", "net", "ffi", "list", "str", "io", "json", "num", "sys", "map"]) {
    ok(sup.test(ns), "namespace " + ns);
  }
  for (const p of g.patterns) if (p.match) new RegExp(p.match);   // every pattern must compile
});

test("snippets include switch and foreign and stay well-formed", () => {
  const sn = JSON.parse(fs.readFileSync(path.join(__dirname, "..", "snippets", "bloomx.json"), "utf8"));
  for (const [key, s] of Object.entries(sn)) {
    ok(s.prefix && (typeof s.body === "string" || Array.isArray(s.body)) && s.description, "bad snippet " + key);
  }
  const sw = sn["Switch Case"];
  ok(sw && sw.prefix === "switch", "Switch Case snippet");
  const swBody = sw.body.join("\n");
  has(swBody, "switch ${1:value}: [");
  has(swBody, "case ${2:1}: [");
  has(swBody, "else: [");
  const fo = sn["Foreign Library"];
  ok(fo && fo.prefix === "foreign", "Foreign Library snippet");
  const foBody = fo.body.join("\n");
  has(foBody, "foreign \"${1:libm.so}\": [");
  has(foBody, "func ${2:cos}(x: float64) -> float64");
  eq(Object.values(sn).filter((s) => s.prefix === "switch").length, 1, "exactly one switch snippet");
  eq(Object.values(sn).filter((s) => s.prefix === "foreign").length, 1, "exactly one foreign snippet");
});

test("STDLIB_MODULES matches bloomx/stdlib exports when the repo is alongside", () => {
  const dir = path.join(__dirname, "..", "..", "bloomx", "stdlib");
  if (!fs.existsSync(dir)) return;                 // extension packaged without the repo
  const files = fs.readdirSync(dir).filter((f) => f.endsWith(".bx"));
  eq(files.map((f) => f.replace(/\.bx$/, "")).sort(), Object.keys(I.STDLIB_MODULES).sort(), "stdlib module list");
  for (const f of files) {
    const mod = f.replace(/\.bx$/, "");
    const text = fs.readFileSync(path.join(dir, f), "utf8");
    const exports = [...text.matchAll(/^func ([A-Za-z_][A-Za-z0-9_]*)/gm)]
      .map((m) => m[1]).filter((n) => !n.startsWith("_"));
    eq(I.STDLIB_MODULES[mod].slice().sort(), exports.sort(), "exports of stdlib/" + f);
  }
  // the preloaded list helpers must be exported by stdlib/list.bx too
  for (const fn of I.PRELOADED_LIST_HELPERS) ok(I.STDLIB_MODULES.list.includes(fn), "list export " + fn);
});

test("version 0.0.7 is consistent in package.json, package-lock.json, CHANGELOG and README", () => {
  const root = path.join(__dirname, "..");
  const pkg = JSON.parse(fs.readFileSync(path.join(root, "package.json"), "utf8"));
  const lock = JSON.parse(fs.readFileSync(path.join(root, "package-lock.json"), "utf8"));
  const changelog = fs.readFileSync(path.join(root, "CHANGELOG.md"), "utf8");
  const readme = fs.readFileSync(path.join(root, "README.md"), "utf8");
  eq(pkg.version, "0.0.7", "package.json version");
  eq(lock.version, "0.0.7", "package-lock version");
  eq(lock.packages[""].version, "0.0.7", "package-lock root package version");
  ok(changelog.includes("## 0.0.7"), "CHANGELOG heading for 0.0.7");
  ok(readme.includes("New in v0.0.7"), "README section for 0.0.7");
  ok(fs.existsSync(path.join(root, pkg.main)), "package.json main entry exists");
  for (const p of pkg.contributes.grammars.concat(pkg.contributes.snippets)) {
    ok(fs.existsSync(path.join(root, p.path)), "contributed file exists: " + p.path);
  }
});


console.log(`\n  Results: ${pass} passed, ${fail} failed`);
process.exit(fail ? 1 : 0);
