#!/usr/bin/env python3
"""Check inline repository links and Markdown section names in tracked guides."""
from collections import Counter
from functools import lru_cache
from pathlib import Path
import re
import subprocess
import sys
from urllib.parse import unquote, urlsplit


ROOT = Path(__file__).resolve().parents[1]


def prose(path):
    fence = None
    for number, line in enumerate(path.read_text().splitlines(), 1):
        marker = re.match(r"^ {0,3}(`{3,}|~{3,})", line)
        if marker:
            if fence is None:
                fence = marker[1]
            elif marker[1].startswith(fence):
                fence = None
        elif fence is None:
            yield number, line


@lru_cache(maxsize=None)
def sections(path):
    used = Counter()
    anchors = set()
    for _, line in prose(path):
        title = re.match(r"^#{1,6}\s+(.+)", line)
        if title:
            slug = re.sub(r"[^\w -]", "", title[1].strip().lower()).replace(" ", "-")
            suffix = f"-{used[slug]}" if used[slug] else ""
            anchors.add(slug + suffix)
            used[slug] += 1
    return anchors


def main():
    tracked = subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT, text=True)
    files = {ROOT / name for name in tracked.split("\0") if name}
    targets = files | {parent for file in files for parent in file.parents if parent.is_relative_to(ROOT)}
    docs = sorted(file for file in files if file.suffix == ".md")
    if not docs:
        sys.exit("No tracked Markdown files in this checkout")
    count = errors = 0
    for source in docs:
        for number, line in prose(source):
            for ref in re.findall(r"\]\(([^)]+)\)", line):
                url = urlsplit(ref)
                if url.scheme or url.netloc:
                    continue
                count += 1
                target = (source.parent / unquote(url.path)).resolve() if url.path else source
                if target not in targets or not target.exists():
                    reason = "missing or untracked target"
                elif (url.fragment and target.suffix == ".md"
                      and unquote(url.fragment) not in sections(target)):
                    reason = "unknown heading"
                else:
                    continue
                print(f"{source.relative_to(ROOT)}:{number}: {reason}: {ref}", file=sys.stderr)
                errors += 1
    print(f"Checked {count} local links in {len(docs)} Markdown files")
    return int(errors != 0)


if __name__ == "__main__":
    sys.exit(main())
