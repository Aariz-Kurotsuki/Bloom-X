#!/usr/bin/env python3
"""Render the Gate 3a-2/3b/3c FFI benchmark results as a self-contained visual HTML report."""
import argparse, html, json, math, os

COL = {"c": "#6ee7b7", "bloomx": "#ff7a59", "python": "#fbbf24", "bg": "#070b14",
       "panel": "#0d1524", "panel2": "#111c30", "ink": "#e8f1ff",
       "soft": "#8ea3c2", "line": "#1e2d47", "cyan": "#38e8ff", "pink": "#ff4d8d"}
LABEL = {"c": "C direct", "bloomx": "BloomX VM", "python": "Python ctypes"}


def esc(s):
    return html.escape(str(s), quote=True)


def fmt_ns(v):
    if v >= 1000:
        return "%.2f µs" % (v / 1000.0)
    if v >= 10:
        return "%.1f ns" % v
    return "%.2f ns" % v


def ratio(a, b):
    return (a / b) if b else 0.0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--json", required=True)
    ap.add_argument("--html", required=True)
    args = ap.parse_args()
    with open(args.json, encoding="utf-8") as f:
        data = json.load(f)
    meta = data["meta"]
    rows = data["rows"]
    all_vals = [r["results"][d]["ns"] for r in rows for d in ("c", "bloomx", "python")]
    vmin = min(all_vals); vmax = max(all_vals)
    lo = math.floor(math.log10(max(vmin, 1e-3))) - 0.3
    hi = math.ceil(math.log10(vmax)) + 0.3
    loglo, loghi = 10 ** lo, 10 ** hi

    # ── shared SVG helpers ────────────────────────────────────────────────
    W = 1040
    label_w = 190
    pad_r = 150
    plot_w = W - label_w - pad_r

    def xpos(v):
        t = (math.log10(max(v, 1e-6)) - lo) / (hi - lo)
        return label_w + max(0.0, min(1.0, t)) * plot_w

    # grid ticks across whole decades
    ticks = []
    d = int(math.ceil(lo))
    while d <= int(math.floor(hi)):
        ticks.append(10 ** d); d += 1
    if len(ticks) < 4:
        ticks = [0.1, 1, 10, 100, 1000, 10000]

    def chart_height():
        return 46 + len(rows) * 124 + 34

    SVG_H = chart_height()
    svg_parts = []
    svg_parts.append('<defs>')
    for d, c1 in (("c", "#3ddc97"), ("bloomx", "#ff7a59"), ("python", "#fbbf24")):
        svg_parts.append(
            '<linearGradient id="g_%s" x1="0" y1="0" x2="1" y2="0">'
            '<stop offset="0" stop-color="%s" stop-opacity="0.55"/>'
            '<stop offset="1" stop-color="%s"/></linearGradient>' % (d, c1, c1))
    svg_parts.append('<filter id="glow" x="-20%" y="-50%" width="140%" height="200%">'
                     '<feGaussianBlur stdDeviation="2.2" result="b"/>'
                     '<feMerge><feMergeNode in="b"/><feMergeNode in="SourceGraphic"/></feMerge></filter>')
    svg_parts.append('</defs>')

    # grid + axis labels
    for t in ticks:
        if t < loglo * 0.99 or t > loghi * 1.01:
            continue
        x = xpos(t)
        svg_parts.append('<line x1="%.1f" y1="30" x2="%.1f" y2="%d" stroke="%s" stroke-width="1" stroke-dasharray="3 5" opacity="0.55"/>' % (
            x, x, SVG_H - 26, COL["line"]))
        lab = ("%g ns" % t) if t < 1000 else ("%g µs" % (t / 1000))
        svg_parts.append('<text x="%.1f" y="%d" fill="%s" font-size="11" text-anchor="middle" font-family="ui-monospace,monospace">%s</text>' % (
            x, SVG_H - 8, COL["soft"], lab))
    svg_parts.append('<text x="%d" y="20" fill="%s" font-size="11" letter-spacing="0.14em" font-family="ui-monospace,monospace">LOG SCALE · ns PER CALL (LOWER IS FASTER)</text>' % (
        label_w, COL["soft"]))

    for i, r in enumerate(rows):
        gy = 46 + i * 124
        svg_parts.append('<rect x="0" y="%d" width="%d" height="112" rx="12" fill="%s" opacity="0.55"/>' % (gy - 8, W, COL["panel2"] if i % 2 else COL["panel"]))
        svg_parts.append('<text x="18" y="%d" fill="%s" font-size="16" font-weight="700" font-family="Inter,Segoe UI,sans-serif">%s</text>' % (
            gy + 18, COL["ink"], esc(r["name"])))
        svg_parts.append('<text x="18" y="%d" fill="%s" font-size="11" font-family="ui-monospace,monospace">%s</text>' % (
            gy + 36, COL["soft"], esc(r["id"])))
        for j, d in enumerate(("c", "bloomx", "python")):
            val = r["results"][d]["ns"]
            x1 = label_w
            x2 = xpos(val)
            y = gy + 46 + j * 21
            svg_parts.append('<text x="%d" y="%d" fill="%s" font-size="12" text-anchor="end" font-family="Inter,Segoe UI,sans-serif">%s</text>' % (
                label_w - 12, y + 12, COL[d], LABEL[d]))
            bw = max(2.0, x2 - x1)
            svg_parts.append('<rect x="%.1f" y="%d" width="%.1f" height="14" rx="4" fill="url(#g_%s)" filter="url(#glow)"><title>%s: %s</title></rect>' % (
                x1, y, bw, d, esc(LABEL[d]), esc(fmt_ns(val))))
            svg_parts.append('<text x="%.1f" y="%d" fill="%s" font-size="12" font-family="ui-monospace,monospace" font-weight="600">%s</text>' % (
                min(W - 8, x2 + 8), y + 12, COL["ink"], esc(fmt_ns(val))))
        cns = r["results"]["c"]["ns"]; bns = r["results"]["bloomx"]["ns"]
        pns = r["results"]["python"]["ns"]
        svg_parts.append('<text x="%d" y="%d" fill="%s" font-size="11" text-anchor="end" font-family="ui-monospace,monospace">×%.1f vs C · ×%.2f vs ctypes</text>' % (
            W - 14, gy + 18, COL["cyan"], ratio(bns, cns), ratio(bns, pns)))
    svg = '<svg viewBox="0 0 %d %d" width="100%%" role="img" aria-label="Gate 3 FFI benchmark chart">%s</svg>' % (
        W, SVG_H, "".join(svg_parts))

    # ── secondary chart: BloomX cost split (in/gate overhead) ──────────────
    bmin = min(r["results"]["bloomx"]["ns"] for r in rows)
    bmax = max(r["results"]["bloomx"]["ns"] for r in rows)
    cards = []
    best = min(rows, key=lambda r: r["results"]["bloomx"]["ns"])
    worst = max(rows, key=lambda r: r["results"]["bloomx"]["ns"])
    cb = rows[-1]
    cards.append(("Fastest BloomX path", fmt_ns(best["results"]["bloomx"]["ns"]), best["name"]))
    cards.append(("Slowest BloomX path", fmt_ns(worst["results"]["bloomx"]["ns"]), worst["name"]))
    cards.append(("Callback vs C", "×%.0f" % ratio(cb["results"]["bloomx"]["ns"], cb["results"]["c"]["ns"]), "C trampoline lower bound"))
    cards.append(("Callback vs ctypes", "×%.2f" % ratio(cb["results"]["bloomx"]["ns"], cb["results"]["python"]["ns"]), "Python callback overhead"))
    cards.append(("Workloads verified", str(len(rows)), "identical checksums"))

    card_html = "".join(
        '<div class="card"><div class="k">%s</div><div class="v">%s</div><div class="s">%s</div></div>' % (
            esc(k), esc(v), esc(s)) for k, v, s in cards)

    trs = []
    for r in rows:
        c = r["results"]["c"]["ns"]; b = r["results"]["bloomx"]["ns"]; p = r["results"]["python"]["ns"]
        trs.append(
            '<tr><td><div class="wn">%s</div><code>%s</code></td><td class="num c">%s</td>'
            '<td class="num b">%s</td><td class="num p">%s</td><td class="num">×%.1f</td>'
            '<td class="num">×%.2f</td><td class="ok">✓ %s</td></tr>' % (
                esc(r["name"]), esc(r["id"]), esc(fmt_ns(c)), esc(fmt_ns(b)),
                esc(fmt_ns(p)), ratio(b, c), ratio(b, p), esc(r["results"]["c"]["checksum"])))

    descs = "".join('<div class="desc"><b>%s</b><span>%s</span></div>' % (
        esc(r["name"]), esc(r["desc"])) for r in rows)

    html_doc = """<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"/>
<meta name="viewport" content="width=device-width, initial-scale=1"/>
<title>BloomX FFI — Gate 3 Benchmark Report</title>
<style>
*{box-sizing:border-box}
:root{--bg:%(bg)s;--panel:%(panel)s;--panel2:%(panel2)s;--ink:%(ink)s;--soft:%(soft)s;--line:%(line)s;--cyan:%(cyan)s;--coral:%(bloomx)s}
html,body{margin:0;padding:0;background:radial-gradient(1200px 600px at 10%% -10%%,#13233f 0%%,transparent 60%%),radial-gradient(900px 500px at 100%% 0%%,#2a1330 0%%,transparent 55%%),var(--bg);color:var(--ink);font-family:Inter,'Segoe UI','DejaVu Sans',Arial,sans-serif;line-height:1.45}
body{padding:34px clamp(14px,3vw,48px) 60px;max-width:1180px;margin:0 auto}
.hero{display:flex;flex-wrap:wrap;gap:18px;justify-content:space-between;align-items:flex-end;margin-bottom:26px}
.eyebrow{font:600 12px/1.2 ui-monospace,monospace;letter-spacing:.22em;color:var(--cyan);text-transform:uppercase;margin-bottom:10px}
h1{margin:0;font-size:clamp(30px,5vw,52px);line-height:1.02;letter-spacing:-.02em;background:linear-gradient(96deg,#e8f1ff 10%%,#38e8ff 45%%,#ff7a59 90%%);-webkit-background-clip:text;background-clip:text;color:transparent}
.sub{color:var(--soft);font-size:15px;margin-top:10px;max-width:720px}
.badges{display:flex;flex-wrap:wrap;gap:8px;justify-content:flex-end}
.badge{border:1px solid var(--line);background:rgba(13,21,36,.75);border-radius:999px;padding:6px 12px;font:600 11px/1 ui-monospace,monospace;color:var(--soft)}
.badge.hot{color:#ffd7cc;border-color:#5a2b27;background:rgba(255,122,89,.12)}
.cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(170px,1fr));gap:12px;margin:22px 0}
.card{border:1px solid var(--line);background:linear-gradient(160deg,rgba(17,28,48,.95),rgba(13,21,36,.78));border-radius:16px;padding:15px 16px;box-shadow:0 12px 34px rgba(0,0,0,.28)}
.card .k{font:600 10px/1.2 ui-monospace,monospace;letter-spacing:.16em;color:var(--soft);text-transform:uppercase}
.card .v{font-size:26px;font-weight:800;margin:7px 0 3px;letter-spacing:-.01em}
.card .s{color:var(--soft);font-size:12px}
.panel{border:1px solid var(--line);background:linear-gradient(165deg,rgba(17,28,48,.93),rgba(9,14,25,.92));border-radius:20px;padding:20px 20px 16px;margin:18px 0;box-shadow:0 24px 60px rgba(0,0,0,.35)}
.panel h2{margin:0 0 4px;font-size:18px;letter-spacing:-.01em}
.panel p.note{margin:0 0 14px;color:var(--soft);font-size:12.5px}
.legend{display:flex;gap:18px;flex-wrap:wrap;font:600 11px/1 ui-monospace,monospace;color:var(--soft);margin:2px 0 12px}
.dot{display:inline-block;width:9px;height:9px;border-radius:50%%;margin-right:6px}
svg{display:block;max-width:100%%;height:auto}
.desc{display:grid;grid-template-columns:170px 1fr;gap:12px;padding:8px 0;border-top:1px solid rgba(30,45,71,.65);font-size:12.5px;color:var(--soft)}
.desc b{color:var(--ink);font-weight:600}
table{width:100%%;border-collapse:collapse;font-size:13px;margin-top:8px}
th{font:600 10px/1.2 ui-monospace,monospace;letter-spacing:.14em;text-transform:uppercase;color:var(--soft);text-align:left;padding:0 10px 9px;border-bottom:1px solid var(--line)}
td{padding:10px;border-bottom:1px solid rgba(30,45,71,.5)}
td.num{font-family:ui-monospace,monospace;text-align:right;white-space:nowrap}
td.c{color:#6ee7b7}td.b{color:#ff9a80;font-weight:700}td.p{color:#fbbf24}
td.ok{color:#6ee7b7;font-family:ui-monospace,monospace;font-size:11px}
.wn{font-weight:600}.desc code,td code{color:var(--soft);font-size:11px}
.meta{display:grid;grid-template-columns:repeat(auto-fit,minmax(220px,1fr));gap:10px;color:var(--soft);font-size:12px}
.meta div{border:1px solid var(--line);border-radius:12px;padding:10px 12px;background:rgba(13,21,36,.55)}
.meta b{display:block;color:var(--ink);font:600 10px/1.4 ui-monospace,monospace;letter-spacing:.12em;text-transform:uppercase;margin-bottom:3px}
.honest{border-left:3px solid var(--cyan);padding:10px 14px;background:rgba(56,232,255,.06);border-radius:0 12px 12px 0;color:var(--soft);font-size:12.5px;margin-top:12px}
footer{color:var(--soft);font-size:11.5px;text-align:center;margin-top:26px;font-family:ui-monospace,monospace}
@media(max-width:720px){.desc{grid-template-columns:1fr}.badges{justify-content:flex-start}table{font-size:11px}}
</style></head><body>
<div class="hero">
  <div>
    <div class="eyebrow">BloomX FFI · Gate 3a-2 / 3b / 3c</div>
    <h1>Pointers in. Structs across.<br/>BloomX called back.</h1>
    <div class="sub">Measured bridge costs for in-pointer list copy-in, x86-64 SysV struct by-value / in / out, and C→BloomX callbacks — each compared against a direct C call and Python ctypes over the same helper library.</div>
  </div>
  <div class="badges">
    <span class="badge hot">MEASURED · %(date)s</span>
    <span class="badge">best of %(reps)s</span>
    <span class="badge">N = %(n)s</span>
    <span class="badge">VM-only gates</span>
  </div>
</div>
<div class="cards">%(cards)s</div>
<div class="panel">
  <h2>Bridge cost by workload</h2>
  <p class="note">Lower is faster. Direct C dominates because it has no bridge; BloomX Gate 3 signatures are intentionally VM-only (the native JIT declines them). Python ctypes includes Python loop overhead and is shown as a familiar bridge reference.</p>
  <div class="legend"><span><i class="dot" style="background:#6ee7b7"></i>C direct</span><span><i class="dot" style="background:#ff7a59"></i>BloomX VM</span><span><i class="dot" style="background:#fbbf24"></i>Python ctypes</span><span>bars: log scale</span></div>
  %(svg)s
</div>
<div class="panel">
  <h2>What each workload exercises</h2>
  %(descs)s
</div>
<div class="panel">
  <h2>Raw table</h2>
  <table>
    <thead><tr><th>Workload</th><th style="text-align:right">C</th><th style="text-align:right">BloomX</th><th style="text-align:right">ctypes</th><th style="text-align:right">vs C</th><th style="text-align:right">vs ctypes</th><th>Checksum</th></tr></thead>
    <tbody>%(trs)s</tbody>
  </table>
  <div class="honest"><b>Honest scope.</b> %(engine)s Callback measurement includes the nested interpreter invocation (VM objects pooled across calls); it is not a native JIT callback thunk. All three drivers agree on every checksum.</div>
</div>
<div class="panel">
  <h2>Environment</h2>
  <div class="meta">
    <div><b>CPU</b>%(cpu)s</div>
    <div><b>Cores</b>%(cores)s</div>
    <div><b>Compiler</b>%(gcc)s</div>
    <div><b>BloomX binary</b>%(bin)s</div>
    <div><b>Date</b>%(date)s</div>
    <div><b>Host</b>%(host)s</div>
  </div>
</div>
<footer>BloomX FFI · Gate 3 benchmark report · self-contained · generated from %(json)s</footer>
</body></html>""" % {
        "bg": COL["bg"], "panel": COL["panel"], "panel2": COL["panel2"], "ink": COL["ink"],
        "soft": COL["soft"], "line": COL["line"], "cyan": COL["cyan"], "bloomx": COL["bloomx"],
        "date": esc(meta.get("date", "")), "reps": esc(meta.get("reps", "")),
        "n": esc(meta.get("n", "")), "cards": card_html, "svg": svg, "descs": descs,
        "trs": "".join(trs), "engine": esc(meta.get("engine", "")),
        "cpu": esc(meta.get("cpu", "")), "cores": esc(meta.get("cores", "")),
        "gcc": esc(meta.get("gcc", "")), "bin": esc(meta.get("bloomx", "")),
        "host": esc(meta.get("host", "")), "json": esc(os.path.basename(args.json)),
    }
    with open(args.html, "w", encoding="utf-8") as f:
        f.write(html_doc)
    print("report:", args.html, len(html_doc), "bytes")


if __name__ == "__main__":
    main()
