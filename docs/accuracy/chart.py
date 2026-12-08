#!/usr/bin/env python3
"""Draws the README's accuracy chart (light and dark SVG) from docs/accuracy/hardware-2026-12.csv.

Usage: python3 docs/accuracy/chart.py   (from anywhere; writes docs/img/chart-*.svg)

Each 6 h run is one box: p25 to p75, a line at the median, whiskers p5 to p99, a hollow dot at the worst.
A row with several runs stacks one box per run (in block order); such a row is taller than the usual 52 px.
"""

import csv
import math
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
DATA = REPO / "docs" / "accuracy" / "hardware-2026-12.csv"
OUT = [REPO / "docs" / "img"]

T = {
    "light": dict(ink="#1f2328", muted="#59636e", faint="#d1d9e0", acc="#0a7d74", accf="#d3efeb", other="#6e7781", otherf="#e6e9ec"),
    "dark": dict(ink="#e6edf3", muted="#9198a1", faint="#3d444d", acc="#2fbfad", accf="#123b37", other="#8b949e", otherf="#262c34"),
}
MONO = "ui-monospace,SFMono-Regular,Menlo,Consolas,'Liberation Mono',monospace"
SANS = "-apple-system,BlinkMacSystemFont,'Segoe UI','Noto Sans',Helvetica,Arial,sans-serif"

# (name, setup, ours, which CSV rows): top to bottom.
LAN = "one LAN server (the gps-node)"
POOL = "local chronyd + 2 public pool"
ROWS = [
    ("esphome-ntp", "GPS + PPS (gps_pps) · ESP32-P4", True, lambda r: r["clock_source"] == "esphome-ntp gps_pps"),
    ("esphome-ntp", "Ethernet · one LAN server · ESP32-P4", True,
     lambda r: r["clock_source"] == "esphome-ntp" and r["link"] == "Ethernet" and r["servers"] == LAN),
    ("esphome-ntp", "Ethernet · local chronyd + pool · ESP32-P4", True,
     lambda r: r["clock_source"] == "esphome-ntp" and r["link"] == "Ethernet" and r["servers"] == POOL),
    ("esphome-ntp", "Wi-Fi · one LAN server · ESP32-C6", True,
     lambda r: r["clock_source"] == "esphome-ntp" and r["link"] == "Wi-Fi" and r["servers"] == LAN),
    ("esphome-ntp", "Wi-Fi · local chronyd + pool · ESP32-C6", True,
     lambda r: r["clock_source"] == "esphome-ntp" and r["link"] == "Wi-Fi" and r["servers"] == POOL),
    ("ESPHome sntp", "Wi-Fi · ESP32-C6", False, lambda r: r["clock_source"] == "ESPHome sntp"),
    ("Home Assistant time", "Wi-Fi · ESP32-C6", False, lambda r: r["clock_source"] == "ESPHome homeassistant"),
]


def ms(row: dict, key: str) -> float:
    return float(row[key]) / 1000.0


def fmt_axis(v: float) -> str:
    return f"{v:,.0f}".replace(",", " ") if v >= 1 else f"{v:g}"


def fmt_val(v: float) -> str:
    """Two significant digits, in ms."""
    d = max(0, 1 - math.floor(math.log10(v)))
    return f"{v:,.{d}f}".replace(",", " ")


def main() -> None:
    with DATA.open(encoding="utf-8", newline="") as f:
        data = list(csv.DictReader(f))
    rows = [(n, s, ours, sorted((r for r in data if pick(r)), key=lambda r: int(r["block"]))) for n, s, ours, pick in ROWS]
    lo_v = min(ms(r, "p5_us") for *_, runs in rows for r in runs)
    hi_v = max(ms(r, "max_us") for *_, runs in rows for r in runs)
    lo = 10 ** (math.floor(math.log10(lo_v)) - 1)  # one decade below the smallest p5
    hi = 10 ** math.ceil(math.log10(hi_v))  # the next whole decade above the worst sample
    dec = round(math.log10(hi / lo))
    L, R = 285, 846

    def X(v: float) -> float:
        return L + (R - L) / dec * math.log10(v / lo)

    BOX, GAP = 10, 4  # one run's box height and the gap between stacked runs
    heights = [max(52, 30 + (BOX + GAP) * len(runs)) for *_, runs in rows]
    TOP = 118
    PB = TOP + sum(heights) - 22
    H = PB + 80
    for th, c in T.items():
        s = [
            f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 880 {H}" width="880" height="{H}" role="img" '
            'aria-label="Clock error per time source as box plots on a log scale in milliseconds, one box per '
            '6 hour run, measured against an independent GPS PPS reference.">'
        ]
        s.append(f'<text x="20" y="32" font-family="{SANS}" font-size="17" font-weight="600" fill="{c["ink"]}">How far off the clock is</text>')
        s.append(
            f'<text x="20" y="54" font-family="{SANS}" font-size="13" fill="{c["muted"]}">|error| of each board\'s once-a-second '
            "pulse against an independent GPS PPS reference, one sample per second, 6 h per run.</text>"
        )
        s.append(f'<text x="20" y="72" font-family="{SANS}" font-size="13" fill="{c["muted"]}">Milliseconds, log scale: each gridline is 10×.</text>')
        for i in range(dec + 1):
            v = lo * 10**i
            x = X(v)
            s.append(f'<line x1="{x:.1f}" y1="88" x2="{x:.1f}" y2="{PB}" stroke="{c["faint"]}" stroke-width="1"/>')
            s.append(f'<text x="{x:.1f}" y="{PB + 18}" font-family="{MONO}" font-size="11" fill="{c["muted"]}" text-anchor="middle">{fmt_axis(v)}</text>')
        s.append(f'<text x="{(L + R) / 2:.0f}" y="{PB + 38}" font-family="{SANS}" font-size="12" fill="{c["muted"]}" text-anchor="middle">milliseconds</text>')
        y = TOP
        for (name, setup, ours, runs), rh in zip(rows, heights):
            col = c["acc"] if ours else c["other"]
            fill = c["accf"] if ours else c["otherf"]
            s.append(f'<text x="20" y="{y - 2}" font-family="{SANS}" font-size="14" font-weight="{600 if ours else 400}" fill="{c["ink"]}">{name}</text>')
            s.append(f'<text x="20" y="{y + 15}" font-family="{SANS}" font-size="12" fill="{c["muted"]}">{setup}</text>')
            top = y - 4
            for k, r in enumerate(runs):
                y0 = top + (BOX + GAP) * k
                cy = y0 + BOX / 2
                p5, p25, p50, p75, p99, mx = (ms(r, f"{q}_us") for q in ("p5", "p25", "p50", "p75", "p99", "max"))
                s.append(f'<line x1="{X(p5):.1f}" y1="{cy:.1f}" x2="{X(p99):.1f}" y2="{cy:.1f}" stroke="{col}" stroke-width="1.5"/>')
                for v in (p5, p99):
                    s.append(f'<line x1="{X(v):.1f}" y1="{y0 + 1:.1f}" x2="{X(v):.1f}" y2="{y0 + BOX - 1:.1f}" stroke="{col}" stroke-width="1.5"/>')
                s.append(
                    f'<rect x="{X(p25):.1f}" y="{y0:.1f}" width="{X(p75) - X(p25):.1f}" height="{BOX}" rx="2" fill="{fill}" '
                    f'stroke="{col}" stroke-width="1.5"/>'
                )
                s.append(f'<line x1="{X(p50):.1f}" y1="{y0 - 1:.1f}" x2="{X(p50):.1f}" y2="{y0 + BOX + 1:.1f}" stroke="{col}" stroke-width="3"/>')
                s.append(f'<circle cx="{X(mx):.1f}" cy="{cy:.1f}" r="3" fill="none" stroke="{col}" stroke-width="1.5"/>')
            meds = [ms(r, "p50_us") for r in runs]
            a, b = fmt_val(min(meds)), fmt_val(max(meds))
            label = f"{a} ms" if a == b else f"{a}–{b} ms"
            s.append(f'<text x="{X(min(meds)):.1f}" y="{top - 6:.1f}" font-family="{MONO}" font-size="12" fill="{c["ink"]}">{label}</text>')
            y += rh
        s.append(
            f'<text x="20" y="{H - 14}" font-family="{SANS}" font-size="12" fill="{c["muted"]}">Box: middle half (p25–p75), line: '
            "median. Whiskers: p5–p99. Dot: worst. One box per run. Lower is better. Method and data: docs/accuracy.md</text>"
        )
        s.append("</svg>")
        for d in OUT:
            (d / f"chart-{th}.svg").write_text("\n".join(s) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
