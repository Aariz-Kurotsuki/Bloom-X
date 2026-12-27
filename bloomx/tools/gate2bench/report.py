#!/usr/bin/env python3
"""report.py — render the Gate 2 FFI benchmark results as a visual HTML report.

Inputs:
  --rows    TSV written by tools/gate2bench/run.sh (one row per Gate 2 workload)
  --stress  raw stdout of tools/stressbench/run.sh (may be empty)
  --meta    key=value metadata (date, cpu, cores, compiler, n, reps, ...)
  --html    output HTML path (self-contained: inline CSS + inline SVG charts)
  --json    output JSON path (raw numbers for tooling)
  --from-json  re-render the HTML from an existing results JSON instead of
               reading --rows/--stress/--meta (useful for tweaking the report
               without re-running the benchmark)

Standard library only; no network, no external assets.
"""
import argparse
import html
import json
import math
import os

WORKLOAD_INFO = {
    "str_arg": ("str in, int out",
                "Copies a 36-byte BloomX string into a private C buffer; int64 return."),
    "str_return_static": ("str return, static",
                          "Returns a 29-byte static C string, copied once into a BloomX string (copy-out)."),
    "str_return_offset": ("str return, arg offset",
                          "Returns a pointer 5 bytes into the str argument; copied out before the arg buffer is freed."),
    "str_return_null": ("str return, NULL or \"ok\"",
                        "Alternates NULL and \"ok\"; NULL becomes none, \"ok\" becomes a 2-byte string."),
    "none_return": ("none return (C void)",
                    "Calls a void function that bumps a counter, then checks the result is none."),
    "errno_set": ("ffi.errno() after errno",
                  "C function sets errno = 22 and returns 42; loop reads ffi.errno()."),
    "errno_clean": ("ffi.errno() when clean",
                    "C function leaves errno = 0 and returns 7; loop reads ffi.errno()."),
    "native_int3": ("int32 x3 (native JIT)",
                    "Three int32 arguments arithmetic; JIT emits a direct native call."),
    "native_float": ("float64 (native JIT)",
                     "float64 argument passed and returned through XMM; JIT emits a direct call."),
    "edge_i64": ("int64 edge (native JIT)",
                 "Values above 2^53 (9007199254740993 + i%7) cross the boundary unchanged."),
    "edge_f64": ("NaN / +Inf (native JIT)",
                 "NaN and +Inf bit patterns cross the boundary; float64 echo accumulated."),
}

ORDER = ["str_arg", "str_return_static", "str_return_offset", "str_return_null",
         "none_return", "errno_set", "errno_clean", "native_int3", "native_float",
         "edge_i64", "edge_f64"]

# Palette: celadon field paper, deep spruce ink, signal vermilion for BloomX,
# cobalt for Python ctypes, orchid for Bun bun:ffi, sage-grey for the C baseline.
COLORS = {
    "paper": "#e9f0e6",
    "ink": "#12312b",
    "ink_soft": "#4c6860",
    "line": "#c9d8c9",
    "bloomx_native": "#e64a23",
    "bloomx_vm": "#d08a1a",
    "c": "#81998f",
    "python": "#2749c9",
    "bun": "#a8367d",
    "highlight": "#f0c247",
}

SERIF = "'Iowan Old Style', 'Palatino Linotype', Palatino, 'DejaVu Serif', Georgia, serif"
SANS = "'Avenir Next', 'Segoe UI', 'Liberation Sans', 'DejaVu Sans', Arial, sans-serif"
MONO = "ui-monospace, 'SFMono-Regular', 'DejaVu Sans Mono', Menlo, Consolas, monospace"


def esc(s):
    return html.escape(str(s), quote=True)


def fnum(s, default=None):
    try:
        return float(s)
    except (TypeError, ValueError):
        return default


def fmt_ns(v):
    if v is None:
        return "n/a"
    if v >= 100:
        return f"{v:.0f}"
    if v >= 10:
        return f"{v:.1f}"
    return f"{v:.2f}"


def fmt_ns_exact(v):
    if v is None:
        return "n/a"
    return f"{v:.2f} ns"


def parse_rows(path):
    rows = []
    with open(path, encoding="utf-8") as f:
        header = f.readline().rstrip("\n").split("\t")
        for line in f:
            line = line.rstrip("\n")
            if not line:
                continue
            rec = dict(zip(header, line.split("\t")))
            rec["n"] = int(rec["n"])
            rec["bloomx_ns"] = float(rec["bloomx_ns"])
            for k in ("c_ns", "python_ns", "bun_ns", "ratio_c",
                      "ratio_python", "ratio_bun"):
                rec[k] = fnum(rec.get(k, ""), None)
            rec["jit"] = rec.get("jit", "vm")
            rows.append(rec)
    rank = {w: i for i, w in enumerate(ORDER)}
    rows.sort(key=lambda r: rank.get(r["workload"], 99))
    return rows


def parse_stress(path):
    out = []
    if not path or not os.path.exists(path):
        return out
    with open(path, encoding="utf-8") as f:
        for line in f:
            parts = line.split()
            if len(parts) < 4 or not parts[1].isdigit():
                continue
            bloomx = fnum(parts[2])
            c = fnum(parts[3])
            bun = fnum(parts[4]) if len(parts) > 4 else None
            if bloomx is None:
                continue
            ratio = (bloomx / c) if (c is not None and c > 0) else None
            out.append({"workload": parts[0], "n": int(parts[1]),
                        "bloomx_ns": bloomx, "c_ns": c, "bun_ns": bun,
                        "ratio": ratio})
    return out


def parse_meta(path):
    meta = {}
    if path and os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            for line in f:
                line = line.rstrip("\n")
                if "=" in line:
                    k, v = line.split("=", 1)
                    meta[k] = v
    return meta


# ── SVG building blocks ──────────────────────────────────────────────────────

def bloom_glyph(cx, cy, r, color, center=None, opacity=1.0):
    """A small six-petal bloom: the BloomX marker in every plot."""
    center = center or COLORS["paper"]
    petals = []
    pr = r * 0.42
    pd = r * 0.50
    for k in range(6):
        ang = math.radians(k * 60 - 90)
        px = cx + math.cos(ang) * pd
        py = cy + math.sin(ang) * pd
        petals.append(f'<circle cx="{px:.2f}" cy="{py:.2f}" r="{pr:.2f}"/>')
    return (f'<g fill="{color}" opacity="{opacity:.2f}">{"".join(petals)}'
            f'<circle cx="{cx:.2f}" cy="{cy:.2f}" r="{r * 0.26:.2f}" fill="{center}"/></g>')


def mark_c(cx, cy):
    return (f'<circle cx="{cx:.2f}" cy="{cy:.2f}" r="4.1" fill="{COLORS["paper"]}" '
            f'stroke="{COLORS["c"]}" stroke-width="1.7"/>')


def mark_bun(cx, cy):
    return (f'<path d="M {cx:.2f} {cy - 5:.2f} L {cx + 5:.2f} {cy + 4:.2f} '
            f'L {cx - 5:.2f} {cy + 4:.2f} Z" fill="{COLORS["bun"]}"/>')


def mark_python(cx, cy):
    return (f'<path d="M {cx:.2f} {cy - 5:.2f} L {cx + 5:.2f} {cy:.2f} '
            f'L {cx:.2f} {cy + 5:.2f} L {cx - 5:.2f} {cy:.2f} Z" '
            f'fill="{COLORS["python"]}"/>')


def log_scale(vals, floor_exp=0):
    """Log axis with a tidy 1-2-5 upper bound; returns (lo, hi, x_fn factory args)."""
    maxv = max([v for v in vals if v] or [10.0])
    exp = 10 ** math.floor(math.log10(maxv))
    if maxv <= 2 * exp:
        hi = 2 * exp
    elif maxv <= 5 * exp:
        hi = 5 * exp
    else:
        hi = 10 * exp
    lo = 10 ** floor_exp
    return lo, hi


# ── Figure 1: the bridge plot (log-ruler bloom chart) ────────────────────────

def svg_bridge_plot(rows):
    W = 1060
    left, right, top = 214, 176, 62
    row_h = 56
    plot_w = W - left - right
    vals = []
    for r in rows:
        for k in ("bloomx_ns", "c_ns", "python_ns", "bun_ns"):
            if r.get(k):
                vals.append(r[k])
    lo, hi = log_scale(vals, floor_exp=0)
    height = top + len(rows) * row_h + 18

    def x(v):
        v = max(v, lo)
        return left + (math.log10(v) - math.log10(lo)) / (
            math.log10(hi) - math.log10(lo)) * plot_w

    p = [f'<svg viewBox="0 0 {W} {height}" role="img" '
         f'aria-label="Nanoseconds per iteration for each Gate 2 workload, '
         f'BloomX JIT, C direct call, Bun and Python on a log scale">']
    # decade grid
    d = lo
    while d <= hi + 0.001:
        gx = x(d)
        p.append(f'<line x1="{gx:.1f}" y1="{top - 16}" x2="{gx:.1f}" '
                 f'y2="{height - 12}" stroke="{COLORS["line"]}" stroke-width="1"/>')
        lab = f"{int(d):,} ns" if d >= 1 else f"{d:g} ns"
        p.append(f'<text x="{gx:.1f}" y="{top - 24}" text-anchor="middle" '
                 f'class="axis">{lab}</text>')
        d *= 10
    # soft minor guides at 2x, 5x each decade
    d = lo
    while d <= hi + 0.001:
        for m in (2, 5):
            v = d * m
            if v < hi:
                gx = x(v)
                p.append(f'<line x1="{gx:.1f}" y1="{top - 12}" x2="{gx:.1f}" '
                         f'y2="{height - 12}" stroke="{COLORS["line"]}" '
                         f'stroke-width="1" stroke-dasharray="1 5" opacity="0.65"/>')
        d *= 10
    p.append(f'<line x1="{left}" y1="{top - 16}" x2="{W - right + 8}" y2="{top - 16}" '
             f'stroke="{COLORS["ink"]}" stroke-width="1.2"/>')

    for i, r in enumerate(rows):
        y = top + i * row_h
        band = "band-a" if i % 2 == 0 else "band-b"
        p.append(f'<g class="row"><title>{esc(WORKLOAD_INFO.get(r["workload"], (r["workload"],))[0])}'
                 f' — BloomX {fmt_ns_exact(r["bloomx_ns"])}, C {fmt_ns_exact(r.get("c_ns"))}, '
                 f'Bun {fmt_ns_exact(r.get("bun_ns"))}, Python {fmt_ns_exact(r.get("python_ns"))}</title>')
        p.append(f'<rect class="{band}" x="0" y="{y}" width="{W}" height="{row_h}"/>')
        name = WORKLOAD_INFO.get(r["workload"], (r["workload"],))[0]
        native = r["jit"] == "native"
        dot_col = COLORS["bloomx_native"] if native else COLORS["bloomx_vm"]
        p.append(f'<text x="18" y="{y + 26}" class="wl">{esc(name)}</text>')
        p.append(f'<circle cx="22" cy="{y + 40}" r="3" fill="{dot_col}"/>')
        p.append(f'<text x="31" y="{y + 43.5}" class="state">'
                 f'{"native JIT" if native else "VM fallback"}</text>')

        lanes = [("c", r.get("c_ns"), 14), ("bloomx", r["bloomx_ns"], 25),
                 ("bun", r.get("bun_ns"), 37), ("python", r.get("python_ns"), 47)]
        for kind, v, dy in lanes:
            if v is None:
                continue
            px, py = x(v), y + dy
            if kind == "c":
                p.append(mark_c(px, py))
            elif kind == "bloomx":
                halo = (f'<circle cx="{px:.2f}" cy="{py:.2f}" r="8.6" fill="none" '
                        f'stroke="{dot_col}" stroke-width="1" opacity="0.45"/>')
                p.append(halo + bloom_glyph(px, py, 6.4, dot_col))
            elif kind == "bun":
                p.append(mark_bun(px, py))
            elif kind == "python":
                p.append(mark_python(px, py))

        # right-hand readout: BloomX time, plus time relative to each bridge
        p.append(f'<text x="{W - right + 24}" y="{y + 28}" class="readout">'
                 f'{fmt_ns(r["bloomx_ns"])}<tspan class="unit"> ns</tspan></text>')
        bits = []
        for label, key in (("Bun", "bun_ns"), ("Py", "python_ns")):
            other = r.get(key)
            if other:
                ratio = r["bloomx_ns"] / other
                bits.append(f'{label} {ratio:.3f}x' if ratio < 0.1 else f'{label} {ratio:.2f}x')
        p.append(f'<text x="{W - right + 24}" y="{y + 44}" class="readsub">'
                 f'{esc("  ·  ".join(bits))}</text>')
        p.append('</g>')
    p.append('</svg>')
    return "\n".join(p)


# ── Figure 2: speedup garden (lollipop blooms on a log ratio axis) ───────────

def svg_speedup_garden(rows):
    W = 1060
    left, right, top = 214, 86, 54
    row_h = 50
    plot_w = W - left - right
    speeds = []
    for r in rows:
        if r.get("python_ns") and r["bloomx_ns"] > 0:
            speeds.append(r["python_ns"] / r["bloomx_ns"])
        if r.get("bun_ns") and r["bloomx_ns"] > 0:
            speeds.append(r["bun_ns"] / r["bloomx_ns"])
    lo, hi = log_scale(speeds + [1.0], floor_exp=-1)  # 0.1x up
    if lo > 0.25:
        lo = 0.25
    hi = max(hi, 100.0 if max(speeds or [1]) > 50 else 10.0)
    height = top + len(rows) * row_h + 18

    def x(v):
        v = max(min(v, hi), lo)
        return left + (math.log10(v) - math.log10(lo)) / (
            math.log10(hi) - math.log10(lo)) * plot_w

    p = [f'<svg viewBox="0 0 {W} {height}" role="img" '
         f'aria-label="Speedup of BloomX over Python ctypes and Bun bun:ffi per workload, '
         f'times faster, log scale">']
    ticks = [0.25, 0.5, 1, 2, 5, 10, 20, 50, 100]
    for t in ticks:
        if t < lo - 1e-9 or t > hi + 1e-9:
            continue
        gx = x(t)
        if t == 1:
            p.append(f'<line x1="{gx:.1f}" y1="{top - 14}" x2="{gx:.1f}" '
                     f'y2="{height - 12}" stroke="{COLORS["ink"]}" stroke-width="1.3" '
                     f'stroke-dasharray="5 4"/>')
            p.append(f'<text x="{gx:.1f}" y="{top - 22}" text-anchor="middle" '
                     f'class="axis-strong">same speed</text>')
        else:
            p.append(f'<line x1="{gx:.1f}" y1="{top - 14}" x2="{gx:.1f}" '
                     f'y2="{height - 12}" stroke="{COLORS["line"]}" stroke-width="1"/>')
            lab = f"{t:g}x"
            p.append(f'<text x="{gx:.1f}" y="{top - 22}" text-anchor="middle" '
                     f'class="axis">{lab}</text>')
    p.append(f'<line x1="{left}" y1="{top - 14}" x2="{W - right + 4}" y2="{top - 14}" '
             f'stroke="{COLORS["ink"]}" stroke-width="1.2"/>')

    for i, r in enumerate(rows):
        y = top + i * row_h
        band = "band-a" if i % 2 == 0 else "band-b"
        name = WORKLOAD_INFO.get(r["workload"], (r["workload"],))[0]
        p.append(f'<rect class="{band}" x="0" y="{y}" width="{W}" height="{row_h}"/>')
        p.append(f'<text x="18" y="{y + 30}" class="wl">{esc(name)}</text>')
        for kind, ns, dy, col in (
                ("python", r.get("python_ns"), 15, COLORS["python"]),
                ("bun", r.get("bun_ns"), 36, COLORS["bun"])):
            cy = y + dy
            if not ns or r["bloomx_ns"] <= 0:
                if kind == "bun":
                    p.append(f'<text x="{left + 8}" y="{cy + 4}" class="readsub">'
                             f'no errno accessor in Bun</text>')
                continue
            sp = ns / r["bloomx_ns"]
            px = x(sp)
            x1 = x(1.0)
            p.append(f'<line x1="{min(x1, px):.2f}" y1="{cy}" x2="{max(x1, px):.2f}" '
                     f'y2="{cy}" stroke="{col}" stroke-width="1.6" opacity="0.55"/>')
            if sp < 1.0:
                # slower than the bridge: a hollow bloom, left of the parity line
                p.append(f'<circle cx="{px:.2f}" cy="{cy}" r="6.2" fill="{COLORS["paper"]}" '
                         f'stroke="{col}" stroke-width="1.8"/>')
            else:
                p.append(bloom_glyph(px, cy, 6.6, col))
            if sp < 1.0:
                tx, anchor = px - 12, "end"
            elif px + 44 > W - right:
                tx, anchor = px - 12, "end"
            else:
                tx, anchor = px + 12, "start"
            p.append(f'<text x="{tx:.1f}" y="{cy + 4}" text-anchor="{anchor}" '
                     f'class="ratio" fill="{col}">{sp:.1f}x</text>')
        p.append('</g>')
    p.append('</svg>')
    return "\n".join(p)


# ── Figure 3: stress scan (stems growing from zero) ──────────────────────────

def svg_stress_stems(stress):
    comp = [s for s in stress if s.get("ratio") is not None]
    if not comp:
        return ""
    W = 1060
    left, right, top = 190, 120, 50
    row_h = 46
    plot_w = W - left - right
    maxr = max([s["ratio"] for s in comp] + [1.0])
    # tidy linear upper bound
    step = 1.0 if maxr <= 6 else (2.0 if maxr <= 12 else 5.0)
    hi = math.ceil(maxr * 1.08 / step) * step
    height = top + len(comp) * row_h + 18

    def x(v):
        return left + (max(0.0, v) / hi) * plot_w

    p = [f'<svg viewBox="0 0 {W} {height}" role="img" '
         f'aria-label="Stress benchmark: BloomX time divided by C direct baseline, '
         f'1 means equal to C">']
    steps = int(round(hi / step))
    for k in range(steps + 1):
        gv = k * step
        gx = x(gv)
        if abs(gv - 1.0) < 1e-9:
            p.append(f'<line x1="{gx:.1f}" y1="{top - 12}" x2="{gx:.1f}" '
                     f'y2="{height - 12}" stroke="{COLORS["ink"]}" stroke-width="1.3" '
                     f'stroke-dasharray="5 4"/>')
        else:
            p.append(f'<line x1="{gx:.1f}" y1="{top - 12}" x2="{gx:.1f}" '
                     f'y2="{height - 12}" stroke="{COLORS["line"]}" stroke-width="1"/>')
        p.append(f'<text x="{gx:.1f}" y="{top - 20}" text-anchor="middle" '
                 f'class="axis">{gv:g}x</text>')
    p.append(f'<line x1="{left}" y1="{top - 12}" x2="{W - right + 4}" y2="{top - 12}" '
             f'stroke="{COLORS["ink"]}" stroke-width="1.2"/>')
    p.append(f'<text x="{x(1.0):.1f}" y="{height - 1}" text-anchor="middle" '
             f'class="axis-faint">1x = C direct call</text>')

    for i, s in enumerate(comp):
        y = top + i * row_h
        cy = y + row_h / 2 + 2
        band = "band-a" if i % 2 == 0 else "band-b"
        ratio = s["ratio"]
        col = (COLORS["bloomx_native"] if ratio <= 2.0 else
               (COLORS["bloomx_vm"] if ratio <= 4.0 else COLORS["bun"]))
        p.append(f'<rect class="{band}" x="0" y="{y}" width="{W}" height="{row_h}"/>')
        p.append(f'<text x="18" y="{cy + 5}" class="wl stress">{esc(s["workload"])}</text>')
        px = x(ratio)
        p.append(f'<line x1="{left}" y1="{cy}" x2="{px:.2f}" y2="{cy}" '
                 f'stroke="{col}" stroke-width="1.8" opacity="0.5"/>')
        p.append(f'<line x1="{left}" y1="{cy - 5}" x2="{left}" y2="{cy + 5}" '
                 f'stroke="{COLORS["ink_soft"]}" stroke-width="1.2"/>')
        p.append(bloom_glyph(px, cy, 6.8, col))
        p.append(f'<text x="{px + 12:.1f}" y="{cy + 4.5}" class="ratio" fill="{col}">'
                 f'{ratio:.2f}x</text>')
        p.append(f'<text x="{W - right + 18}" y="{cy - 2}" class="readsub">'
                 f'BloomX {fmt_ns(s["bloomx_ns"])} ns</text>')
        cbit = f'C {fmt_ns(s["c_ns"])} ns' if s.get("c_ns") is not None else "C n/a"
        p.append(f'<text x="{W - right + 18}" y="{cy + 12}" class="readsub">'
                 f'{cbit}</text>')
    p.append('</svg>')
    return "\n".join(p)


# ── CSS ──────────────────────────────────────────────────────────────────────

CSS = f"""
:root {{
  --paper: {COLORS["paper"]};
  --ink: {COLORS["ink"]};
  --ink-soft: {COLORS["ink_soft"]};
  --line: {COLORS["line"]};
  --bloom: {COLORS["bloomx_native"]};
  --amber: {COLORS["bloomx_vm"]};
  --c: {COLORS["c"]};
  --py: {COLORS["python"]};
  --bun: {COLORS["bun"]};
  --hi: {COLORS["highlight"]};
}}
* {{ box-sizing: border-box; }}
html {{ background: var(--paper); }}
body {{
  margin: 0;
  color: var(--ink);
  font: 16px/1.6 {SANS};
  background-color: var(--paper);
  background-image:
    linear-gradient(rgba(18,49,43,.045) 1px, transparent 1px),
    linear-gradient(90deg, rgba(18,49,43,.045) 1px, transparent 1px);
  background-size: 28px 28px;
}}
.page {{ max-width: 1120px; margin: 0 auto; padding: 0 28px 64px; }}

/* ── masthead ── */
.masthead {{
  position: relative;
  display: grid;
  grid-template-columns: minmax(0, 1fr) 190px;
  gap: 24px;
  align-items: end;
  padding: 54px 0 26px;
}}
.masthead h1 {{
  font-family: {SERIF};
  font-weight: 700;
  font-size: clamp(42px, 7vw, 78px);
  line-height: .94;
  letter-spacing: -.025em;
  margin: 0 0 18px;
}}
.masthead h1 .brand {{ color: var(--bloom); }}
.masthead h1 em {{
  font-weight: 400;
  font-style: italic;
  display: block;
  margin-top: 4px;
}}
.deck {{
  font-size: 18px;
  line-height: 1.45;
  max-width: 58ch;
  margin: 0;
  color: var(--ink);
}}
.mast-art {{ justify-self: end; align-self: start; padding-top: 6px; }}
.mast-art svg {{ display: block; width: 172px; height: 172px; }}

.metastrip {{
  display: flex;
  flex-wrap: wrap;
  gap: 4px 0;
  border-top: 1.5px solid var(--ink);
  border-bottom: 1px solid var(--ink);
  padding: 9px 2px;
  font-family: {MONO};
  font-size: 11.5px;
  letter-spacing: .01em;
  color: var(--ink-soft);
}}
.metastrip span {{ white-space: nowrap; }}
.metastrip span + span::before {{
  content: "/";
  margin: 0 11px;
  color: var(--c);
}}

/* ── ledger ── */
.ledger {{
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 0;
  margin: 30px 0 12px;
  border-bottom: 1px solid var(--ink);
}}
.ledger .cell {{
  padding: 2px 20px 16px 0;
  border-left: 1px solid var(--line);
  padding-left: 16px;
}}
.ledger .cell:first-child {{ border-left: none; padding-left: 0; }}
.ledger .big {{
  font-family: {SERIF};
  font-size: clamp(30px, 4vw, 46px);
  font-weight: 700;
  line-height: 1.05;
  letter-spacing: -.02em;
  color: var(--ink);
}}
.ledger .big em {{ font-style: italic; color: var(--bloom); font-weight: 400; }}
.ledger .what {{
  font-size: 13px;
  line-height: 1.4;
  color: var(--ink-soft);
  margin: 6px 0 0;
  max-width: 23ch;
}}

/* ── sections ── */
figure {{ margin: 44px 0 0; }}
.fig-head {{
  display: flex;
  align-items: baseline;
  justify-content: space-between;
  gap: 16px;
  border-top: 1.5px solid var(--ink);
  padding-top: 14px;
  margin-bottom: 4px;
}}
.fig-head h2 {{
  font-family: {SERIF};
  font-size: clamp(25px, 3.2vw, 34px);
  font-weight: 700;
  font-style: italic;
  line-height: 1.1;
  letter-spacing: -.01em;
  margin: 0;
}}
.fig-head .fig-no {{
  font-family: {MONO};
  font-size: 11.5px;
  color: var(--ink-soft);
  white-space: nowrap;
}}
.fig-deck {{
  margin: 6px 0 16px;
  max-width: 76ch;
  font-size: 14.5px;
  line-height: 1.55;
  color: var(--ink-soft);
}}
.legend {{
  display: flex;
  flex-wrap: wrap;
  gap: 6px 22px;
  margin: 2px 0 12px;
  font-size: 12.5px;
  color: var(--ink-soft);
}}
.legend .item {{ display: inline-flex; align-items: center; gap: 7px; }}
.legend svg {{ width: 18px; height: 18px; flex: none; }}
.legend .swatch {{
  width: 11px; height: 11px; border-radius: 50%;
  border: 1.5px solid var(--c); display: inline-block;
}}
.chart-scroll {{ overflow-x: auto; -webkit-overflow-scrolling: touch; }}
.chart-scroll svg {{ display: block; width: 100%; min-width: 780px; height: auto; }}
figcaption {{
  margin-top: 10px;
  font-size: 12.5px;
  line-height: 1.5;
  color: var(--ink-soft);
  max-width: 86ch;
}}

/* SVG type */
svg text {{ font-family: {SANS}; }}
svg .axis {{ font-family: {MONO}; font-size: 10.5px; fill: #6b837a; }}
svg .axis-strong {{ font-family: {MONO}; font-size: 10.5px; fill: var(--ink); font-weight: 700; }}
svg .axis-faint {{ font-family: {MONO}; font-size: 10px; fill: #7e948b; }}
svg .wl {{ font-family: {SERIF}; font-size: 15px; font-weight: 700; fill: var(--ink); }}
svg .wl.stress {{ font-family: {MONO}; font-size: 12px; font-weight: 400; }}
svg .state {{ font-family: {MONO}; font-size: 9.5px; fill: var(--ink-soft); letter-spacing: .01em; }}
svg .readout {{ font-family: {SERIF}; font-size: 20px; font-weight: 700; fill: var(--ink); }}
svg .readout .unit {{ font-family: {MONO}; font-size: 10px; font-weight: 400; fill: var(--ink-soft); }}
svg .readsub {{ font-family: {MONO}; font-size: 9.5px; fill: var(--ink-soft); }}
svg .ratio {{ font-family: {MONO}; font-size: 11px; font-weight: 700; }}
svg .band-a {{ fill: rgba(18,49,43,.035); }}
svg .band-b {{ fill: transparent; }}
svg .row:hover .band-a, svg .row:hover .band-b {{ fill: rgba(230,74,35,.07); }}

/* ── table ── */
.table-wrap {{ overflow-x: auto; margin-top: 8px; }}
table {{ width: 100%; border-collapse: collapse; font-size: 13.5px; }}
thead th {{
  font-family: {MONO};
  font-size: 10.5px;
  font-weight: 700;
  letter-spacing: .02em;
  color: var(--ink-soft);
  text-align: left;
  padding: 8px 10px;
  border-bottom: 1.5px solid var(--ink);
  white-space: nowrap;
}}
tbody td {{ padding: 10px 10px; border-bottom: 1px solid var(--line); vertical-align: top; }}
tbody tr:nth-child(odd) td {{ background: rgba(255,255,255,.22); }}
tbody tr:last-child td {{ border-bottom: 1.5px solid var(--ink); }}
td.num, th.num {{ text-align: right; font-variant-numeric: tabular-nums; white-space: nowrap; }}
td.num {{ font-family: {MONO}; font-size: 12px; }}
td.num.hero {{ font-family: {SERIF}; font-size: 17px; font-weight: 700; color: var(--bloom); }}
.wname {{ font-family: {SERIF}; font-size: 15px; font-weight: 700; display: block; }}
.wdesc {{ font-size: 12px; color: var(--ink-soft); display: block; max-width: 42ch; line-height: 1.4; }}
.tag {{ display: inline-flex; align-items: center; gap: 5px; font-family: {MONO}; font-size: 10.5px; white-space: nowrap; }}
.tag i {{ width: 7px; height: 7px; border-radius: 50%; display: inline-block; }}
.tag.native i {{ background: var(--bloom); }}
.tag.vm i {{ background: var(--amber); }}
.parity {{ font-family: {MONO}; font-size: 10px; color: var(--ink-soft); white-space: nowrap; }}
.parity .ok {{ color: var(--ink); }}
.parity .bad {{ color: #b42318; font-weight: 700; }}
.mono {{ font-family: {MONO}; font-size: 10.5px; color: var(--ink-soft); }}
code {{ font-family: {MONO}; font-size: .88em; background: rgba(18,49,43,.07); padding: 1px 4px; border-radius: 3px; }}

/* ── notes ── */
.notes-grid {{
  display: grid;
  grid-template-columns: 1.15fr .85fr;
  gap: 0 40px;
  border-top: 1.5px solid var(--ink);
  padding-top: 16px;
  margin-top: 44px;
}}
.notes-grid h2 {{
  font-family: {SERIF};
  font-style: italic;
  font-size: 26px;
  margin: 0 0 10px;
}}
.notes-grid p, .notes-grid li {{ font-size: 13.5px; line-height: 1.58; color: #29453e; }}
.notes-grid ul {{ margin: 0; padding-left: 18px; }}
.notes-grid li {{ margin: 0 0 7px; }}
.sidenote {{
  font-family: {MONO};
  font-size: 11px;
  line-height: 1.65;
  color: var(--ink-soft);
  border-left: 2px solid var(--bloom);
  padding-left: 14px;
}}
.sidenote b {{ color: var(--ink); }}

footer {{
  display: flex;
  justify-content: space-between;
  gap: 16px;
  flex-wrap: wrap;
  border-top: 1.5px solid var(--ink);
  margin-top: 40px;
  padding-top: 12px;
  font-family: {MONO};
  font-size: 10.5px;
  color: var(--ink-soft);
}}

@media (max-width: 820px) {{
  .masthead {{ grid-template-columns: 1fr; }}
  .mast-art {{ display: none; }}
  .ledger {{ grid-template-columns: repeat(2, minmax(0, 1fr)); }}
  .ledger .cell {{ padding: 10px 14px 14px 0; }}
  .ledger .cell:nth-child(3) {{ border-left: none; padding-left: 0; }}
  .ledger .cell:nth-child(1), .ledger .cell:nth-child(2) {{ border-bottom: 1px solid var(--line); }}
  .notes-grid {{ grid-template-columns: 1fr; gap: 18px; }}
}}
@media (max-width: 520px) {{
  .page {{ padding: 0 16px 44px; }}
  .metastrip {{ font-size: 10.5px; }}
  .ledger {{ grid-template-columns: 1fr; }}
  .ledger .cell {{ border-left: none !important; padding-left: 0 !important; }}
}}
@media (prefers-reduced-motion: reduce) {{
  * {{ animation: none !important; transition: none !important; }}
}}
"""


# ── HTML assembly ────────────────────────────────────────────────────────────

def mast_art():
    """A large technical bloom: measured petals with tick marks."""
    cx, cy = 86, 86
    parts = []
    for k in range(12):
        ang = math.radians(k * 30 - 90)
        r1, r2 = 26, 68 if k % 2 == 0 else 54
        x1, y1 = cx + math.cos(ang) * r1, cy + math.sin(ang) * r1
        x2, y2 = cx + math.cos(ang) * r2, cy + math.sin(ang) * r2
        parts.append(f'<line x1="{x1:.1f}" y1="{y1:.1f}" x2="{x2:.1f}" y2="{y2:.1f}" '
                     f'stroke="{COLORS["bloomx_native"]}" stroke-width="{2.4 if k % 2 == 0 else 1.2}" '
                     f'stroke-linecap="round" opacity="{1 if k % 2 == 0 else 0.55}"/>')
        if k % 2 == 0:
            parts.append(f'<circle cx="{x2:.1f}" cy="{y2:.1f}" r="5.4" '
                         f'fill="{COLORS["paper"]}" stroke="{COLORS["bloomx_native"]}" '
                         f'stroke-width="1.8"/>')
    parts.append(f'<circle cx="{cx}" cy="{cy}" r="20" fill="{COLORS["highlight"]}"/>')
    parts.append(f'<circle cx="{cx}" cy="{cy}" r="20" fill="none" stroke="{COLORS["ink"]}" stroke-width="1.2"/>')
    parts.append(f'<circle cx="{cx}" cy="{cy}" r="8.5" fill="{COLORS["ink"]}"/>')
    parts.append(f'<circle cx="{cx - 3}" cy="{cy - 3}" r="2.2" fill="{COLORS["paper"]}"/>')
    # orbit ring + tick marks
    parts.append(f'<circle cx="{cx}" cy="{cy}" r="74" fill="none" stroke="{COLORS["ink"]}" '
                 f'stroke-width="1" stroke-dasharray="2 5" opacity=".5"/>')
    for k in range(48):
        ang = math.radians(k * 7.5)
        r1, r2 = 78, 84 if k % 4 else 88
        parts.append(f'<line x1="{cx + math.cos(ang) * r1:.1f}" y1="{cy + math.sin(ang) * r1:.1f}" '
                     f'x2="{cx + math.cos(ang) * r2:.1f}" y2="{cy + math.sin(ang) * r2:.1f}" '
                     f'stroke="{COLORS["ink"]}" stroke-width="1" opacity=".45"/>')
    return ('<svg viewBox="0 0 176 176" aria-hidden="true">' + "".join(parts) + '</svg>')


def legend_html(rows):
    has_vm = any(r["jit"] != "native" for r in rows)
    items = [
        '<span class="item"><svg viewBox="0 0 18 18" aria-hidden="true">'
        + bloom_glyph(9, 9, 6.2, COLORS["bloomx_native"]) + '</svg>BloomX — native JIT</span>',
        '<span class="item"><svg viewBox="0 0 18 18" aria-hidden="true">'
        + mark_c(9, 9) + '</svg>C direct call (lower bound)</span>',
        '<span class="item"><svg viewBox="0 0 18 18" aria-hidden="true">'
        + mark_bun(9, 9) + '</svg>Bun bun:ffi</span>',
        '<span class="item"><svg viewBox="0 0 18 18" aria-hidden="true">'
        + mark_python(9, 9) + '</svg>Python ctypes</span>',
    ]
    if has_vm:
        items.append('<span class="item"><svg viewBox="0 0 18 18" aria-hidden="true">'
                     + bloom_glyph(9, 9, 6.2, COLORS["bloomx_vm"]) + '</svg>BloomX — VM fallback</span>')
    return "\n".join(items)


def parity_marks(r):
    out = []
    for key, label in (("parity_c", "C"), ("parity_python", "Py"), ("parity_bun", "Bun")):
        v = r.get(key, "na")
        if v == "ok":
            out.append(f'<span class="ok">{label} ok</span>')
        elif v == "mismatch":
            out.append(f'<span class="bad">{label} mismatch</span>')
        else:
            out.append(f'<span>{label} n/a</span>')
    return " · ".join(out)


def build_html(rows, stress, meta):
    total = len(rows)
    all_ok = all(r.get("parity_c") == "ok" and
                 r.get("parity_python") in ("ok", "na") and
                 r.get("parity_bun") in ("ok", "na") for r in rows)
    native = [r for r in rows if r["jit"] == "native"]
    vm = [r for r in rows if r["jit"] != "native"]

    # Headline figures computed from the measured ns values (not the rounded
    # ratio columns, which carry 0.00 for missing comparisons).
    def ratio_range(a_key, b_key):
        vals = []
        for r in rows:
            a, b = r.get(a_key), r.get(b_key)
            if a and b and b > 0:
                vals.append(a / b)
        return (min(vals), max(vals)) if vals else (None, None)

    bn_lo, bn_hi = ratio_range("bloomx_ns", "bun_ns")
    if bn_lo is None:
        bun_big = "n/a"
        bun_what = "No Bun comparison available on this machine."
    else:
        bun_big = f"{bn_lo:.2f}–{bn_hi:.2f}<em>×</em>"
        bun_what = "BloomX time as a fraction of Bun bun:ffi's time, across the workloads Bun can express (lower is faster)."
    py_lo, py_hi = ratio_range("bloomx_ns", "python_ns")
    if py_lo is None:
        py_big = "n/a"
        py_what = "No Python comparison available on this machine."
    else:
        py_big = f"{1 / py_hi:.1f}–{1 / py_lo:.1f}<em>×</em>"
        py_what = "How many times faster BloomX is than Python ctypes across the eleven workloads."
    npar = sum(1 for r in rows if r.get("parity_c") == "ok")
    ledger = f"""
<div class="ledger">
  <div class="cell"><div class="big">{len(native)}<span style="font-size:.55em;font-weight:400"> / {total}</span></div>
    <p class="what">Gate 2 workloads that ran as native JIT machine code instead of falling back to the bytecode VM.</p></div>
  <div class="cell"><div class="big">{bun_big}</div>
    <p class="what">{esc(bun_what)}</p></div>
  <div class="cell"><div class="big">{py_big}</div>
    <p class="what">{esc(py_what)}</p></div>
  <div class="cell"><div class="big" style="color:var(--bloom)">{'all match' if all_ok else 'MISMATCH'}</div>
    <p class="what">Every checksum agrees across BloomX, C direct calls, Python ctypes and Bun bun:ffi ({npar} of {total} compared against C).</p></div>
</div>"""

    # Table rows
    trows = []
    for r in rows:
        name, desc = WORKLOAD_INFO.get(r["workload"], (r["workload"], ""))
        native_row = r["jit"] == "native"
        tag = (f'<span class="tag {"native" if native_row else "vm"}"><i></i>'
               f'{"native JIT" if native_row else "VM fallback"}</span>')
        trows.append(
            f'<tr><td><span class="wname">{esc(name)}</span>'
            f'<span class="wdesc">{esc(desc)}</span></td>'
            f'<td class="num hero">{fmt_ns(r["bloomx_ns"])}</td>'
            f'<td class="num">{fmt_ns(r.get("c_ns"))}</td>'
            f'<td class="num">{fmt_ns(r.get("bun_ns"))}</td>'
            f'<td class="num">{fmt_ns(r.get("python_ns"))}</td>'
            f'<td>{tag}</td>'
            f'<td><span class="parity">{parity_marks(r)}</span><br>'
            f'<span class="mono">checksum {esc(r["bloomx_checksum"])}</span></td></tr>')

    # Stress section
    stress_html = ""
    if stress:
        srows = []
        for s in stress:
            c = fmt_ns(s["c_ns"]) if s.get("c_ns") is not None else "n/a"
            bun = fmt_ns(s["bun_ns"]) if s.get("bun_ns") is not None else "n/a"
            ratio = f'{s["ratio"]:.2f}x' if s.get("ratio") is not None else "BloomX only"
            srows.append(
                f'<tr><td><span class="wname" style="font-family:{MONO};font-size:12px;font-weight:400">'
                f'{esc(s["workload"])}</span></td>'
                f'<td class="num">{s["n"]:,}</td>'
                f'<td class="num hero">{fmt_ns(s["bloomx_ns"])}</td>'
                f'<td class="num">{c}</td><td class="num">{bun}</td>'
                f'<td class="num">{ratio}</td></tr>')
        stress_html = f"""
<figure id="stress">
  <div class="fig-head"><h2>The stress scan, measured against C</h2>
    <span class="fig-no">figure 03 / 08 workloads</span></div>
  <p class="fig-deck">Eight heavier loops from <code>tools/stressbench/run.sh</code>. Each stem grows
  from zero to BloomX's time as a multiple of the direct C baseline; the dashed line at 1× is
  parity with C. Rows without a C counterpart (<code>errors</code>, <code>list_mem</code>) are in the table only.</p>
  <div class="chart-scroll">{svg_stress_stems(stress)}</div>
  <div class="table-wrap"><table>
    <thead><tr><th>Stress workload</th><th class="num">N</th><th class="num">BloomX ns/i</th>
    <th class="num">C ns/i</th><th class="num">Bun ns/i</th><th class="num">BloomX / C</th></tr></thead>
    <tbody>{"".join(srows)}</tbody></table></div>
</figure>"""

    vm_section = ""
    if vm:
        vm_section = (
            '<figure><div class="fig-head"><h2>Paths that stayed on the VM</h2>'
            '<span class="fig-no">declined sites</span></div>'
            '<p class="fig-deck">These rows declined native compilation and ran on the bytecode VM; '
            'they are listed for completeness and included in the totals.</p></figure>')

    meta_bits = [
        meta.get("date", ""),
        meta.get("cpu", ""),
        f'{meta.get("cores", "?")} cores',
        f'N = {int(meta.get("n", "0")):,} iterations',
        f'best of {meta.get("reps", "?")} runs',
        meta.get("compiler", ""),
        meta.get("python", ""),
        f'bun {meta.get("bun", "")}'.strip(),
    ]
    meta_html = "\n".join(f'<span>{esc(x)}</span>' for x in meta_bits if x)

    doc = f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>BloomX Gate 2 — FFI benchmark report</title>
<style>{CSS}</style>
</head>
<body>
<div class="page">

<header class="masthead">
  <div>
    <h1><span class="brand">BloomX</span> Gate 2 <em>FFI benchmark</em></h1>
    <p class="deck">Eleven foreign-call workloads timed inside their own loops:
    BloomX's native JIT beside a direct C call, Python ctypes and Bun's bun:ffi,
    all calling the same helper library. Every checksum has to agree.</p>
  </div>
  <div class="mast-art">{mast_art()}</div>
</header>

<div class="metastrip">
{meta_html}
</div>

{ledger}

<figure id="bridge-plot">
  <div class="fig-head"><h2>Four doors into the same C function</h2>
    <span class="fig-no">figure 01 / Gate 2 paths</span></div>
  <p class="fig-deck">Nanoseconds per iteration on a log ruler. Each workload sits on its own
  line with four marks: C direct call, BloomX's native JIT, Bun bun:ffi and Python ctypes.
  To the right, BloomX's time in nanoseconds and its time as a fraction of each bridge
  (below 1.00× means BloomX is faster). Hover a row for exact values.</p>
  <div class="legend">{legend_html(rows)}</div>
  <div class="chart-scroll">{svg_bridge_plot(rows)}</div>
  <figcaption>The C baseline calls the helper code directly without any bridge, so it is a lower
  bound rather than a like-for-like competitor. Python and Bun run the loop in their own
  interpreters, so their timings include loop overhead; BloomX's native rows execute the loop
  itself as generated machine code.</figcaption>
</figure>

<figure id="speedup-garden">
  <div class="fig-head"><h2>How far the bloom reaches</h2>
    <span class="fig-no">figure 02 / speedup vs bridges</span></div>
  <p class="fig-deck">Each row carries two stems: how many times faster BloomX is than
  Python ctypes (<span style="color:var(--py);font-weight:700">cobalt</span>) and than Bun bun:ffi
  (<span style="color:var(--bun);font-weight:700">orchid</span>), on a log scale. The dashed
  line marks 1× — same speed. A hollow mark left of the line means the bridge was faster;
  Bun has no errno accessor, so its two errno rows are blank.</p>
  <div class="chart-scroll">{svg_speedup_garden(rows)}</div>
  <figcaption>Speedup = bridge time ÷ BloomX time; higher is better for BloomX. Both axes use the
  same measured ns per iteration as figure 01.</figcaption>
</figure>

{stress_html}
{vm_section}

<figure id="table">
  <div class="fig-head"><h2>All the numbers</h2>
    <span class="fig-no">table 01 / raw results</span></div>
  <div class="table-wrap"><table>
    <thead><tr><th>Workload</th><th class="num">BloomX ns/i</th><th class="num">C ns/i</th>
    <th class="num">Bun ns/i</th><th class="num">Python ns/i</th><th>JIT state</th>
    <th>Checksum parity</th></tr></thead>
    <tbody>
{chr(10).join(trows)}
    </tbody></table></div>
</figure>

<section class="notes-grid">
  <div>
    <h2>Method &amp; notes</h2>
    <ul>
      <li>Only the measured loop is timed, using each driver's own monotonic clock
      (<code>time()</code> in BloomX, <code>clock_gettime(CLOCK_MONOTONIC)</code> in C,
      <code>perf_counter</code> in Python, <code>performance.now()</code> in Bun). The best run
      over <strong>{esc(meta.get("reps", "?"))}</strong> repetitions is reported.</li>
      <li>All drivers call the same helper functions in <code>g2lib.so</code>. Python ctypes copies
      returned C strings to Python <code>bytes</code>; Bun converts them to JS strings. Bun has no
      C <code>errno</code> accessor, so the two errno rows are n/a for Bun.</li>
      <li>JIT state comes from running each workload with <code>BLOOMX_JIT_LOOP_STATS=1</code> and
      <code>BLOOMX_JIT_FUNC_STATS=1</code>. Gate 4 (Commits 3 and 4) compiles <code>str</code>
      arguments and returns, <code>none</code> returns and <code>ffi.errno()</code> natively in
      loops and straight-line function bodies; unsupported shapes still decline to the VM.</li>
      <li>Every checksum must match between BloomX and each other language that ran the workload;
      the runner exits non-zero on a mismatch.</li>
      <li>Stress numbers come from <code>tools/stressbench/run.sh</code> at its own default N per
      workload (best of {esc(meta.get("stress_reps", "?"))} runs). That runner checks each driver
      produced output but does not compare checksums across languages; the Gate 2 harness above does.</li>
    </ul>
  </div>
  <aside class="sidenote">
    <p><b>Reading the blooms.</b> A six-petal bloom is BloomX, a hollow ring is the C direct
    call, a triangle is Bun, a diamond is Python. The bloom's colour tells the JIT state:
    vermilion for native machine code, amber for a VM fallback.</p>
    <p><b>Machine.</b> {esc(meta.get("cpu", "unknown CPU"))}, {esc(meta.get("cores", "?"))} cores,
    {esc(meta.get("compiler", "unknown compiler"))}.</p>
    <p><b>Reproduce.</b> Run <code>make bench-gate2</code> from the repository root; this page is
    regenerated from <code>docs/archive/ffi/gate2_bench_results.json</code>.</p>
  </aside>
</section>

<footer>
  <span>BloomX FFI benchmark · generated by tools/gate2bench/run.sh</span>
  <span>raw numbers: docs/archive/ffi/gate2_bench_results.json</span>
</footer>
</div>
</body>
</html>
"""
    return doc


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rows")
    ap.add_argument("--stress", default="")
    ap.add_argument("--meta", default="")
    ap.add_argument("--from-json", default="")
    ap.add_argument("--html", required=True)
    ap.add_argument("--json", default="")
    args = ap.parse_args()

    if args.from_json:
        with open(args.from_json, encoding="utf-8") as f:
            data = json.load(f)
        rows = data.get("gate2", [])
        stress = data.get("stress", [])
        meta = data.get("meta", {})
    else:
        if not args.rows:
            ap.error("--rows is required unless --from-json is given")
        rows = parse_rows(args.rows)
        stress = parse_stress(args.stress)
        meta = parse_meta(args.meta)

    doc = build_html(rows, stress, meta)
    with open(args.html, "w", encoding="utf-8") as f:
        f.write(doc)
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump({"meta": meta, "gate2": rows, "stress": stress}, f, indent=2)


if __name__ == "__main__":
    main()
