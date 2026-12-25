# BloomX Language Support

BloomX language support for VS Code and VSCodium.

## Features

- Syntax highlighting for `.bx` files
- Language configuration (comments, brackets, auto-close, indentation/folding markers)
- Snippets for common BloomX constructs:
  - `func`, `funcr`
  - `if`, `ifel`
  - `cycle`, `while`, `each`
  - `resonate`, `probe`, `pulse`, `ret`, `exit`
  - `assert`, `swap`, `throttle`, `slice`, `args` (Stage 16)
- Advanced editor support:
  - keyword + builtin auto-completion
  - auto-suggestions for assigned variables and user-defined functions
  - `libName.funcName` member suggestions (for `list`, `str`, `io`, `num`, `sys`, `map`, `json`, `net`, `proc`, `ffi`, and discovered module aliases)
  - short `resonate` support: `resonate json`, `resonate math`, ... register the module and its functions for completion and hover
  - hover documentation for core BloomX syntax, builtins and type names
  - type-aware hover: user functions show their typed signature (and doc comment above them), parameters show their annotated type, and variables show an inferred type (`int`, `float`, `str`, `bool`, `list`, `map`, `func`, `any`)
  - lightweight diagnostics for common mistakes (including a hint for an unknown short `resonate` module)
  - Run button in editor title bar for `.bx` files

## Settings

Configure in VS Code/VSCodium settings:

- `bloomx.enableCompletions` (default: `true`)
- `bloomx.enableHover` (default: `true`) — keyword/builtin docs plus type-aware hover for functions, parameters and variables
- `bloomx.enableDiagnostics` (default: `true`)
- `bloomx.maxDiagnostics` (default: `100`)
- `bloomx.executablePath` (default: `"bloomx"`)
- `bloomx.saveBeforeRun` (default: `true`)

## Short resonate

The bundled stdlib modules can be loaded by bare name:

```bloomx
resonate json
doc = json_parse("{\"a\": 1}")
write(json_stringify(doc))
```

After such a line the extension offers the module's exported functions
(`json_parse`, `json_parse_strict`, `json_stringify`, `json_roundtrip` for
`json`) in completion, and hovering one of them shows where it comes from.
Known short modules: `json`, `math`, `list`, `str`, `io`, `net`, `os`, `proc`, `time`.

## Tests

`node test/extension.test.js` (or `npm test`) runs the extension logic tests
against a small `vscode` stub — no editor or dependencies needed.

## Run Button

- Open any `.bx` file.
- Click the play icon in the editor title bar (or run `BloomX: Run Current File` from Command Palette).
- The extension runs: `<bloomx.executablePath> <current-file>` in an integrated terminal.

## Language Basics

```bloomx
func add(a: int, b: int) -> int: [
    <~ a + b
]

if true: [
    pulse "hello"
]
```

BloomX syntax used by this extension includes:
- Block form: `:[ ... ]`
- Return token: `<~`
- Exit token: `</>`
- Comparators: `<|`, `|>`, `==`, `!=`, `<=`, `>=`
- Null coalescing: `??`
- Error handling: `try/catch`
- Loop hints: `@throttle`
- Comments: `// text //` and `/// ... ///`

### New in v0.0.7
- `switch` / `case` blocks and the `:>` push operator (append to a list, insert at an index, set a map key)
- `foreign "lib.so": [ func name(...) -> type ]` declarations (FFI, top level only)
- New builtins: `list.at` / `list.type` / `list.typed`, `str.bytes` / `str.fmt` / `str.sprintf`, `io.append_file` / `io.delete_file`, `proc.run` (run a program directly, returns `#{"stdout", "stderr", "exit_code"}`), `ffi.errno`, and the `net.*` socket namespace
- Preloaded list helpers (`sum`, `reverse`, `range`, `has_deep`, `map`, `filter`, `reduce`, `walk`, `any`, `all`, `min_val`, `max_val`, `zip`, `flatten`) work without `resonate list`
- New short module: `resonate proc` (`proc_run`, `proc_ok`, `proc_output`, `proc_signal`, `proc_check`, `proc_lines`); `resonate str` also exports `chr`, `ord`, `fmt`, `sprintf`, and `resonate list` exports `walk`
- Snippets: `switch`, `foreign`

### New in v0.0.5 (Stage 16)
- `list.slice(lst, start, end)` — extract sublist
- `sys.args()` — get command line arguments
- `swap(a, b)` — swap variable values
- `assert(cond, msg?)` — runtime assertions
- `@throttle` — CPU-friendly loop hint
- `??` — null coalescing operator

## Install In VSCodium

1. Package the extension:
   - `npm run package`
2. In VSCodium:
   - Open Extensions panel
   - `...` menu -> `Install from VSIX...`
   - Select the generated `.vsix` file

## Development

- Extension folder: `bloomx-extension`
- Grammar file: `syntaxes/bloomx.tmLanguage.json`
- Language config: `language-configuration.json`
- Snippets: `snippets/bloomx.json`
- Runtime extension logic: `src/extension.js`
