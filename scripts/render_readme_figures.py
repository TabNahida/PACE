#!/usr/bin/env python3
"""Render the README's banner, headline numbers and comparison chart as SVG, from raw benchmark results.

The headline cards use the macOS baseline. The comparison chart and the TCP latency figure use the Linux peer
campaign. A separate panel compares two paced builds on Linux. All displayed rates are medians
from the same host and workload within a group.
    python3 scripts/render_readme_figures.py            # regenerate docs/assets/readme/
    python3 scripts/render_readme_figures.py --check    # check figures and README versions
"""

import argparse
import csv
import json
import statistics
import sys
from datetime import datetime
from html import escape
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RESULTS = ROOT / "benchmarks/results/perf-2026-12-macos-arm64"
COMPARISONS = ROOT / "benchmarks/results/external-peers-2026-12"
PACED = ROOT / "benchmarks/results/paced-1.3.2-linux"
OUTPUT = ROOT / "docs/assets/readme"
READMES = (ROOT / "README.md", ROOT / "README.zh.md")

FONT = "-apple-system, BlinkMacSystemFont, 'Segoe UI', 'Noto Sans', Helvetica, Arial, sans-serif"
MONO = "ui-monospace, SFMono-Regular, 'SF Mono', Menlo, Consolas, 'Liberation Mono', monospace"

THEMES = {
    "light": {
        "text": "#1f2328", "muted": "#59636e", "faint": "#818b98", "card": "#ffffff", "border": "#d1d9e0",
        "accent": "#0f766e", "accent_soft": "#ccfbf1", "bar": "#0f766e", "other": "#b7c0ca", "grid": "#eef1f4",
        "banner_top": "#f0fdfa", "banner_bottom": "#ffffff", "layer": ["#0f766e", "#14897f", "#2aa396", "#5cbdb0"],
        "layer_text": "#ffffff",
    },
    "dark": {
        "text": "#e6edf3", "muted": "#9198a1", "faint": "#6e7681", "card": "#151b23", "border": "#3d444d",
        "accent": "#2dd4bf", "accent_soft": "#0d3a36", "bar": "#2dd4bf", "other": "#4a535d", "grid": "#212830",
        "banner_top": "#0b2a28", "banner_bottom": "#0d1117", "layer": ["#115e59", "#0f766e", "#14897f", "#1aa395"],
        "layer_text": "#e6edf3",
    },
}


# -- data ---------------------------------------------------------------------------------------------------------

def load_jsonl(path):
    return [json.loads(line) for line in path.read_text().splitlines() if line.strip()]


def median_of(records, workload, key):
    values = [row["record"][key] for row in records if row["workload"] == workload]
    if not values:
        sys.exit(f"{workload!r} / {key} missing from the results")
    return statistics.median(values)


def tcp_measurements(directory):
    summary = json.loads((directory / "tcp-echo/summary.json").read_text())
    configuration = load_jsonl(directory / "tcp-echo/raw.jsonl")[0]
    return {
        "tcp": {row["backend"]: {"rps": row["median_requests_per_second"], "p50": row["median_p50_us"],
                                 "p99": row["median_p99_us"]} for row in summary},
        "tcp_connections": configuration["connections"],
        "tcp_payload": configuration["payload_bytes"],
        "tcp_server_threads": configuration["server_threads"],
    }


def campaign_info():
    raw = COMPARISONS / "raw"
    manifest = json.loads((raw / "http/manifest-h1.json").read_text())
    start = (raw / "status").read_text().splitlines()[0].split()[2]
    return manifest["options"]["commit"][:8], datetime.fromisoformat(start.replace("Z", "+00:00")).date()


def campaign_summary(suite):
    with (COMPARISONS / "raw" / suite / "summary.csv").open() as stream:
        return {(row["case"], row["peer"], row["metric"]): row for row in csv.DictReader(stream)}


def linux_echo():
    rows = campaign_summary("tcp")
    case = "tcp-8-64"
    keys = {"rps": "requests_per_s", "p50": "p50_us", "p99": "p99_us"}
    peers = ("pace", "asio", "libuv", "tokio", "go")
    version, date = campaign_info()
    return {
        "tcp": {peer: {k: float(rows[case, peer, metric]["median"]) for k, metric in keys.items()} for peer in peers},
        "tcp_connections": 8, "tcp_payload": 64, "tcp_server_threads": 1,
        "version": version, "date": date, "host": "Intel Xeon E5-2683 v4 guest", "system": "Debian 13 · epoll",
        "trials": rows[case, "pace", "requests_per_s"]["trials"],
    }


def measurements():
    manifest = json.loads((RESULTS / "manifest.json").read_text())
    measured = datetime.fromisoformat(manifest["measured_at"])
    version = manifest["source"]["describe"].lstrip("v")
    host = manifest["label"].split(",")[0]
    systems = ("macOS", "Linux", "Ubuntu", "Debian", "Fedora", "FreeBSD", "Windows")
    parts = [part.strip() for part in manifest["label"].split(",")]
    system = next((part for part in parts if part.startswith(systems)), manifest["host"]["platform"])

    components = json.loads((RESULTS / "components.json").read_text())
    yields = [run["ns_per_operation"] for run in components["runs"] if run["component"] == "yield"]

    websocket = load_jsonl(RESULTS / "raw/websocket.jsonl")
    return {
        "version": version,
        "date": measured.strftime("%Y-%m-%d"),
        "host": host,
        "system": system,
        "trials": manifest["repeats"],
        "yield_ns": statistics.median(yields),
        **tcp_measurements(RESULTS),
        "ws_rps": median_of(websocket, "64 B", "roundtrips_per_second"),
        "ws_p50": median_of(websocket, "64 B", "p50_us"),
    }


def comparisons():
    """Selected rate comparisons. Check the lead against every measured peer before shortening a group."""
    suites = {suite: campaign_summary(suite) for suite in ("tcp", "ws", "http", "h3", "tls")}
    preferred = {"nginx": "nginx", "h2o": "H2O", "openssl": "OpenSSL", "rustls": "rustls", "uws": "uWebSockets",
                 "tokio": "Tokio", "hyper": "hyper", "go": "Go", "asio": "Asio", "libuv": "libuv", "beast": "Beast",
                 "gorilla": "gorilla/ws", "tungstenite": "tokio-tungstenite", "ws": "ws", "ngtcp2": "ngtcp2",
                 "quiche": "quiche", "quinn": "quinn", "msquic": "MsQuic"}
    groups = []
    trial_counts = set()

    def rate(suite, case, title, detail, *, also=(), count=2, build="pace"):
        metric = "handshakes_per_s" if suite == "tls" else "requests_per_s"
        values = {peer: float(row["median"]) for (key, peer, m), row in suites[suite].items()
                  if key == case and m == metric}
        # The TLS suite has two PACE builds. Only the named one is drawn, and neither is a peer.
        pace = values.pop(build)
        values = {peer: value for peer, value in values.items() if not peer.startswith("pace")}
        fastest = max(values, key=values.get)
        if pace <= values[fastest]:
            return
        others = [p for p in dict.fromkeys((fastest, *also, *preferred)) if p in values]
        shown = sorted(others[:count], key=values.get, reverse=True)
        bars = [("PACE", pace), *((preferred[p], values[p]) for p in shown)]
        trial_counts.update(int(suites[suite][case, p, metric]["trials"]) for p in [build, *others[:count]])
        groups.append((title, detail, "handshakes/s" if suite == "tls" else "req/s", bars))

    records = json.loads((COMPARISONS / "raw/gateway.json").read_text())["summaries"]
    gateway = {(r["scenario"], r["workers"], r["backend"]): r["requests_per_second"] for r in records}

    def gateway_rate(case, workers, title):
        backend = max(("epoll", "io_uring"), key=lambda b: gateway[case, workers, b]["median"])
        pace, nginx = gateway[case, workers, backend], gateway[case, workers, "nginx"]
        if pace["median"] > nginx["median"]:
            trial_counts.update((pace["samples"], nginx["samples"]))
            groups.append((title, f"{workers}W · {backend}", "req/s", [("PACE", pace["median"]), ("nginx", nginx["median"])]))

    rate("ws", "ws-1-64", "WebSocket", "1 conn · 64 B")
    rate("ws", "ws-8-64", "WebSocket", "8 conn · 64 B")
    rate("ws", "ws-1-16384", "WebSocket", "1 conn · 16 KiB")
    rate("tcp", "tcp-8-64", "TCP echo", "8 conn · 64 B", also=("tokio", "asio"))
    # rustls runs on aws-lc-rs, so the TLS group draws the PACE build on AWS-LC and says so beside the title.
    rate("tls", "13-X25519-rsa-resumed", "TLS 1.3 resumed", "X25519 · AWS-LC", also=("openssl",), build="pace-aws")
    rate("http", "h1-1-4096", "HTTP/1.1", "1W · 4 KiB")
    rate("http", "h1-4-64", "HTTP/1.1", "4W · 64 B", also=("nginx", "go"), count=3)
    rate("http", "h1-tls-4-4096", "HTTP/1.1 TLS", "4W · 4 KiB", also=("h2o",))
    gateway_rate("static_cached", 4, "Cached files")
    gateway_rate("proxy", 1, "Reverse proxy")
    rate("http", "h2-1-64", "HTTP/2", "1W · 64 B", also=("hyper",))
    rate("http", "h2-4-64", "HTTP/2", "4W · 64 B", also=("nginx", "go"), count=3)
    rate("http", "h2-tls-4-4096", "HTTP/2 TLS", "4W · 4 KiB")
    rate("h3", "h3-1-4096", "HTTP/3", "1W · 4 KiB", count=3)
    gateway_rate("static", 4, "Static files")
    gateway_rate("proxy_cached", 1, "Cached proxy")
    return groups, *campaign_info(), (min(trial_counts), max(trial_counts))


def provenance(data):
    return (f"PACE {data['version']} · {data['host']} · {data['system']} · {data['date']} · "
            f"median of {data['trials']} trials")


def thousands(value):
    return f"{value / 1000:.1f}k" if value < 100_000 else f"{value / 1000:.0f}k"


# -- svg helpers --------------------------------------------------------------------------------------------------

def svg(width, height, title, body):
    return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
            f'viewBox="0 0 {width} {height}" role="img" aria-label="{escape(title)}">\n'
            f"<title>{escape(title)}</title>\n{body}</svg>\n")


def text(x, y, content, size, color, weight=400, anchor="start", family=FONT, extra=""):
    return (f'<text x="{x}" y="{y}" font-family="{family}" font-size="{size}" font-weight="{weight}" '
            f'fill="{color}" text-anchor="{anchor}"{extra}>{escape(content)}</text>\n')


# -- figures ------------------------------------------------------------------------------------------------------

def banner(theme):
    t = THEMES[theme]
    width, height = 1280, 300
    body = [
        f'<defs><linearGradient id="bg" x1="0" y1="0" x2="0" y2="1">'
        f'<stop offset="0" stop-color="{t["banner_top"]}"/><stop offset="1" stop-color="{t["banner_bottom"]}"/>'
        f"</linearGradient></defs>\n",
        f'<rect width="{width}" height="{height}" rx="16" fill="url(#bg)"/>\n',
        f'<rect x="0.5" y="0.5" width="{width - 1}" height="{height - 1}" rx="16" fill="none" '
        f'stroke="{t["border"]}"/>\n',
        text(72, 138, "PACE", 92, t["text"], 800, extra=' letter-spacing="6"'),
        text(76, 186, "C++20 coroutine networking", 30, t["accent"], 600),
        text(76, 228, "From sockets to HTTP/3 — on one thread, a worker pool, or threads you own.", 20,
             t["muted"]),
    ]
    layers = [
        ("HTTP/1.1 · HTTP/2 · HTTP/3 · WebSocket", 3),
        ("TLS · DNS · QUIC", 2),
        ("TCP · UDP", 1),
        ("Runtime · tasks · timers · reactors", 0),
    ]
    x, y, w, h, gap = 760, 52, 448, 44, 10
    for index, (label, level) in enumerate(layers):
        top = y + index * (h + gap)
        body.append(f'<rect x="{x}" y="{top}" width="{w}" height="{h}" rx="10" fill="{t["layer"][level]}"/>\n')
        body.append(text(x + 20, top + 28, label, 17, t["layer_text"], 600))
        body.append(text(x + w - 18, top + 28, f"L{level}", 14, t["layer_text"], 500, "end", MONO,
                         ' opacity="0.75"'))
    return svg(width, height, "PACE — C++20 coroutine networking", "".join(body))


def cards(theme, data):
    t = THEMES[theme]
    width, height = 1280, 236
    entries = [
        ("Coroutine switch", f"{data['yield_ns']:.1f}", "ns", "yield and resume on one thread"),
        ("TCP echo", thousands(data["tcp"]["pace"]["rps"]), "req/s",
         f"{data['tcp_server_threads']} server thread · {data['tcp_connections']} connections · "
         f"{data['tcp_payload']} B"),
        ("WebSocket", thousands(data["ws_rps"]), "round trips/s", f"64 B messages · p50 {data['ws_p50']:.1f} µs"),
    ]
    gap, card_width, card_height = 24, (width - 2 * 24) / 3, 196
    body = []
    for index, (label, value, unit, detail) in enumerate(entries):
        x = index * (card_width + gap)
        body.append(f'<rect x="{x + 0.5:.1f}" y="0.5" width="{card_width - 1:.1f}" height="{card_height - 1}" '
                    f'rx="14" fill="{t["card"]}" stroke="{t["border"]}"/>\n')
        body.append(f'<rect x="{x + 28:.1f}" y="30" width="36" height="4" rx="2" fill="{t["accent"]}"/>\n')
        body.append(text(f"{x + 28:.1f}", 64, label.upper(), 15, t["muted"], 600, extra=' letter-spacing="1.5"'))
        body.append(f'<text x="{x + 28:.1f}" y="128" font-family="{FONT}" fill="{t["text"]}">'
                    f'<tspan font-size="58" font-weight="700">{escape(value)}</tspan>'
                    f'<tspan font-size="22" font-weight="500" fill="{t["muted"]}" dx="10">{escape(unit)}</tspan>'
                    f"</text>\n")
        body.append(text(f"{x + 28:.1f}", 166, detail, 16, t["muted"]))
    body.append(text(width / 2, height - 10, provenance(data), 14, t["faint"], anchor="middle"))
    title = f"PACE {data['version']}: " + "; ".join(f"{label} {value} {unit}"
                                                     for label, value, unit, _ in entries)
    return svg(width, height, title, "".join(body))


def tcp_chart(theme, data):
    t = THEMES[theme]
    width, height = 1280, 434
    rows = [("PACE", data["tcp"]["pace"], True), ("Asio", data["tcp"]["asio"], False),
            ("libuv", data["tcp"]["libuv"], False), ("Tokio", data["tcp"]["tokio"], False),
            ("Go", data["tcp"]["go"], False)]
    peak = max(row["rps"] for _, row, _ in rows)
    left, bar_left, bar_width, top, row_height = 40, 150, 760, 96, 52
    body = [
        f'<rect x="0.5" y="0.5" width="{width - 1}" height="{height - 1}" rx="14" fill="{t["card"]}" '
        f'stroke="{t["border"]}"/>\n',
        text(left, 50, "Linux epoll TCP echo throughput and latency", 24, t["text"], 700),
        text(left, 78, f"{data['tcp_server_threads']} server thread · {data['tcp_connections']} persistent "
                       f"connections · {data['tcp_payload']}-byte messages · one request in flight per connection",
             16, t["muted"]),
        text(1010, 78, "p50", 15, t["muted"], 600, "end"),
        text(1110, 78, "p99", 15, t["muted"], 600, "end"),
        text(1238, 78, "req/s", 15, t["muted"], 600, "end"),
    ]
    for step in range(1, 5):
        x = bar_left + bar_width * step / 4
        body.append(f'<line x1="{x:.1f}" y1="{top - 8}" x2="{x:.1f}" y2="{top + row_height * len(rows) - 12}" '
                    f'stroke="{t["grid"]}" stroke-width="1"/>\n')
    for index, (name, row, highlight) in enumerate(rows):
        y = top + index * row_height
        length = bar_width * row["rps"] / peak
        color = t["bar"] if highlight else t["other"]
        body.append(text(left, y + 25, name, 19, t["text"], 700 if highlight else 500))
        body.append(f'<rect x="{bar_left}" y="{y + 6}" width="{length:.1f}" height="28" rx="6" fill="{color}"/>\n')
        body.append(text(1010, y + 25, f"{row['p50']:.1f} µs", 17, t["text"], 500, "end", MONO))
        body.append(text(1110, y + 25, f"{row['p99']:.1f} µs", 17, t["text"], 500, "end", MONO))
        body.append(text(1238, y + 25, f"{row['rps']:,.0f}", 17, t["text"], 700 if highlight else 500, "end",
                         MONO))
    body.append(text(left, height - 28, provenance(data) + " · identical blocking clients for every library", 14,
                     t["faint"]))
    summary = "; ".join(f"{name} {row['rps']:,.0f} req/s, p50 {row['p50']:.1f} µs, p99 {row['p99']:.1f} µs"
                        for name, row, _ in rows)
    return svg(width, height, f"Linux epoll TCP echo, PACE {data['version']}: {summary}", "".join(body))


def compact(value):
    """A bar label with three significant digits: 1,081, 91.8k, 320k."""
    if value < 10_000:
        return f"{value:,.0f}"
    return f"{value / 1000:.1f}k" if value < 100_000 else f"{value / 1000:.0f}k"


def rate_labels(bars):
    labels = [compact(value) for _, value in bars]
    if labels[0] not in labels[1:]:
        return labels
    # A rounded tie would obscure a real lead. Display extra digits in this group only.
    for precision in range(1, 7):
        labels = [f"{value:,.{precision}f}" for _, value in bars]
        if labels[0] not in labels[1:]:
            return labels
    raise ValueError("chart values cannot be distinguished at the displayed precision")


def paced_rates():
    """Keep the longer epoll follow-up separate from the three paired trials."""
    with (PACED / "trials.csv").open() as stream:
        rows = [row for row in csv.DictReader(stream) if row["series"] == "bench"]
    rates = {}
    for row in rows:
        key = (row["workload"], row["backend"], row["version"])
        trials = rates.setdefault(key, {})
        trial, count, elapsed = int(row["trial"]), int(row["completed"]), float(row["elapsed_s"])
        if trial in trials or count <= 0 or int(row["errors"]) or not 3.9 <= elapsed <= 4.5:
            raise ValueError(f"invalid paced trial {key} / {trial}")
        trials[trial] = count / elapsed
    if len(rates) != 12 or any(set(group) != {1, 2, 3} for group in rates.values()):
        raise ValueError("paced comparison requires three trials per version, backend and workload")
    return {key: statistics.median(group.values()) for key, group in rates.items()}


def paced_panel(theme, rates):
    t = THEMES[theme]
    versions = ("1.3.1", "1.3.2-dev")
    body = [text(28, 40, "paced reverse proxy on Linux", 23, t["text"], 700),
            text(28, 66, "Median req/s · 4 pinned workers · 32 connections · 3 × 4 s · independent scales",
                 15, t["muted"])]
    for i, version in enumerate(versions):
        x = 1006 + i * 112
        body.append(f'<rect x="{x}" y="28" width="18" height="12" rx="3" '
                    f'fill="{t["bar"] if i else t["other"]}"/>\n')
        body.append(text(x + 26, 40, version, 16, t["text"], 600))
    labels = []
    for column, (case, title) in enumerate((("h2", "HTTP/2 TLS · 1 KiB response"),
                                          ("upload", "HTTP/1.1 · 1 MiB upload"),
                                          ("large", "HTTP/1.1 · 64 KiB response"))):
        x = 28 + column * 416
        body.append(text(x, 107, title, 18, t["text"], 700))
        peak = max(rate for (workload, _, _), rate in rates.items() if workload == case)
        for row, backend in enumerate(("io_uring", "epoll")):
            y = 144 + 58 * row
            pair = [rates[case, backend, version] for version in versions]
            body.append(text(x, y + 6, backend, 15, t["text"], 500, "start", MONO))
            for i, value in enumerate(pair):
                length = 165 * value / peak
                body.append(f'<rect x="{x+85}" y="{y-16+20*i}" width="{length:.2f}" height="13" rx="3" '
                            f'fill="{t["bar"] if i else t["other"]}"/>\n')
                body.append(text(x + 316, y - 4 + 20*i, f"{value:,.0f}", 15, t["text"],
                                 700 if i else 400, "end", MONO))
            delta = pair[1] / pair[0] - 1
            body.append(text(x + 391, y + 6, f"{delta:+.1%}", 16,
                             t["accent"] if delta >= 0 else t["text"], 700, "end", MONO))
            labels.append(f"{title} ({backend}) {pair[0]:,.0f} to {pair[1]:,.0f} req/s")
    return "".join(body), "paced 1.3.1 to 1.3.2-dev. " + ". ".join(labels)


def comparison_chart(theme, data, rates):
    groups, commit, date, trials = data
    middle = (len(groups) + 1) // 2
    lines = (groups[:middle], groups[middle:])
    t = THEMES[theme]
    width, height, margin = 1280, 620, 28
    body = [f'<rect x="0.5" y="0.5" width="{width-1}" height="{height-1}" rx="14" fill="{t["card"]}" '
            f'stroke="{t["border"]}"/>\n']

    def label(x, y, value, size, color, slot, weight=400, align="middle", mono=False):
        # Check each label against its slot with a monospace advance, which is wider than the sans-serif text.
        # Numbers stay monospace with a fixed advance, so the layout holds when a browser substitutes a font.
        extent = len(value) * size * 0.61
        if extent + 4 > slot:
            raise ValueError(f"chart label {value!r} needs {extent + 4:.1f}px in a {slot:.1f}px slot")
        extra = f' textLength="{extent:.2f}" lengthAdjust="spacingAndGlyphs"' if mono else ""
        body.append(text(f"{x:.2f}", f"{y:.2f}", value, size, color, weight, align, MONO if mono else FONT, extra))

    available = width - 2 * margin
    label(margin, 42, "Linux workloads where PACE led", 23, t["text"], available, 700, "start")
    units = "Requests/s or TLS handshakes/s" if any(unit == "handshakes/s" for _, _, unit, _ in groups) else "Requests/s"
    tls_note = " · TLS: PACE built with AWS-LC" if "handshakes" in units else ""
    label(margin, 68, f"{units} · independent scales · W = workers · gateway bodies = 4 KiB{tls_note}",
          15, t["muted"], available, align="start")
    for row, line in enumerate(lines):
        if not 6 <= len(line) <= 7 or sum(len(bars) for _, _, _, bars in line) > 20:
            raise ValueError("comparison chart requires 6–7 groups and at most 20 bars per row")
        base = 232 + row * 238
        widths = []
        for title, detail, _, bars in line:
            labels = rate_labels(bars)
            slots = [max(46, len(name) * 12 * .61 + 8, len(value_label) * 13 * .61 + 8)
                     for (name, _), value_label in zip(bars, labels)]
            group_width = max(sum(slots), len(title) * 15 * .61 + 6, len(detail) * 13 * .61 + 6)
            widths.append((group_width, slots, labels))
        gap = (available - sum(w for w, _, _ in widths)) / (len(line) - 1)
        if gap < 8:
            raise ValueError(f"comparison groups too wide, gap {gap:.1f}px")
        x = margin
        for (title, detail, _, bars), (group_width, slots, labels) in zip(line, widths):
            pos = x + (group_width - sum(slots)) / 2
            peak = bars[0][1]
            for (name, value), slot, value_label in zip(bars, slots, labels):
                center = pos + slot / 2
                length = 124 * value / peak
                highlight = name == "PACE"
                body.append(f'<rect x="{center-15:.2f}" y="{base-length:.2f}" width="30" height="{length:.2f}" '
                            f'rx="3" fill="{t["bar"] if highlight else t["other"]}"/>\n')
                label(center, base-length-7, value_label, 13, t["text"], slot, 700 if highlight else 500, mono=True)
                label(center, base+19, name, 12, t["text"] if highlight else t["muted"], slot)
                pos += slot
            center = x + group_width / 2
            label(center, base+44, title, 15, t["text"], group_width, 700)
            label(center, base+64, detail, 13, t["muted"], group_width)
            x += group_width + gap
    label(margin, height-23, f"PACE {commit} · Xeon E5-2683 v4 · 16 vCPUs · Debian 13 · {date} · "
          f"{trials[0]}–{trials[1]} valid trials per bar · gateway unpinned", 14, t["faint"], available, align="start")
    summary = "; ".join(f"{title} ({detail}): " + ", ".join(f"{name} {v:,.0f} {unit}" for name,v in bars)
                        for title,detail,unit,bars in groups)
    panel, description = paced_panel(theme, rates)
    body.append(f'<g transform="translate(0 {height+16})">\n'
                f'<rect x="0.5" y="0.5" width="{width-1}" height="246" rx="14" fill="{t["card"]}" '
                f'stroke="{t["border"]}"/>\n{panel}</g>\n')
    return svg(width, height + 263, f"PACE {commit} on Linux: {summary}. {description}", "".join(body))


def figures():
    data = measurements()
    campaign = comparisons()
    rates = paced_rates()
    echo = linux_echo()
    result = {}
    for theme in THEMES:
        result[f"banner-{theme}.svg"] = banner(theme)
        result[f"numbers-{theme}.svg"] = cards(theme, data)
        result[f"tcp-echo-{theme}.svg"] = tcp_chart(theme, echo)
        result[f"comparisons-{theme}.svg"] = comparison_chart(theme, campaign, rates)
    return (data["version"], echo["version"], campaign[1]), result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true", help="verify instead of writing")
    arguments = parser.parse_args()
    versions, files = figures()
    sources = f"{RESULTS.name}, {COMPARISONS.name} and {PACED.name}"
    if arguments.check:
        problems = []
        for name, content in files.items():
            path = OUTPUT / name
            if not path.exists():
                problems.append(f"{path.relative_to(ROOT)} is missing")
            elif path.read_text() != content:
                problems.append(f"{path.relative_to(ROOT)} is out of date")
        for readme in READMES:
            content = readme.read_text()
            for version in versions:
                if f"PACE {version}" not in content:
                    problems.append(f"{readme.name} does not name PACE {version}, shown in the figures")
        for problem in problems:
            print(f"error: {problem}")
        print(f"{len(files)} figures from {sources}: {'ok' if not problems else 'stale'}")
        return 1 if problems else 0
    OUTPUT.mkdir(parents=True, exist_ok=True)
    for name, content in files.items():
        (OUTPUT / name).write_text(content)
    print(f"wrote {len(files)} figures to {OUTPUT.relative_to(ROOT)} from {sources}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
