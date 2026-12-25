#!/usr/bin/env python3
"""tools/test_lsp.py — protocol tests for bloomx-lsp (LSP over stdio).

Drives the language server exactly like an editor would: Content-Length
framed JSON-RPC on stdin/stdout.  Checks diagnostics (good code, compile
error, syntax error, didChange fix), hover (keyword, builtin, user function,
variable, unknown), completion, didClose, unknown method, and the
shutdown/exit handshake.

Usage: test_lsp.py <path-to-bloomx-lsp>
"""
import json
import queue
import subprocess
import sys
import threading
import time

PASS = 0
FAIL = 0


def ok(name):
    global PASS
    PASS += 1
    print("  PASS  " + name)


def bad(name, detail=""):
    global FAIL
    FAIL += 1
    print("  FAIL  " + name)
    if detail:
        for line in str(detail).splitlines()[:12]:
            print("        " + line)


def frame(obj):
    body = json.dumps(obj).encode("utf-8")
    return b"Content-Length: %d\r\n\r\n" % len(body) + body


class Client:
    def __init__(self, path):
        self.p = subprocess.Popen([path], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE)
        self.q = queue.Queue()
        self.next_id = 1
        self.t = threading.Thread(target=self._reader, daemon=True)
        self.t.start()

    def _reader(self):
        while True:
            headers = {}
            while True:
                line = self.p.stdout.readline()
                if not line:
                    self.q.put(None)
                    return
                if line in (b"\r\n", b"\n"):
                    break
                k, _, v = line.decode("utf-8", "replace").partition(":")
                headers[k.strip().lower()] = v.strip()
            try:
                n = int(headers.get("content-length", "0"))
            except ValueError:
                n = 0
            data = self.p.stdout.read(n)
            try:
                self.q.put(json.loads(data.decode("utf-8")))
            except Exception as e:  # noqa: BLE001 - report protocol failure
                self.q.put({"__bad_frame__": repr(e), "__raw__": data[:200]})
                return

    def send(self, obj):
        self.p.stdin.write(frame(obj))
        self.p.stdin.flush()

    def request(self, method, params=None):
        rid = self.next_id
        self.next_id += 1
        msg = {"jsonrpc": "2.0", "id": rid, "method": method}
        if params is not None:
            msg["params"] = params
        self.send(msg)
        return rid

    def notify(self, method, params=None):
        msg = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            msg["params"] = params
        self.send(msg)

    def expect(self, pred, what, timeout=8.0):
        end = time.time() + timeout
        seen = []
        while True:
            left = end - time.time()
            if left <= 0:
                raise AssertionError("timeout waiting for %s; last messages: %r"
                                     % (what, seen[-3:]))
            try:
                msg = self.q.get(timeout=left)
            except queue.Empty:
                continue
            if msg is None:
                raise AssertionError("server closed stdout while waiting for %s" % what)
            if "__bad_frame__" in msg:
                raise AssertionError("malformed frame: %r" % msg)
            seen.append(msg)
            if pred(msg):
                return msg

    def respond(self, rid, what):
        return self.expect(
            lambda m: m.get("id") == rid and ("result" in m or "error" in m), what)

    def diagnostics(self, uri, what):
        return self.expect(
            lambda m: m.get("method") == "textDocument/publishDiagnostics"
            and m.get("params", {}).get("uri") == uri, what)["params"]["diagnostics"]

    def close_stdin(self):
        try:
            self.p.stdin.close()
        except Exception:
            pass


def check(name, fn):
    try:
        fn()
        ok(name)
    except AssertionError as e:
        bad(name, str(e))
    except Exception as e:  # noqa: BLE001
        bad(name, "%s: %s" % (type(e).__name__, e))


GOOD = ('func add(a, b): [\n'
        '    <~ a + b\n'
        ']\n'
        'write(add(2, 3))\n')

BAD_COMPILE = ('write("hello")\n'
               'str.nope("x")\n'
               'write("must not run")\n')

BAD_SYNTAX = 'x = [1, 2\n'

VAR_DOC = ('letx count: 10\n'
           'letx total: 0\n'
           'total = count + 1\n')


def main():
    if len(sys.argv) < 2:
        print("usage: test_lsp.py <path-to-bloomx-lsp>", file=sys.stderr)
        return 2
    path = sys.argv[1]
    c = Client(path)
    uri_good = "file:///tmp/lsp_good.bx"
    uri_bad = "file:///tmp/lsp_bad.bx"
    uri_syn = "file:///tmp/lsp_syn.bx"
    uri_var = "file:///tmp/lsp_var.bx"

    # ── initialize ──────────────────────────────────────────────────────────
    state = {}

    def t_initialize():
        rid = c.request("initialize", {"processId": None,
                                       "rootUri": None,
                                       "capabilities": {}})
        r = c.respond(rid, "initialize response")
        assert "error" not in r, r
        res = r["result"]
        caps = res.get("capabilities", {})
        assert caps.get("textDocumentSync") == 1, caps
        assert caps.get("hoverProvider") is True, caps
        assert "completionProvider" in caps, caps
        assert res.get("serverInfo", {}).get("name") == "bloomx-lsp", res
    check("initialize returns capabilities and serverInfo", t_initialize)
    c.notify("initialized", {})

    # ── diagnostics ─────────────────────────────────────────────────────────
    def t_open_good():
        c.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri_good, "languageId": "bloomx", "version": 1, "text": GOOD}})
        diags = c.diagnostics(uri_good, "diagnostics for good document")
        assert diags == [], diags
    check("didOpen on valid code publishes no diagnostics", t_open_good)

    def t_open_compile_error():
        c.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri_bad, "languageId": "bloomx", "version": 1,
            "text": BAD_COMPILE}})
        diags = c.diagnostics(uri_bad, "diagnostics for compile error")
        assert len(diags) == 1, diags
        d = diags[0]
        assert d.get("code") == "E200", d
        assert d.get("source") == "bloomx", d
        assert d.get("severity") == 1, d
        assert "unknown builtin" in d.get("message", ""), d
        assert "str.nope" in d.get("message", ""), d
        rng = d.get("range", {})
        assert rng.get("start", {}).get("line") == 1, d
        assert rng.get("start", {}).get("character", -1) >= 0, d
        assert "\x1b" not in d.get("message", ""), "ANSI escape leaked into message"
    check("compile error becomes an E200 diagnostic at the right line", t_open_compile_error)

    def t_open_syntax_error():
        c.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri_syn, "languageId": "bloomx", "version": 1,
            "text": BAD_SYNTAX}})
        diags = c.diagnostics(uri_syn, "diagnostics for syntax error")
        assert len(diags) == 1, diags
        d = diags[0]
        assert d.get("code", "").startswith("E"), d
        assert d.get("severity") == 1, d
        assert d.get("message"), d
        assert "\x1b" not in d.get("message", ""), "ANSI escape leaked into message"
    check("syntax error is reported as a diagnostic", t_open_syntax_error)

    def t_didchange_fixes():
        c.notify("textDocument/didChange", {
            "textDocument": {"uri": uri_bad, "version": 2},
            "contentChanges": [{"text": GOOD}]})
        diags = c.diagnostics(uri_bad, "diagnostics after fix")
        assert diags == [], diags
    check("didChange with fixed text clears the diagnostic", t_didchange_fixes)

    def t_didchange_breaks():
        c.notify("textDocument/didChange", {
            "textDocument": {"uri": uri_bad, "version": 3},
            "contentChanges": [{"text": BAD_COMPILE}]})
        diags = c.diagnostics(uri_bad, "diagnostics after re-breaking")
        assert len(diags) == 1 and diags[0].get("code") == "E200", diags
    check("didChange with broken text reports the diagnostic again", t_didchange_breaks)

    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_var, "languageId": "bloomx", "version": 1, "text": VAR_DOC}})
    c.diagnostics(uri_var, "diagnostics for variable document")

    # ── hover ───────────────────────────────────────────────────────────────
    def hover(uri, line, ch):
        rid = c.request("textDocument/hover", {
            "textDocument": {"uri": uri},
            "position": {"line": line, "character": ch}})
        r = c.respond(rid, "hover response")
        assert "error" not in r, r
        return r["result"]

    def t_hover_keyword():
        r = hover(uri_good, 0, 1)          # "func"
        assert r is not None, "no hover for func"
        val = r["contents"]["value"]
        assert "**func**" in val, val
        assert r["range"]["start"]["line"] == 0, r
    check("hover on a keyword shows its documentation", t_hover_keyword)

    def t_hover_builtin():
        r = hover(uri_good, 3, 2)          # "write"
        assert r is not None, "no hover for write"
        assert "**write" in r["contents"]["value"], r
    check("hover on a builtin shows its documentation", t_hover_builtin)

    def t_hover_member():
        c.notify("textDocument/didOpen", {"textDocument": {
            "uri": "file:///tmp/lsp_member.bx", "languageId": "bloomx",
            "version": 1,
            "text": 'write(str.upper("hi"))\n'}})
        c.diagnostics("file:///tmp/lsp_member.bx", "diagnostics for member doc")
        r = hover("file:///tmp/lsp_member.bx", 0, 12)   # inside "upper"
        assert r is not None, "no hover for str.upper"
        assert "**str.upper" in r["contents"]["value"], r
        assert r["range"]["start"]["character"] == 6, r
        assert r["range"]["end"]["character"] == 15, r
        r = hover("file:///tmp/lsp_member.bx", 0, 17)   # string contents -> nothing
        assert r is None, r
    check("hover on a dotted builtin resolves the qualified name", t_hover_member)

    def t_hover_user_func():
        r = hover(uri_good, 3, 7)          # inside "add" in write(add(2, 3))
        assert r is not None, "no hover for add"
        val = r["contents"]["value"]
        assert "func add(a, b)" in val, val
    check("hover on a user function shows its declaration", t_hover_user_func)

    def t_hover_variable():
        r = hover(uri_var, 0, 6)           # "letx count: 10"
        assert r is not None, "no hover for count"
        assert "letx count: 10" in r["contents"]["value"], r
        r = hover(uri_var, 1, 6)           # "letx total: 0"
        assert r is not None, "no hover for total"
        assert "letx total: 0" in r["contents"]["value"], r
    check("hover on a variable shows its binding line", t_hover_variable)

    def t_hover_unknown():
        r = hover(uri_var, 2, 20)          # end of line, not an identifier
        assert r is None, r
        r = hover("file:///tmp/does_not_exist.bx", 0, 0)
        assert r is None, r
    check("hover returns null when there is nothing to show", t_hover_unknown)

    # ── completion ──────────────────────────────────────────────────────────
    def completion(uri, line=0, ch=0):
        rid = c.request("textDocument/completion", {
            "textDocument": {"uri": uri},
            "position": {"line": line, "character": ch}})
        r = c.respond(rid, "completion response")
        assert "error" not in r, r
        res = r["result"]
        return {it["label"]: it for it in res["items"]}

    def t_completion():
        items = completion(uri_good, 3, 6)
        for label in ("func", "cycle", "resonate", "write", "str.upper",
                      "map.get", "json.parse", "sys.args"):
            assert label in items, "missing completion %r" % label
        assert items["func"]["kind"] == 14, items["func"]
        assert items["write"]["kind"] == 3, items["write"]
        assert "add" in items, "document function add not offered"
        assert items["add"]["kind"] == 3, items["add"]
        assert "write" in items and items["write"].get("detail") == "builtin", items["write"]
        labels = list(items)
        assert len(labels) == len(set(labels)), "duplicate completion labels"
    check("completion offers keywords, builtins and document identifiers", t_completion)

    def t_completion_var_kind():
        items = completion(uri_var, 2, 3)
        assert "count" in items and items["count"]["kind"] == 6, items.get("count")
        assert "total" in items and items["total"]["kind"] == 6, items.get("total")
    check("completion marks document variables as variables", t_completion_var_kind)

    # ── didClose, unknown method ────────────────────────────────────────────
    def t_didclose():
        c.notify("textDocument/didClose", {"textDocument": {"uri": uri_syn}})
        diags = c.diagnostics(uri_syn, "diagnostics after close")
        assert diags == [], diags
    check("didClose clears diagnostics for the document", t_didclose)

    def t_unknown_method():
        rid = c.request("textDocument/definition", {
            "textDocument": {"uri": uri_good},
            "position": {"line": 0, "character": 0}})
        r = c.respond(rid, "error response")
        assert r.get("error", {}).get("code") == -32601, r
    check("unknown request returns JSON-RPC error -32601", t_unknown_method)

    # ── shutdown / exit ─────────────────────────────────────────────────────
    def t_shutdown_exit():
        rid = c.request("shutdown")
        r = c.respond(rid, "shutdown response")
        assert r.get("result", "missing") is None, r
        c.notify("exit")
        rc = c.p.wait(timeout=8)
        assert rc == 0, "exit code %r" % rc
    check("shutdown + exit ends the server with code 0", t_shutdown_exit)

    def t_clean_streams():
        assert c.q.empty() or c.q.get_nowait() is None, "unexpected extra message"
        err = c.p.stderr.read().decode("utf-8", "replace")
        assert "error[" not in err, "compiler error text leaked to stderr:\n" + err[:300]
    check("no compiler output leaked to stderr and no stray messages", t_clean_streams)

    # ── exit without shutdown -> code 1 ─────────────────────────────────────
    def t_exit_without_shutdown():
        c2 = Client(path)
        rid = c2.request("initialize", {"capabilities": {}})
        c2.respond(rid, "initialize response")
        c2.notify("exit")
        rc = c2.p.wait(timeout=8)
        assert rc == 1, "exit without shutdown returned %r (expected 1)" % rc
    check("exit without shutdown ends the server with code 1", t_exit_without_shutdown)

    print("\n  Results: %d passed, %d failed" % (PASS, FAIL))
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
