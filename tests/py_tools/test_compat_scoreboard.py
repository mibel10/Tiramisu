import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import importlib.util

spec = importlib.util.spec_from_file_location(
    "compat_scoreboard",
    Path(__file__).resolve().parents[2] / "tools" / "compat-scoreboard.py")
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

FIXTURE = """\
## Console-verified / measured titles

| Game | Status | Notes |
|------|--------|-------|
| Alpha | Tier S [XBOX] - playable | menu + gameplay |
| Beta | Tier A | exits cleanly |
| Gamma | Tier C (boots) | dies in init |

## Built-in title preset database (2 titles)

| # | Game | Steam AppID | Engine | Per-game tweaks |
|---|------|-------------|--------|-----------------|
| 1 | Alpha | 123 | Unity x64 | `frame_rate_cap=60` |

## Excluded / not supported

- ARM64 guests.
- Kernel anti-cheat.
"""


class TestCompatScoreboard(unittest.TestCase):
    def test_counts_and_tiers(self):
        data = mod.parse_supported_games(FIXTURE)
        self.assertEqual(data["measured_count"], 3)
        self.assertEqual(data["tiers"], {"S": 1, "A": 1, "C": 1})
        self.assertEqual(data["playable"], ["Alpha"])
        self.assertEqual(data["preset_count"], 1)
        self.assertEqual(data["excluded_count"], 2)

    def test_repo_doc_parses(self):
        root = Path(__file__).resolve().parents[2]
        data = mod.parse_supported_games(
            (root / "docs" / "SUPPORTED_GAMES.md").read_text(encoding="utf-8"))
        self.assertGreaterEqual(data["measured_count"], 8)
        self.assertGreaterEqual(data["tiers"].get("S", 0), 3)
        self.assertGreaterEqual(data["preset_count"], 20)


if __name__ == "__main__":
    unittest.main()
