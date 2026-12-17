#!/usr/bin/env python3
"""Update the native PS5 compatibility table from an approved GitHub issue."""

import json
import os
import re
import sys
from html import unescape
from pathlib import Path

COMPAT_PATH = Path(__file__).resolve().parents[2] / "COMPATIBILITY.md"
REPO_URL = "https://github.com/Coder787-source/KytyPlus"
HEADER = "| Title | Title ID | OS | Status | Last tested (version) | Report |"
SEPARATOR = "|---|---|---|---|---|---|"
OS_FAMILIES = {
    "Windows": re.compile(r"\b(?:windows|win(?:dows)?\s*(?:7|8|10|11)|w(?:10|11))\b", re.I),
    "macOS": re.compile(r"\b(?:mac\s*os(?:\s*x)?|os\s*x|darwin|macintosh|mac)\b", re.I),
    "Linux": re.compile(r"\b(?:linux|ubuntu|debian|fedora|arch|manjaro|mint|steamos|steam\s*deck|opensuse|suse|gentoo|nobara|bazzite|pop[!_\s-]*os|cachyos|endeavouros|zorin)\b", re.I),
}
ISSUE_LINK = re.compile(re.escape(REPO_URL) + r"/issues/([1-9]\d*)(?=[)#])")
RETIRED_REPORTS = re.compile(r"<!-- Retired compatibility reports:\s*([\d,\s]+) -->")
STATUSES = {
    "Does not boot", "Boots / logos only", "Reaches menu", "Ingame (broken)",
    "Ingame (playable-ish)", "Ingame (unrated)", "Playable", "Other",
}
STATUS_ALIASES = {
    "doesn't boot": "Does not boot", "logo": "Boots / logos only",
    "main menu": "Reaches menu", "in game": "Ingame (unrated)",
}
SERIAL = re.compile(r"\bPPSA[\s-]?(\d{5})\b", re.IGNORECASE)
HEADING = re.compile(r"^### +(.+?) *$", re.MULTILINE)


def parse_issue_fields(body):
    """Recognize both the original compatibility form and inherited status form."""
    parts = HEADING.split(body.replace("\r\n", "\n"))
    fields = {}
    for index in range(1, len(parts), 2):
        fields.setdefault(parts[index].strip(), parts[index + 1].strip())
    return fields


def field(fields, *names):
    for name in names:
        value = fields.get(name, "").strip()
        if value and value not in {"_No response_", "N/A"}:
            return value
    return ""


def normalize_id(value):
    match = SERIAL.search(value)
    return "PPSA" + match.group(1) if match else ""


def split_title_id(game_field, separate_id=""):
    title_id = normalize_id(separate_id) or normalize_id(game_field)
    title = re.sub(r"\s*[\[(]?\s*PPSA[\s-]?\d{5}\s*[\])]?\s*[.]?\s*$",
                   "", game_field, flags=re.IGNORECASE).strip()
    return title or title_id, title_id


def safe_cell(value, max_length=240):
    """Render untrusted issue text as plain, single-line Markdown table content."""
    value = " ".join(value.split())[:max_length]
    for char, entity in (("&", "&amp;"), ("<", "&lt;"), (">", "&gt;"),
                         ("|", "&#124;"), ("\\", "&#92;"), ("[", "&#91;"),
                         ("]", "&#93;"), ("*", "&#42;"), ("_", "&#95;"),
                         (chr(96), "&#96;"), ("!", "&#33;"), ("@", "&#64;")):
        value = value.replace(char, entity)
    return value


def normalize_os(value):
    """Normalize OS versions and Linux distributions to one platform family."""
    matches = [name for name, pattern in OS_FAMILIES.items() if pattern.search(value)]
    if len(matches) != 1:
        raise ValueError("Specify one operating system family (Windows, macOS or Linux) per report")
    return matches[0]


def title_key(value):
    """Treat spelling variations such as Astro Bot and ASTROBOT as one title."""
    return "".join(char for char in unescape(value).casefold() if char.isalnum())


def issue_numbers(report_cell):
    return [int(number) for number in ISSUE_LINK.findall(report_cell)]


def parse_report(body, issue_number):
    if not re.fullmatch(r"[1-9]\d*", str(issue_number)):
        raise ValueError("Expected a positive issue number")
    fields = parse_issue_fields(body)
    game = field(fields, "Game (title + Title ID if known)", "Game title")
    serial = field(fields, "Game ID / serial")
    status = field(fields, "Status", "Compatibility status")
    version = field(fields, "KytyPlus version", "KytyPS5 version")
    status = STATUS_ALIASES.get(status.casefold(), status)
    if not game or not version or status not in STATUSES:
        raise ValueError("Report must provide a game, version and recognized status")
    if re.search(r"\bCUSA[\s-]?\d{5}\b", game + " " + serial, re.IGNORECASE):
        raise ValueError("PS4 reports belong to the separate shadPS4 compatibility archive")
    title, title_id = split_title_id(game, serial)
    if not title:
        raise ValueError("Report does not identify a game")
    platform = field(fields, "OS", "Operating system")
    family = normalize_os(platform)
    if platform.casefold() != family.casefold():
        status += " (" + safe_cell(platform, 100) + ")"
    return [safe_cell(title), title_id, family, status, safe_cell(version),
            f"[#{issue_number}]({REPO_URL}/issues/{issue_number})"]


def table_bounds(lines):
    start = lines.index("## Native (PS5)")
    stop = next((i for i in range(start + 1, len(lines))
                 if lines[i].startswith("## ")), len(lines))
    header = lines.index(HEADER, start + 1, stop)
    if lines[header + 1] != SEPARATOR:
        raise ValueError("Invalid native table separator")
    end = header + 2
    while end < stop and lines[end].startswith("|"):
        end += 1
    return header, end


def update_table(content, report, force=False):
    lines = content.splitlines(keepends=True)
    header, end = table_bounds([line.rstrip("\r\n") for line in lines])
    rows = []
    for line in lines[header + 2:end]:
        cells = [cell.strip() for cell in line.strip().strip("|").split("|")]
        if len(cells) != 6:
            raise ValueError(f"Malformed native table row: {line!r}")
        if not cells[0].startswith("_No reports yet"):
            rows.append(cells)

    title, title_id, family, status, version, report_link = report
    if family not in OS_FAMILIES:
        raise ValueError("New reports must identify one supported operating system")
    numbers = issue_numbers(report_link)
    if len(numbers) != 1:
        raise ValueError("Expected a single canonical report issue link")
    number = numbers[0]

    # A deliberately removed report must not silently return on label/close replay.
    retired = {
        int(item)
        for match in RETIRED_REPORTS.findall("".join(lines[:header]))
        for item in re.findall(r"\d+", match)
    }
    if number in retired and not force:
        return content

    # Scope all matching to the same OS. Regional serial changes do not create
    # a second row when the normalized title is the same on that platform.
    candidates = [row for row in rows if row[2] == family]
    matches = [
        row for row in candidates
        if (title_id and normalize_id(row[1]) == title_id)
        or title_key(row[0]) == title_key(title)
    ]
    if len(matches) > 1:
        raise ValueError("Ambiguous same-platform game match; reconcile duplicate rows")
    existing = matches[0] if matches else None
    if existing is not None:
        # GitHub issue numbers are assigned in submission order. This also
        # handles concurrent approvals that complete out of order.
        previous = issue_numbers(existing[5])
        if previous and number <= max(previous) and not force:
            return content
        # A serial-only or serial-less report should not discard known identity.
        if not title_id:
            title_id = existing[1]
        if title_id and normalize_id(title) == title_id and title_key(title) == title_key(title_id):
            title = existing[0]
        existing[:] = [title, title_id, family, status, version, report_link]
    else:
        rows.append(report)

    rows.sort(key=lambda row: (title_key(row[0]), row[1], row[2].casefold()))
    updated = [HEADER + "\n", SEPARATOR + "\n"]
    updated.extend("| " + " | ".join(row) + " |\n" for row in rows)
    return "".join(lines[:header] + updated + lines[end:])


def main():
    issue_number = os.environ.get("ISSUE_NUMBER", "")
    force = os.environ.get("FORCE_UPDATE") == "true"
    issue_file = os.environ.get("ISSUE_FILE")
    try:
        if issue_file:
            issue = json.loads(Path(issue_file).read_text(encoding="utf-8"))
            if "pull_request" in issue or str(issue.get("number")) != issue_number:
                raise ValueError("Issue number does not identify the expected issue")
            if not force:
                labels = {label["name"] for label in issue.get("labels", [])}
                if (issue.get("state") != "closed" or
                        issue.get("state_reason") != "completed" or
                        "compatibility" not in labels):
                    print("Issue no longer meets approval criteria; skipping.")
                    return 0
            body = issue.get("body") or ""
        else:
            body = os.environ.get("ISSUE_BODY", "")
        report = parse_report(body, issue_number)
        content = COMPAT_PATH.read_text(encoding="utf-8")
        updated = update_table(content, report, force)
        if updated == content:
            print("No compatibility changes needed.")
        else:
            COMPAT_PATH.write_text(updated, encoding="utf-8", newline="\n")
            print(f"Updated native compatibility table from issue #{issue_number}.")
        return 0
    except (ValueError, OSError, KeyError) as error:
        print(f"Compatibility update failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
