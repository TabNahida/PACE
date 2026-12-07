#!/usr/bin/env python3
"""Render the README's banner, headline numbers and comparison chart as SVG, from raw benchmark results.

The headline cards use the macOS baseline. The comparison chart takes its TCP echo group from the separate Linux
epoll baseline and its protocol and gateway groups from the Linux comparison campaign; the TCP echo chart with
latency, shown in docs/performance/tcp.md, uses the same epoll baseline. Each chart names its build, host and date.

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
COMPARISONS = ROOT / "benchmarks/results/external-perf-2026-12"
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


def linux_echo():
    directory = COMPARISONS / "raw/tcp-echo-epoll"
    manifest = json.loads((directory / "manifest.json").read_text())
    system, host, backend = manifest["label"].split(", ")
    return {
        **tcp_measurements(directory),
        # The campaign host was synced without .git. Its build is recorded in the campaign README.
        "version": "8dcf70cc",
        "host": host,
        "system": f"{system} · {backend.removeprefix('PACE_IO_BACKEND=')}",
        "date": datetime.fromisoformat(manifest["measured_at"]).date().isoformat(),
        "trials": manifest["repeats"],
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
    """Rows of the comparison chart: (workload, detail, unit, [(implementation, median), ...]), PACE first."""
    raw = COMPARISONS / "raw"

    def summary(suite):
        values = {}
        for row in csv.DictReader((raw / suite / "summary.csv").open()):
            values[row["case"], row["peer"], row["metric"]] = float(row["median"])
        return values

    http, h3, tls = summary("http"), summary("h3"), summary("tls")
    gateway = {(row["scenario"], row["workers"], row["backend"]): row["requests_per_second"]["median"]
               for row in json.loads((raw / "gateway.json").read_text())["summaries"]}
    names = {"pace": "PACE", "nginx": "nginx", "h2o": "H2O", "openssl": "OpenSSL",
             "ngtcp2": "ngtcp2", "quiche": "quiche"}

    def peers(values, case, metric):
        measured = {peer for workload, peer, key in values if workload == case and key == metric}
        ordered = sorted(measured, key=list(names).index)
        return [(names[peer], values[case, peer, metric]) for peer in ordered]

    rows = [
        ("HTTP/1.1", "4 workers · 4 KiB", "req/s", peers(http, "h1-4-4096", "requests_per_s")),
        ("HTTP/1.1 over TLS", "4 workers · 4 KiB", "req/s", peers(http, "h1-tls-4-4096", "requests_per_s")),
        ("HTTP/2", "4 workers · 4 KiB", "req/s", peers(http, "h2-4-4096", "requests_per_s")),
        ("HTTP/2 over TLS", "4 workers · 4 KiB", "req/s", peers(http, "h2-tls-4-4096", "requests_per_s")),
        ("HTTP/3", "1 worker · 4 KiB", "req/s", peers(h3, "h3-1-4096", "requests_per_s")),
        ("TLS 1.3 handshake", "X25519 · ECDSA · full", "handshakes/s",
         peers(tls, "13-X25519-ecdsa-full", "handshakes_per_s")),
        ("TLS 1.3 handshake", "X25519 · ECDSA · resumed", "handshakes/s",
         peers(tls, "13-X25519-ecdsa-resumed", "handshakes_per_s")),
        ("Cached reverse proxy", "1 worker · io_uring · 4 KiB", "req/s",
         [("PACE", gateway["proxy_cached", 1, "io_uring"]), ("nginx", gateway["proxy_cached", 1, "nginx"])]),
        ("Reverse proxy, no cache", "1 worker · io_uring · 4 KiB", "req/s",
         [("PACE", gateway["proxy", 1, "io_uring"]), ("nginx", gateway["proxy", 1, "nginx"])]),
        ("Static files", "1 worker · io_uring · 4 KiB", "req/s",
         [("PACE", gateway["static", 1, "io_uring"]), ("nginx", gateway["static", 1, "nginx"])]),
    ]
    for label, detail, _, implementations in rows:
        pace = dict(implementations)["PACE"]
        if any(value >= pace for name, value in implementations if name != "PACE"):
            sys.exit(f"{label} ({detail}): PACE must lead every measured peer in this chart")
    manifest = json.loads((raw / "http" / "manifest.json").read_text())
    start = (raw / "status").read_text().splitlines()[0].split()[2]
    return rows, manifest["options"]["commit"][:8], datetime.fromisoformat(start.replace("Z", "+00:00")).date()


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
    width, height = 1280, 330
    rows = [("PACE", data["tcp"]["pace"], True), ("Asio", data["tcp"]["asio"], False),
            ("libuv", data["tcp"]["libuv"], False)]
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
        body.append(f'<line x1="{x:.1f}" y1="{top - 8}" x2="{x:.1f}" y2="{top + row_height * 3 - 12}" '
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


def comparison_chart(theme, data, echo):
    """One chart: a group of vertical bars per workload, scaled to the workload's fastest implementation."""
    t = THEMES[theme]
    rows, commit, date = data
    tcp = echo["tcp"]
    groups = [("TCP echo", "epoll · 64 B", "req/s",
               [("PACE", tcp["pace"]["rps"]), ("Asio", tcp["asio"]["rps"]), ("libuv", tcp["libuv"]["rps"])])]
    groups += [(label.replace("TLS 1.3 handshake", "TLS 1.3"), detail.replace("X25519 · ECDSA · ", "")
                + (" handshake" if unit == "handshakes/s" else ""), unit, peers)
               for label, detail, unit, peers in rows]
    lines = [groups[:6], groups[6:]]
    width, left, bar_width, bar_height, top = 1280, 40, 36, 150, 108
    row_height = bar_height + 128
    height = top + len(lines) * row_height + 30
    body = [
        f'<rect x="0.5" y="0.5" width="{width - 1}" height="{height - 1}" rx="14" fill="{t["card"]}" '
        f'stroke="{t["border"]}"/>\n',
        text(left, 50, "Linux workloads where PACE led", 24, t["text"], 700),
        text(left, 78, "Median rates on loopback, requests/s or TLS handshakes/s · each group is scaled to its "
                       "fastest implementation · gateway trials were unpinned", 16, t["muted"]),
    ]
    for line_index, line in enumerate(lines):
        base = top + line_index * row_height + 24 + bar_height
        bars = sum(len(peers) for *_, peers in line)
        # Keep at least 28 px between groups; a row with fewer bars gets wider slots, up to 64 px.
        slot = min(64, (width - 2 * left - 28 * (len(line) + 1)) // bars)
        spacing = (width - 2 * left - bars * slot) / (len(line) + 1)
        x = left + spacing
        body.append(f'<line x1="{left}" y1="{base + 0.5}" x2="{width - left}" y2="{base + 0.5}" '
                    f'stroke="{t["border"]}" stroke-width="1"/>\n')
        for label, detail, _, peers in line:
            peak = max(value for _, value in peers)
            if any(compact(value) == compact(peers[0][1]) for _, value in peers[1:]):
                sys.exit(f"{label} ({detail}): a peer's rounded label equals PACE's")
            for index, (name, value) in enumerate(peers):
                highlight = name == "PACE"
                center = x + index * slot + slot / 2
                length = bar_height * value / peak
                body.append(f'<rect x="{center - bar_width / 2:.1f}" y="{base - length:.1f}" width="{bar_width}" '
                            f'height="{length:.1f}" rx="4" fill="{t["bar"] if highlight else t["other"]}"/>\n')
                body.append(text(f"{center:.1f}", f"{base - length - 8:.1f}", compact(value), 13, t["text"],
                                 700 if highlight else 500, "middle", MONO))
                body.append(text(f"{center:.1f}", base + 20, name, 13, t["text"] if highlight else t["muted"],
                                 700 if highlight else 500, "middle"))
            middle = x + len(peers) * slot / 2
            body.append(text(f"{middle:.1f}", base + 50, label, 16, t["text"], 700, "middle"))
            body.append(text(f"{middle:.1f}", base + 72, detail, 13, t["muted"], 400, "middle"))
            x += len(peers) * slot + spacing
    body.append(text(left, height - 22, f"PACE {commit} (TCP echo: {echo['version']}, identical on Linux) · "
                                        f"Intel Xeon E5-2683 v4 guest, 16 vCPUs · Debian 13 · {date} · "
                                        f"medians of 5 or 9 trials", 14, t["faint"]))
    summary = "; ".join(f"{label} ({detail}): " + ", ".join(f"{name} {value:,.0f} {unit}" for name, value in peers)
                        for label, detail, unit, peers in groups)
    return svg(width, height, f"PACE {commit} on Linux: {summary}", "".join(body))


def figures():
    data = measurements()
    campaign = comparisons()
    echo = linux_echo()
    result = {}
    for theme in THEMES:
        result[f"banner-{theme}.svg"] = banner(theme)
        result[f"numbers-{theme}.svg"] = cards(theme, data)
        result[f"tcp-echo-{theme}.svg"] = tcp_chart(theme, echo)
        result[f"comparisons-{theme}.svg"] = comparison_chart(theme, campaign, echo)
    return (data["version"], echo["version"], campaign[1]), result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true", help="verify instead of writing")
    arguments = parser.parse_args()
    versions, files = figures()
    sources = f"{RESULTS.name} and {COMPARISONS.name}"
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
