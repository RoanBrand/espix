#!/usr/bin/env python3
"""Merge per-board espix OTA manifests into the one a release publishes.

    tools/ota-merge.py <out.json> <release-base-url> <in.json> ...

Each input is a single-board manifest as tools/ota-manifest.sh writes it. Every
board keeps its version and hashes; the URLs are rewritten to the release base this
run publishes under, so a manifest left in another target's build directory from
an earlier version cannot point an update at the wrong tag.

One manifest can then serve every target: the device reads its own board's
sub-object out of it.
"""
import json
import re
import sys


def main():
    if len(sys.argv) < 4:
        sys.stderr.write(__doc__)
        return 2

    out = sys.argv[1]
    base = sys.argv[2].rstrip("/")
    boards = {}

    for path in sys.argv[3:]:
        try:
            with open(path) as f:
                data = json.load(f)
        except (OSError, ValueError):
            continue
        for board, entry in (data.get("boards") or {}).items():
            model = re.sub(r"-r\d+$", "", board)
            entry = dict(entry)
            entry["url"] = "%s/%s" % (base, entry["url"].rsplit("/", 1)[1])
            if "files" in entry:
                entry["files"] = "%s/espix-%s-files.txt" % (base, model)
            boards[board] = entry

    if not boards:
        sys.stderr.write("ota-merge: no boards found in the given manifests\n")
        return 1

    # 0.4.1 reads 2 KB of it, so what it does not know comes last.
    boards = dict(sorted(boards.items(), key=lambda b: b[0].endswith("-nopsram")))
    with open(out, "w") as f:
        json.dump({"format": 1, "boards": boards}, f, indent=2)
        f.write("\n")

    print("ota-merge: %s (%d board(s))" % (out, len(boards)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
