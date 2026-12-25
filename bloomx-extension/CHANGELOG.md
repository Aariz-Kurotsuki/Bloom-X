# Changelog

All notable changes to this project will be documented in this file.

## 0.0.1

- Initial BloomX extension release for VS Code/VSCodium.
- Added `.bx` language registration and grammar wiring.
- Added improved syntax highlighting for BloomX keywords, operators, literals, comments, strings, and functions.
- Added language configuration for comments, bracket pairs, auto-closing, and indentation/folding behavior.
- Added practical starter snippets for functions, conditionals, loops, IO, return, and exit.

## 0.0.2

- Added advanced runtime extension (`src/extension.js`).
- Added configurable auto-completion for BloomX keywords, types, and common builtins.
- Added hover documentation for core BloomX constructs (`func`, `in`, `resonate`, `<~`, `</>`).
- Added lightweight diagnostics for common mistakes (unbalanced blocks/comments and loop syntax hints).
- Added user settings under `bloomx.*` to enable/disable advanced features and control diagnostic limits.
- Added `BloomX: Run Current File` command with editor title Run button for `.bx` files.
- Added run settings: `bloomx.executablePath` and `bloomx.saveBeforeRun`.

## 0.0.4

- Stage 14 parity: updated completion/hover support for `map`, `sys`, `??`, `probe *`, and map literal `#{}`.
- Stage 14 parity: grammar updates for `sys`/`map` function namespaces, `??` operator highlighting, map literal `#` token, and nested interpolation `{...}` inside `</"..."/>`.
- Stage 14 parity: fixed comparison diagnostic false positives for `</` and `/>`.
- Stage 15 parity: updated namespace member completions for `list.sort`, `str.repeat`, `map.merge`, and AI math members (`num.log`, `num.exp`, `num.sigmoid`, `num.tanh`, `num.relu`).
- Stage 16 support: added `from` keyword and selective resonate symbol scanning for `resonate fn1, fn2 from "path.bx"`.
- Snippets: fixed `cycle while` snippet and added `eachkv`, `map`, `probes`, `rmath`, `rtime`, `rlist`, `rfrom`, `lsort`, and nullish assignment snippets.

## 0.0.6

- Hover types: hovering a user function shows its typed signature (parameter
  types, defaults, return type) plus the `//` doc comment directly above it;
  hovering a parameter shows its annotated type; hovering a variable shows an
  inferred type (from literals such as `10`, `1.5`, `"text"`, `/[..]`, `#{..}`,
  `true`, `func ...`, obvious builtin calls like `num.int(...)`, or the type of
  the variable it was assigned from); hovering a type name (`int`, `str`, ...)
  shows its documentation.
- Hover docs for `letx`, `none`, the stdlib module names, and short-resonate
  exported functions (e.g. `json_parse` shows it comes from `stdlib/json.bx`).
- Short resonate: `resonate json` (and `math`, `list`, `str`, `io`, `net`, `os`,
  `time`) is recognised by the scanner — its exported functions are added to
  completion and hover, and the module name is offered as a module.
- Diagnostic hint for a short `resonate <name>` that is not a bundled stdlib
  module.
- Completion: added `letx` to keywords, `json.parse` / `json.stringify` to
  builtins, and `json` to member completion (`json.` → `parse`, `stringify`).
- Grammar: `letx` highlighted as a keyword, `str`/`json` as support functions,
  and the module name in `resonate <name>` highlighted as a support function.
- Snippet `rjson` for `resonate json`.
- Tests: `test/extension.test.js` (`npm test`) runs 21 checks against a `vscode`
  stub — scanning, type inference, hover, completion, diagnostics.


## 0.0.7

- Aligned completion, hover and grammar with the current language.
- Keywords: `switch`, `case` and `foreign` added to completion, hover and the
  grammar; the grammar also highlights the `:>` push operator.
- Builtins: completion list rebuilt from the VM builtin table and de-duplicated;
  added `len`, `eval`, `push`, `time`, `ffi.errno`, the literal helpers
  (`sqrt`, `pow`, `abs`, `floor`, `ceil`, `read_file`, `write_file`),
  `list.at` / `list.type` / `list.typed`, `str.bytes` / `str.fmt` /
  `str.sprintf`, `io.read_file` / `io.write_file` / `io.append_file` /
  `io.delete_file`, `proc.run` and the `net.*` socket builtins (`net.tcp`,
  `net.bind`, `net.listen`, `net.accept`, `net.connect`, `net.send`,
  `net.recv`, `net.close`, `net.settimeout`, `net.setheartbeat`, `net.flush`,
  `net.send_file`, `net.recv_file`, `net.local_port`, `net.chunk`,
  `net.negotiate`). Removed the non-existent `map.values`.
- Dot completion: new members for `list`, `str`, `io`, `net`, `proc` and `ffi`;
  the `proc`, `net` and `ffi` namespaces are offered as modules.
- Preloaded list helpers (`sum`, `reverse`, `range`, `has_deep`, `map`,
  `filter`, `reduce`, `walk`, `any`, `all`, `min_val`, `max_val`, `zip`,
  `flatten`): offered in completion without `resonate list`, and hovering a
  call such as `walk(xs, f)` shows the helper's doc (type names keep theirs).
- Stdlib: `resonate list` also registers `walk`; `resonate str` registers
  `chr`, `ord`, `fmt`, `sprintf`; new short module `resonate proc` (`proc_run`,
  `proc_ok`, `proc_output`, `proc_signal`, `proc_check`, `proc_lines`) with no
  unknown-module hint.
- Hover docs for `switch` / `case` / `foreign`, `:>`, the `proc` and `ffi`
  namespaces, `proc.run`, `ffi.errno`, `io.*`, the new `list.*` / `str.*`
  members and every `net.*` member.
- Hover coverage completed: the remaining builtin docs from `bloomx/src/lsp.c`
  (`k_builtin_docs`) are now part of the hover table — every namespaced member
  offered by dot completion has hover text, plus the top-level builtins `write`,
  `read`, `len`, `type`, `push`, `eval`, `help`, `exit` — and the bare literal
  builtins (`sqrt`, `pow`, `abs`, `floor`, `ceil`, `read_file`, `write_file`)
  get short docs pointing at their `num.*` / `io.*` names.
- Completion labels are de-duplicated (first wins), so `func` is offered once
  and `resonate list` no longer adds second `map` / `any` entries next to the
  type keywords.
- Return-type hints for hover inference: `list.at`, `list.type`, `list.typed`,
  `walk`, `str.bytes`, `str.fmt`, `str.sprintf`, `proc.run` and the `proc_*`
  stdlib helpers.
- Snippets: `switch` (Switch Case) and `foreign` (Foreign Library).
- Tests: 21 -> 34 checks; added coverage for the new keywords, builtins
  (unique labels), dot completion, stdlib modules, preloaded helpers, hover
  docs and return types, grammar and snippet JSON, and version consistency
  between `package.json`, `package-lock.json` and this changelog.
