#!/usr/bin/env python3
"""Header mini-parser: emit a BloomX `foreign` block from simple C prototypes.

Scope (deliberately small):
  * plain function prototypes, one or more per line, separated by ';'
  * scalar types: int32_t/int -> int32, int64_t/long long -> int64,
    float -> float32, double -> float64, _Bool/bool -> bool,
    void -> none (return only), const char * -> str, void * -> handle,
    T * (numeric) -> out T (write-only out parameter)
  * preprocessor lines, comments, typedefs, structs, enums, unions, function
    pointers, arrays, variadics and const numeric pointers are skipped with a
    note on stderr (no guessing).

Usage:
  ffi_header.py HEADER --lib "libpath" [--only name1,name2] [--prefix P]
"""
import re
import sys

SCALAR = {
    "int32_t": "int32", "int": "int32", "signed int": "int32",
    "int64_t": "int64", "long long": "int64", "long long int": "int64",
    "float": "float32", "double": "float64",
    "bool": "bool", "_Bool": "bool",
}


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return text


def strip_preprocessor(text):
    out = []
    for line in text.splitlines():
        if line.lstrip().startswith("#"):
            continue
        out.append(line)
    return "\n".join(out)


def norm_type(t):
    t = re.sub(r"\bextern\b", " ", t)
    t = re.sub(r"\b(static|inline|__inline__|__inline|const)\b", " ", t)
    # Drop common decoration macros like BX_API / __attribute__((...))
    t = re.sub(r"__attribute__\s*\(\(.*?\)\)", " ", t)
    t = re.sub(r"\b[A-Z][A-Z0-9_]*_API\b", " ", t)
    t = re.sub(r"\s+", " ", t).strip()
    return t


def map_type(c_type, is_return, is_pointer=False, pointee_const=False):
    t = norm_type(c_type)
    if is_pointer:
        if t == "char" and pointee_const:
            return "str"
        if t == "void":
            return "handle"
        if t in SCALAR and not is_return:
            if pointee_const:
                return None       # const T* needs a length convention
            return "out " + SCALAR[t]
        return None
    if t == "void":
        return "none" if is_return else None
    if t == "char *" or t == "const char *":
        return "str"
    return SCALAR.get(t)


def parse_params(param_text):
    s = param_text.strip()
    if s in ("", "void"):
        return []
    out = []
    for raw in s.split(","):
        p = raw.strip()
        if not p:
            continue
        if p == "..." or "..." in p:
            return None
        p = re.sub(r"\b(register|restrict|__restrict)\b", " ", p)
        p = re.sub(r"\s+", " ", p).strip()
        # Function pointer parameter
        if "(*" in p or "(*" in p.replace(" ", ""):
            return None
        # Array parameter
        if "[" in p:
            return None
        # Name is the last identifier; allow unnamed params (use argN)
        m = re.search(r"([A-Za-z_][A-Za-z0-9_]*)\s*$", p)
        if not m:
            return None
        name = m.group(1)
        prefix = p[:m.start()].strip()
        if not prefix:
            # parameter is just an identifier? could be unnamed type: "int"
            if name in SCALAR:
                prefix, name = name, None
            else:
                return None
        # Detect pointer form: "const int *x", "int * x", "const char* x"
        pm = re.match(r"^(.*?)\*\s*(?:const\s*)?$", prefix)
        is_ptr = False
        pointee_const = False
        base = prefix
        if pm and "**" not in prefix:
            is_ptr = True
            before_star = pm.group(1)
            pointee_const = bool(re.search(r"\bconst\b", before_star))
            base = before_star
        base = base.replace("*", " ")
        mapped = map_type(base, False, is_pointer=is_ptr, pointee_const=pointee_const)
        if mapped is None:
            return None
        if name is None:
            name = "arg%d" % (len(out) + 1)
        out.append((name, mapped))
    return out


def proto_regex():
    return re.compile(r"^([A-Za-z_][A-Za-z0-9_\s\*]*?)\b([A-Za-z_][A-Za-z0-9_]*)\s*\((.*)\)\s*$", re.S)


def parse_header(text):
    text = strip_preprocessor(strip_comments(text))
    text = text.replace("extern \"C\"", " ")
    # Remove lines that are only braces (extern "C" { ... } wrappers)
    text = re.sub(r"(?m)^\s*[{}]\s*$", " ", text)
    # Drop aggregate declarations (struct/enum/union/typedef bodies)
    text = re.sub(r"\btypedef\b[^;]*;", ";", text, flags=re.S)
    text = re.sub(r"\b(struct|enum|union)\b[^;{]*\{[^}]*\}\s*([A-Za-z_][A-Za-z0-9_]*)?\s*;", ";", text, flags=re.S)
    funcs = []
    skipped = []
    for stmt in text.split(";"):
        s = stmt.strip()
        if not s or "{" in s or "}" in s:
            continue
        m = proto_regex().match(s)
        if not m:
            continue
        ret_raw, name, params_raw = m.group(1).strip(), m.group(2), m.group(3)
        if name in ("if", "while", "for", "switch", "return"):
            continue
        ret = map_type(ret_raw, True)
        if ret is None:
            skipped.append((name, "unsupported return type '%s'" % norm_type(ret_raw)))
            continue
        params = parse_params(params_raw)
        if params is None:
            skipped.append((name, "unsupported parameter list"))
            continue
        funcs.append((name, params, ret))
    return funcs, skipped


def emit_block(funcs, lib, prefix=""):
    lines = ['foreign "%s": [' % lib]
    for name, params, ret in funcs:
        pstr = ", ".join("%s: %s" % (n, t) for n, t in params)
        lines.append("  func %s%s(%s) -> %s" % (prefix, name, pstr, ret))
    lines.append("]")
    return "\n".join(lines) + "\n"


def main(argv):
    if len(argv) < 2:
        sys.stderr.write(__doc__)
        return 2
    path = argv[1]
    lib = None
    only = None
    prefix = ""
    i = 2
    while i < len(argv):
        if argv[i] == "--lib" and i + 1 < len(argv):
            lib = argv[i + 1]; i += 2
        elif argv[i] == "--only" and i + 1 < len(argv):
            only = set(argv[i + 1].split(",")); i += 2
        elif argv[i] == "--prefix" and i + 1 < len(argv):
            prefix = argv[i + 1]; i += 2
        else:
            sys.stderr.write("unknown argument: %s\n" % argv[i])
            return 2
    if not lib:
        sys.stderr.write("--lib is required\n")
        return 2
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        text = f.read()
    funcs, skipped = parse_header(text)
    if only is not None:
        funcs = [f for f in funcs if f[0] in only]
    for name, why in skipped:
        if only is None or name in only:
            sys.stderr.write("skipped %s: %s\n" % (name, why))
    sys.stdout.write(emit_block(funcs, lib, prefix))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
