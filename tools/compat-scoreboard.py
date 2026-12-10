#!/usr/bin/env python3
"""Tiramisu compat scoreboard: measured coverage from SUPPORTED_GAMES.md.

Parses the console-verified table (tiers S/A/B/C/X), the built-in preset
table, and the exclusion list, and emits counts as JSON and/or a short
markdown summary. This is the denominator the compatibility roadmap is
measured against: listed titles are the tracked set; console-verified
rows are the only ones with evidence behind them (a preset alone is not
a promise a game boots).

Usage:
    python3 tools/compat-scoreboard.py [--json out.json] [--check]
"""
import argparse
import json
import re
import sys
from pathlib import Path

TIER_RE = re.compile(r"Tier\s+([SABCX])")


def _section(text, start_marker):
    """Return the text between the heading containing start_marker and the
    next '## ' heading (or end of file)."""
    idx = text.find(start_marker)
    if idx < 0:
        return ""
    end = text.find("\n## ", idx + len(start_marker))
    return text[idx:] if end < 0 else text[idx:end]


def _rows(section):
    rows = []
    for line in section.splitlines():
        line = line.strip()
        if not line.startswith("|") or line.startswith("|---") or \
                line.startswith("| Game |") or line.startswith("|---"):
            continue
        cells = [c.strip() for c in line.strip("|").split("|")]
        if len(cells) >= 2 and cells[0] and cells[0] not in ("Game", "#"):
            rows.append(cells)
    return rows


def parse_supported_games(text):
    measured = []
    for cells in _rows(_section(text, "Console-verified")):
        m = TIER_RE.search(cells[1] if len(cells) > 1 else "")
        measured.append({
            "game": cells[0],
            "status": cells[1] if len(cells) > 1 else "",
            "tier": m.group(1) if m else "?",
        })
    presets = []
    for cells in _rows(_section(text, "Built-in title")):
        # Game | Steam AppID | Engine | Per-game tweaks
        presets.append({
            "game": cells[0],
            "appid": cells[1] if len(cells) > 1 else "",
            "engine": cells[2] if len(cells) > 2 else "",
        })
    excluded_section = _section(text, "Excluded / not supported")
    excluded = sum(1 for ln in excluded_section.splitlines()
                   if ln.strip().startswith("- "))
    tiers = {}
    for row in measured:
        tiers[row["tier"]] = tiers.get(row["tier"], 0) + 1
    return {
        "measured": measured,
        "measured_count": len(measured),
        "tiers": tiers,
        "preset_count": len(presets),
        "presets": presets,
        "excluded_count": excluded,
        "playable": [r["game"] for r in measured if r["tier"] == "S"],
    }


def format_markdown(data):
    tiers = data["tiers"]
    lines = [
        "## Compatibility scoreboard (generated)",
        "",
        f"- Console-verified titles: {data['measured_count']}",
        f"- Tier S (playable): {len(data['playable'])} "
        f"({', '.join(data['playable']) or 'none'})",
        f"- Tier counts: " + ", ".join(
            f"{k}={tiers[k]}" for k in sorted(tiers)) or "none",
        f"- Built-in presets (unverified baselines): {data['preset_count']}",
        f"- Excluded categories: {data['excluded_count']}",
        "",
        "Tiers come from docs/SUPPORTED_GAMES.md. A preset is not evidence;",
        "only the console-verified table counts toward coverage.",
    ]
    return "\n".join(lines) + "\n"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--docs", default=None,
                    help="path to SUPPORTED_GAMES.md "
                         "(default: docs/SUPPORTED_GAMES.md in the repo)")
    ap.add_argument("--json", default=None, help="write JSON report here")
    ap.add_argument("--check", action="store_true",
                    help="exit 1 if no measured titles or no Tier S title")
    args = ap.parse_args(argv)

    root = Path(__file__).resolve().parent.parent
    path = Path(args.docs) if args.docs else root / "docs" / "SUPPORTED_GAMES.md"
    data = parse_supported_games(path.read_text(encoding="utf-8"))
    sys.stdout.write(format_markdown(data))
    if args.json:
        Path(args.json).write_text(json.dumps(data, indent=2) + "\n",
                                    encoding="utf-8")
    if args.check and (data["measured_count"] == 0 or
                       data["tiers"].get("S", 0) == 0):
        print("compat-scoreboard: no measured Tier S evidence", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
