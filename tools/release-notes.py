#!/usr/bin/env python3
"""Print release notes covering every board in a merged espix-ota.json.

    tools/release-notes.py <manifest> <version> <changelog>

One set of notes for a release that serves several boards, so the body does not
describe whichever target happened to be published first. Deliberately short:
set the port once, then one line per board that flashes it and attaches the
monitor, and nothing else is said twice.

Every command is fenced rather than indented. An indented block after a line of
prose is a lazy continuation of the paragraph unless a blank line separates
them, markdown then reads a placeholder as an unknown HTML tag and eats it, and
the fenced form is also what shows a reader these are shell lines.
"""

import json
import re
import sys

FENCE = "```"


def changes(path, ver):
    """What CHANGELOG.md says under "## <ver>", without the heading."""
    with open(path) as f:
        m = re.search(r"^## %s\n(.*?)(?=^## |\Z)" % re.escape(ver), f.read(), re.M | re.S)
    if m is None:
        sys.exit("release-notes: no '## %s' in %s" % (ver, path))
    return m.group(1).strip()


def main(argv):
    if len(argv) != 4:
        sys.stderr.write("usage: release-notes.py <manifest> <version> <changelog>\n")
        return 2
    manifest, ver, changelog = argv[1:]
    with open(manifest) as f:
        boards = json.load(f)["boards"]

    out = ["# espix %s" % ver, "", "## Release notes", "", changes(changelog, ver), ""]
    out += ["## Updating", "",
            "On an espix already on the network:", "",
            "1. `sudo upgrade`, then `sudo reboot`.",
            "2. `sudo upgrade` once more, for the programs and libraries.", "",
            "This updates the programs a board has. To add one, such as tailscale or htop, "
            "make an empty file for it before step 2: `sudo touch /bin/tailscale /bin/htop`.", ""]
    out += ["## Flashing", "",
            "For modules with 16 MB of flash (S3: with 8 MB of octal PSRAM, N16R8). "
            "It erases the board.", "",
            "In Chrome or Edge, with the board on USB: "
            "[roanbrand.github.io/espix](https://roanbrand.github.io/espix/).", "",
            "Or by hand. Then, in the console that opens, `passwd esp` sets the password "
            "to log in with, and `wifi connect <ssid> <passphrase>` joins your WiFi.", ""]
    out.append("Set the port once -- macOS /dev/cu.usbserial-*, Linux")
    out.append("/dev/ttyUSB* or /dev/ttyACM*, Windows COM3:")
    out.append("")
    out.append(FENCE + "sh")
    out.append("PORT=/dev/cu.usbserial-110")
    out.append(FENCE)
    out.append("")

    for board, entry in sorted(boards.items()):
        model = board.split("-")[0]
        chip = entry.get("chip", "?")
        out.append("**%s**:" % model.upper())
        out.append("")
        out.append(FENCE + "sh")
        out.append("python -m esptool --chip %s -p \"$PORT\" -b 460800 "
                   "--after no-reset write-flash 0x0 espix-%s-full.bin && "
                   "python -m esp_idf_monitor -p \"$PORT\""
                   % (chip, model))
        out.append(FENCE)
        out.append("")

    out.append("Assets")
    out.append("")
    out.append(FENCE)
    for name, what in (
        ("espix-*-minimal.bin", "bootloader, partition table, kernel, loader"),
        ("espix-*-full.bin", "the same plus the stock apps; reflashes everything"),
        ("espix-*-ota.bin", "the kernel, for remote updating"),
        ("espix-*-files.tar", "the programs, libraries and loader, likewise (.txt: its index)"),
        ("espix-ota.json", "the manifest every board reads"),
    ):
        out.append("%-24s  %s" % (name, what))
    out.append(FENCE)

    sys.stdout.write("\n".join(out) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
