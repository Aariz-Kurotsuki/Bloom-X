#!/usr/bin/env python3
"""repl_history_pty_test.py — drive the BloomX REPL through a pseudo-terminal.

Usage: python3 tools/repl_history_pty_test.py ./bloomx

Checks the interactive line editor and history end to end:
  - typing + Enter runs a line and the REPL prompt returns
  - Up/Down arrows walk history; Down past newest restores the typed draft
  - Left/Right/Home/End/Backspace/Delete/Ctrl-A/E/K/U editing
  - Ctrl-C cancels the current line without running it
  - history persists to $BLOOMX_HISTORY_FILE / $HOME/.bloomx_history on exit
  - a second session loads the saved history (Up recalls last session)
  - non-TTY stdin (piped) still runs and never touches the history file
"""
import fcntl
import os
import pty
import select
import struct
import subprocess
import sys
import tempfile
import termios
import time

EXE = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./bloomx")
UP = b"\x1b[A"
DOWN = b"\x1b[B"
RIGHT = b"\x1b[C"
LEFT = b"\x1b[D"
HOME_KEY = b"\x1b[H"
END_KEY = b"\x1b[F"
DEL_KEY = b"\x1b[3~"
CTRL_A = b"\x01"
CTRL_C = b"\x03"
CTRL_D = b"\x04"
CTRL_E = b"\x05"
CTRL_K = b"\x0b"
CTRL_U = b"\x15"
CTRL_L = b"\x0c"
BACKSPACE = b"\x7f"


class Repl:
    def __init__(self, env):
        self.master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 200, 0, 0))
        self.proc = subprocess.Popen(
            [EXE],
            stdin=slave,
            stdout=slave,
            stderr=slave,
            env=env,
            close_fds=True,
        )
        os.close(slave)
        self.buf = b""
        self.log = b""

    def _read(self, timeout):
        r, _, _ = select.select([self.master], [], [], timeout)
        if not r:
            return False
        data = os.read(self.master, 4096)
        if not data:
            return False
        self.buf += data
        self.log += data
        return True

    def expect(self, needle, timeout=6.0):
        pat = needle.encode() if isinstance(needle, str) else needle
        deadline = time.time() + timeout
        while pat not in self.buf:
            left = deadline - time.time()
            if left <= 0 or not self._read(max(0.0, min(left, 0.2))):
                if pat in self.buf:
                    break
                raise AssertionError(
                    "timeout waiting for %r\n  recent output: %r"
                    % (needle, self.buf[-400:])
                )
        idx = self.buf.index(pat) + len(pat)
        self.buf = self.buf[idx:]

    def send(self, data):
        os.write(self.master, data.encode() if isinstance(data, str) else data)

    def prompt(self):
        self.expect(">>>  ")

    def run(self, line, out):
        self.send(line + "\r")
        self.expect("\n" + out)
        self.prompt()

    def close(self):
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)
            raise AssertionError("REPL did not exit")
        os.close(self.master)


def read_history(path):
    with open(path, "r", encoding="utf-8") as f:
        return f.read().splitlines()


def base_env(home, hist=None):
    env = {
        "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
        "HOME": home,
        "TERM": "xterm",
        "LC_ALL": "C.UTF-8",
    }
    if hist is not None:
        env["BLOOMX_HISTORY_FILE"] = hist
    return env


def test_session_one(home, hist_path):
    r = Repl(base_env(home, hist_path))
    r.prompt()

    # 1. basic commands + output
    r.run('write(101)', "101")
    r.run('write(102)', "102")

    # 2. Up walks back; Down past newest restores the empty draft.
    r.send(UP)
    r.expect('write(102)')
    r.send(UP)
    r.expect('write(101)')
    r.send(DOWN)
    r.expect('write(102)')
    r.send(DOWN)
    r.prompt()
    assert b"write(" not in r.buf.split(b">>>  ")[-1], \
        "draft should be empty after stepping past newest: %r" % r.buf

    # 3. Re-running a recalled line works and dedupes as consecutive dup.
    r.send(UP)
    r.expect('write(102)')
    r.send("\r")
    r.expect("\n102")
    r.prompt()

    # 4. A typed draft survives Up then Down.
    r.send('write(7)')
    r.expect('write(7)')
    r.send(UP)
    r.expect('write(102)')
    r.send(DOWN)
    r.expect('write(7)')
    r.send("\r")
    r.expect("\n7")
    r.prompt()

    # 5. Left + Delete edit mid-line; then insert text before ')'.
    r.send('write(7)')
    r.expect('write(7)')
    r.send(LEFT + LEFT + DEL_KEY)
    r.expect('write()')
    r.send('42')
    r.expect('write(42)')
    r.send("\r")
    r.expect("\n42")
    r.prompt()

    # 6. Backspace removes one character at the cursor.
    r.send('write(5x)')
    r.expect('write(5x)')
    r.send(LEFT + BACKSPACE)
    r.expect('write(5)')
    r.send("\r")
    r.expect("\n5")
    r.prompt()

    # 7. Home/End + Ctrl-K kill-to-end, then retype the tail.
    r.send('write(8)')
    r.expect('write(8)')
    r.send(HOME_KEY + END_KEY)
    r.send(LEFT + CTRL_K)
    r.expect('write(8')
    r.send('8)')
    r.expect('write(88)')
    r.send("\r")
    r.expect("\n88")
    r.prompt()

    # 8. Ctrl-A + Ctrl-K clears the line; Ctrl-U kills to the start.
    r.send('junk')
    r.expect('junk')
    r.send(CTRL_A + CTRL_K)
    r.prompt()
    r.send('drop')
    r.expect('drop')
    r.send('write(9)')
    r.expect('write(9)')
    r.send(CTRL_U)
    r.prompt()
    r.send('write(303)')
    r.expect('write(303)')
    r.send(CTRL_E + CTRL_A)
    r.prompt()
    r.send(CTRL_E)
    r.expect('write(303)')
    r.send("\r")
    r.expect("\n303")
    r.prompt()

    # 9. Ctrl-L redraws the prompt without changing the line.
    r.send('write(404)')
    r.expect('write(404)')
    r.send(CTRL_L)
    r.expect('\x1b[2J')
    r.expect('write(404)')
    r.send("\r")
    r.expect("\n404")
    r.prompt()

    # 10. Ctrl-C cancels the current line; nothing runs, next line is clean.
    r.send('write(999)')
    r.expect('write(999)')
    r.send(CTRL_C)
    r.expect("^C")
    r.prompt()
    r.send("\r")            # empty line: runs nothing
    r.prompt()
    assert b"999\n" not in r.log.replace(b"\r\n", b"\n"), \
        "cancelled line was executed: %r" % r.log[-200:]

    # 11. UTF-8 input: a non-ASCII string prints back intact, and Left/Delete
    #     step over whole characters rather than bytes.
    r.run('write("héllo")', "héllo")
    r.send('write("日x")')
    r.expect('write("日x")')
    r.send(LEFT * 4 + DEL_KEY)      # cursor lands before 日; Delete removes it
    r.expect('write("x")')
    r.send("本")
    r.expect('write("本x")')
    r.send("\r")
    r.expect("\n本x")
    r.prompt()

    # 12. exit() leaves cleanly and saves history.
    r.send("exit()\r")
    r.expect("Goodbye.")
    r.close()

    lines = read_history(hist_path)
    expected = [
        'write(101)',
        'write(102)',
        'write(7)',
        'write(42)',
        'write(5)',
        'write(88)',
        'write(303)',
        'write(404)',
        'write("héllo")',
        'write("本x")',
        'exit()',
    ]
    assert lines == expected, "history mismatch:\n got: %r\nwant: %r" % (lines, expected)


def test_session_two(home, hist_path):
    """Second session without BLOOMX_HISTORY_FILE: uses $HOME/.bloomx_history."""
    r = Repl(base_env(home))
    r.prompt()
    default_path = os.path.join(home, ".bloomx_history")
    assert not os.path.exists(default_path), "history should not exist yet"

    # No history yet: Up is a no-op (no redraw, line stays empty), so a
    # command typed right after still runs normally.
    r.send(UP)
    time.sleep(0.1)
    r.run("write(606)", "606")
    r.run("write(607)", "607")

    # Ctrl-D on an empty line exits like EOF.
    r.send(CTRL_D)
    r.expect("Goodbye.")
    r.close()

    lines = read_history(default_path)
    assert lines == ["write(606)", "write(607)"], "history mismatch: %r" % lines

    # Third session loads that default file.
    r = Repl(base_env(home))
    r.prompt()
    r.send(UP)
    r.expect("write(607)")
    r.send(UP)
    r.expect("write(606)")
    r.send(DOWN)
    r.expect("write(607)")
    r.send("\r")
    r.expect("\n607")
    r.prompt()
    r.send("quit\r")
    r.expect("Goodbye.")
    r.close()
    lines = read_history(default_path)
    assert lines == ["write(606)", "write(607)", "quit"], \
        "re-running newest line should not duplicate: %r" % lines


def test_existing_history_file(home):
    """Pre-existing history file is loaded, and consecutive dup / blank ignored."""
    path = os.path.join(home, "seeded_history")
    with open(path, "w", encoding="utf-8") as f:
        f.write("write(11)\n\nwrite(12)\nwrite(11)\n")
    r = Repl(base_env(home, path))
    r.prompt()
    # Loaded order: write(12) is newest, write(11) moved after erase-old.
    r.send(UP)
    r.expect("write(11)")
    r.send(UP)
    r.expect("write(12)")
    r.send(DOWN)
    r.expect("write(11)")
    r.send("\r")
    r.expect("\n11")
    r.prompt()
    r.send("exit\r")
    r.expect("Goodbye.")
    r.close()
    lines = read_history(path)
    assert lines == ["write(12)", "write(11)", "exit"], "history mismatch: %r" % lines
    assert not os.path.exists(path + ".tmp"), "temp history file left behind"


def test_non_tty(home):
    """Piped stdin still runs scripts through the REPL and ignores history."""
    path = os.path.join(home, "pipe_history")
    env = base_env(home, path)
    p = subprocess.run(
        [EXE],
        input=b'write(1+1)\nexit()\n',
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
        timeout=10,
    )
    out = p.stdout.decode("utf-8", "replace")
    assert p.returncode == 0, "piped REPL exit code %d: %r" % (p.returncode, p.stderr)
    assert ">>>  2\n" in out.replace("\r\n", "\n"), "piped REPL output: %r" % out
    assert "Goodbye." in out, "piped REPL missing Goodbye: %r" % out
    assert not os.path.exists(path), "non-TTY REPL wrote a history file"


def main():
    if not os.path.exists(EXE):
        print("repl_history_pty_test: missing executable %s" % EXE)
        return 1
    with tempfile.TemporaryDirectory(prefix="bx_repl_pty_") as home:
        hist = os.path.join(home, "custom_history")
        test_session_one(home, hist)
        test_session_two(home, hist)
        test_existing_history_file(home)
        test_non_tty(home)
    print("repl_history_pty_test: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
