import importlib.util
from pathlib import Path
import unittest

SCRIPT = Path(__file__).with_name("update_compat_table.py")
spec = importlib.util.spec_from_file_location("compat_bot", SCRIPT)
bot = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bot)

FIXTURE = """# Test fixture
## Native (PS5)

<!-- Retired compatibility reports: 26 -->

| Title | Title ID | OS | Status | Last tested (version) | Report |
|---|---|---|---|---|---|
| Astro Bot | PPSA21564 | macOS | Does not boot | v7.5 | [#30 update](https://github.com/Coder787-source/KytyPlus/issues/30#issuecomment-7771662597) |
| Astro Bot | PPSA21564 | Windows | Ingame (playable-ish) | v7.5 | [#32](https://github.com/Coder787-source/KytyPlus/issues/32) |
| Demon's Souls | PPSA01341 | Windows | Ingame (broken) | v5.7 | [#17](https://github.com/Coder787-source/KytyPlus/issues/17) |
| Halloween |  | Windows | Other | v7.5 | [#33](https://github.com/Coder787-source/KytyPlus/issues/33) |
| Historical game | PPSA99998 | Unknown | Playable | v3.9 | maintainer |

## shadPS4 (PS4, via delegation)

| Title | Title ID | Status | Reports |
|---|---|---|---|
| Example | CUSA12345 | Playable | [#1](https://github.com/shadps4-compatibility/shadps4-game-compatibility/issues/1) |
"""


class CompatibilityBotTests(unittest.TestCase):
    def report(self, game="Astro Bot PPSA21564", status="Playable", number=100,
               os="Windows 11 Pro", version="v9.0"):
        body = (
            f"### KytyPlus version\n\n{version}\n\n"
            f"### Game (title + Title ID if known)\n\n{game}\n\n"
            f"### Status\n\n{status}\n\n### OS\n\n{os}\n"
        )
        return bot.parse_report(body, number)

    def test_new_windows_report_replaces_only_windows_and_old_link(self):
        updated = bot.update_table(FIXTURE, self.report())
        self.assertEqual(updated.count("| Astro Bot | PPSA21564 | Windows |"), 1)
        self.assertIn("| Astro Bot | PPSA21564 | Windows | Playable (Windows 11 Pro) | v9.0", updated)
        self.assertNotIn("[#32]", updated)
        self.assertIn("[#100]", updated)
        mac_row = next(line for line in FIXTURE.splitlines() if "| macOS |" in line)
        self.assertIn(mac_row, updated)
        self.assertEqual(updated.split("## shadPS4", 1)[1], FIXTURE.split("## shadPS4", 1)[1])
        self.assertEqual(bot.update_table(updated, self.report()), updated)

    def test_new_macos_report_preserves_windows(self):
        updated = bot.update_table(FIXTURE, self.report(os="macOS 27.2"))
        self.assertIn("| Astro Bot | PPSA21564 | macOS | Playable (macOS 27.2)", updated)
        self.assertIn("| Astro Bot | PPSA21564 | Windows | Ingame (playable-ish)", updated)
        self.assertNotIn("[#30 update]", updated)

    def test_new_linux_report_creates_separate_row(self):
        updated = bot.update_table(FIXTURE, self.report(os="Linux Mint 26.04"))
        self.assertIn("| Astro Bot | PPSA21564 | Linux | Playable (Linux Mint 26.04)", updated)
        self.assertEqual(updated.count("| Astro Bot | PPSA21564 |"), 3)

    def test_old_report_cannot_reappear_or_roll_back_new_row(self):
        retired = self.report(game="Astro Bot PPSA21567", number=26, os="Linux Mint")
        self.assertEqual(bot.update_table(FIXTURE, retired), FIXTURE)
        updated = bot.update_table(FIXTURE, self.report(number=101))
        earlier = self.report(number=99, status="Does not boot")
        self.assertEqual(bot.update_table(updated, earlier), updated)
        self.assertIn("Does not boot", bot.update_table(updated, earlier, force=True))

    def test_same_title_different_regional_serial_replaces_same_platform(self):
        updated = bot.update_table(FIXTURE, self.report(game="ASTROBOT PPSA-21567"))
        self.assertIn("| ASTROBOT | PPSA21567 | Windows |", updated)
        self.assertNotIn("| Astro Bot | PPSA21564 | Windows |", updated)
        self.assertIn("| Astro Bot | PPSA21564 | macOS |", updated)

    def test_serial_only_preserves_title_and_idless_report_matches_title(self):
        updated = bot.update_table(FIXTURE, self.report(game="PPSA-21564"))
        self.assertIn("| Astro Bot | PPSA21564 | Windows | Playable", updated)
        updated = bot.update_table(FIXTURE, self.report(game="Astro Bot"))
        self.assertIn("| Astro Bot | PPSA21564 | Windows | Playable", updated)

    def test_inherited_form_and_os_aliases(self):
        body = ("### Game title\n\nAstro Bot\n\n### Game ID / serial\n\nPPSA21564.\n\n"
                "### KytyPS5 version\n\nv9.0\n\n### Compatibility status\n\nIn game\n\n"
                "### OS\n\nFedora 44\n")
        report = bot.parse_report(body, 101)
        self.assertEqual(report[:4], ["Astro Bot", "PPSA21564", "Linux", "Ingame (unrated) (Fedora 44)"])
        for value, expected in [
            ("win11", "Windows"), ("W11", "Windows"), ("Windows 10", "Windows"),
            ("OS X", "macOS"), ("MAC OS 27.0.1", "macOS"), ("Darwin", "macOS"),
            ("SteamOS", "Linux"), ("Ubuntu 26.04", "Linux"), ("Arch Linux", "Linux"),
        ]:
            self.assertEqual(bot.normalize_os(value), expected)

    def test_unknown_and_ambiguous_os_do_not_overwrite_known_rows(self):
        for os in ["", "Unknown", "Windows | Linux", "FreeBSD"]:
            with self.assertRaises(ValueError):
                self.report(os=os)
        updated = bot.update_table(FIXTURE, self.report(game="Historical game PPSA99998"))
        self.assertIn("| Historical game | PPSA99998 | Unknown | Playable", updated)
        self.assertIn("| Historical game | PPSA99998 | Windows | Playable", updated)

    def test_escape_untrusted_markdown(self):
        report = self.report(game="New | Game <script> PPSA99999")
        updated = bot.update_table(FIXTURE, report)
        self.assertIn("New &#124; Game &lt;script&gt; | PPSA99999 | Windows", updated)
        self.assertEqual(updated.split("## shadPS4", 1)[1], FIXTURE.split("## shadPS4", 1)[1])

    def test_reject_missing_or_invalid_issue_number(self):
        with self.assertRaises(ValueError):
            bot.parse_report("### Game title\n\nGame\n", 12)
        with self.assertRaises(ValueError):
            bot.parse_report("", "1; echo bad")


if __name__ == "__main__":
    unittest.main()
