# SPDX-License-Identifier: Apache-2.0
# Adapted from mod_ja4 build tooling by the mod_repcache contributors.
"""Prepare the CMake numeric version and the complete package version."""
from pathlib import Path
import re
import sys

NUMBER = r"(?:0|[1-9][0-9]{0,4})"
PATTERN = re.compile(rf"({NUMBER}\.{NUMBER}\.{NUMBER})(?:-rc[1-9][0-9]{{0,5}})?")
CMAKE = Path("CMakeLists.txt")
VERSION = Path("VERSION")
PROJECT = re.compile(r"^project\(\w+ VERSION (\d+\.\d+\.\d+) LANGUAGES ", re.M)


def core(version):
    match = PATTERN.fullmatch(version)
    if not match or any(int(x) > 65535 for x in match[1].split(".")):
        raise ValueError("Expected X.Y.Z or X.Y.Z-rcN with 16-bit version fields")
    return match[1]


def current():
    if any(path.resolve() != path.absolute() or not path.is_file()
           for path in (VERSION, CMAKE)):
        raise ValueError("Expected regular version files")
    version = VERSION.read_text("ascii").strip()
    if PROJECT.findall(CMAKE.read_text("utf-8")) != [core(version)]:
        raise ValueError("Project version and VERSION disagree")
    return version


def prepare(version):
    previous = current()
    number = core(version)
    if previous != version:
        text = CMAKE.read_text("utf-8")
        start, end = PROJECT.search(text).span(1)
        CMAKE.write_bytes((text[:start] + number + text[end:]).encode("utf-8"))
        VERSION.write_bytes((version + "\n").encode("ascii"))
    return current()


if __name__ == "__main__":
    if len(sys.argv) > 2:
        raise SystemExit("Usage: python ci/release_version.py [X.Y.Z[-rcN]]")
    print(prepare(sys.argv[1]) if len(sys.argv) == 2 else current())
