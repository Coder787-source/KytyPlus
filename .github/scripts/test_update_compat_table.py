import importlib.util
from pathlib import Path
import unittest

SCRIPT = Path(__file__).with_name("update_compat_table.py")
spec = importlib.util.spec_from_file_location("compat_bot", SCRIPT)
bot = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bot)


class CompatibilityBotTests(unittest.TestCase):
    def setUp(self):
        self.original = "# Test fixture\n## Native (PS5)\n\n| Title | Title ID | Status | Last tested (version) | Reports |\n|---|---|---|---|---|\n| Astro Bot | PPSA21564 | Ingame (playable-ish) | v7.5 | [#32](https://github.com/Coder787-source/KytyPlus/issues/32) |\n| Astro Bot | PPSA21567 | Boots / logos only | v5.9 | [#26](https://github.com/Coder787-source/KytyPlus/issues/26) |\n| Demon's Souls | PPSA01341 | Ingame (broken) | v5.7 | [#16](https://github.com/Coder787-source/KytyPlus/issues/16) |\n| Halloween |  | Other | v7.5 | [#33](https://github.com/Coder787-source/KytyPlus/issues/33) |\n\n## shadPS4 (PS4, via delegation)\n\n| Title | Title ID | Status | Reports |\n|---|---|---|---|\n| Example | CUSA12345 | Playable | [#1](https://github.com/shadps4-compatibility/shadps4-game-compatibility/issues/1) |\n"
        self.archive = self.original.split("## shadPS4", 1)[1]

    def report(self, game="Demon's Souls PPSA-01341", status="Reaches menu", number=9876):
        body = (
            "### KytyPlus version\n\nv9.0\n\n"
            f"### Game (title + Title ID if known)\n\n{game}\n\n"
            f"### Status\n\n{status}\n\n### OS\n\nWindows | Linux\n"
        )
        return bot.parse_report(body, number)

    def test_normalized_serial_updates_existing_row_preserves_archive(self):
        updated = bot.update_table(self.original, self.report())
        self.assertEqual(updated.count("| Demon's Souls | PPSA01341 |"), 1)
        self.assertIn("Reaches menu (Windows &#124; Linux) | v9.0", updated)
        self.assertIn("[#16]", updated)
        self.assertIn("[#9876]", updated)
        self.assertEqual(updated.split("## shadPS4", 1)[1], self.archive)
        self.assertEqual(bot.update_table(updated, self.report()), updated)

    def test_old_report_replay_cannot_overwrite_later_summary(self):
        report = self.report("Astro Bot PPSA21567", "Does not boot", 26)
        self.assertEqual(bot.update_table(self.original, report), self.original)
        forced = bot.update_table(self.original, report, True)
        self.assertIn("| Astro Bot | PPSA21567 | Does not boot", forced)

    def test_upstream_status_form_and_distinct_serial(self):
        body = ("### Game title\n\nAstro Bot\n\n### Game ID / serial\n\nPPSA21564.\n\n"
                "### KytyPS5 version\n\nv9.0\n\n### Compatibility status\n\nIn game\n")
        report = bot.parse_report(body, 9877)
        self.assertEqual(report[:3], ["Astro Bot", "PPSA21564", "Ingame (unrated)"])
        updated = bot.update_table(self.original, report)
        self.assertIn("| Astro Bot | PPSA21564 | Ingame (unrated) | v9.0", updated)
        self.assertIn("| Astro Bot | PPSA21567 | Boots / logos only", updated)

    def test_escape_untrusted_markdown(self):
        report = self.report("New | Game <script> PPSA99999")
        updated = bot.update_table(self.original, report)
        self.assertIn("New &#124; Game &lt;script&gt; | PPSA99999", updated)
        self.assertEqual(updated.split("## shadPS4", 1)[1], self.archive)

    def test_unknown_id_matches_only_unambiguous_title(self):
        with self.assertRaises(ValueError):
            bot.update_table(self.original, self.report("Astro Bot"))
        updated = bot.update_table(self.original, self.report("Halloween PPSA99998"))
        self.assertEqual(updated.count("| Halloween |"), 1)
        self.assertIn("| Halloween | PPSA99998 |", updated)

    def test_reject_incomplete_and_invalid_number(self):
        with self.assertRaises(ValueError):
            bot.parse_report("### Game title\n\nGame\n", 12)
        with self.assertRaises(ValueError):
            bot.parse_report("", "1; echo bad")


if __name__ == "__main__":
    unittest.main()
