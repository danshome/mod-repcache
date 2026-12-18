# SPDX-License-Identifier: Apache-2.0
# Adapted from mod_ja4 build tooling by the mod_repcache contributors.
"""Verify this run's native artifact and make a clean release directory."""
import hashlib
import os
from pathlib import Path
import shutil
import zipfile

from release import PACKAGE, SHA, git, order, published_files, require
from release_version import prepare, current

ARTIFACT = Path("tested")
OUT = Path("out")
DEST = OUT / "assets"


def digest(path, algorithm="sha256"):
    return hashlib.new(algorithm, path.read_bytes()).hexdigest()


def members():
    paths = list(ARTIFACT.rglob("*"))
    require(all(not p.is_symlink() for p in paths), "Unexpected link")
    return {p.relative_to(ARTIFACT).as_posix() for p in paths if p.is_file()}


def manifest(name, required, algorithm="sha256"):
    require(name in members(), "Missing artifact manifest")
    if algorithm == "sha256":
        expected = os.environ["WINDOWS_MANIFEST"].lower()
        require(digest(ARTIFACT / name) == expected, "Wrong Windows build manifest")
    lines = (ARTIFACT / name).read_text("ascii").splitlines()
    require(len(lines) == len(required), "Unexpected number of checksums")
    expected = {f"{digest(ARTIFACT / rel, algorithm)}  {rel}" for rel in required}
    actual = set()
    for line in lines:
        checksum, separator, path = line.partition("  ")
        actual.add(checksum.lower() + separator + path)
    require(expected == actual, "Artifact checksum mismatch")


def windows(version, revision, name):
    del revision
    filename = f"{PACKAGE}-{version}-win64-VS18.zip"
    require(name == "runtime-win64" and members() == {filename, "SHA256SUMS", "SHA512SUMS"},
            "Unexpected runtime files")
    for algorithm in ("sha256", "sha512"):
        manifest(algorithm.upper() + "SUMS", {filename}, algorithm)
    expected = {"Release/modules/mod_repcache.so", "Release/bin/repcache.dll",
                "Release/bin/repcache-pair.exe", "LICENSE", "NOTICE"}
    with zipfile.ZipFile(ARTIFACT / filename) as archive:
        require(len(archive.namelist()) == len(expected) and set(archive.namelist()) == expected
                and all(0 < item.file_size < 64 * 1024 * 1024 for item in archive.infolist())
                and archive.testzip() is None, "Invalid runtime archive")
    # Preserve the exact archive used by the two Windows services.
    shutil.copyfile(ARTIFACT / filename, DEST / filename)


def notes(version):
    change = ("Pairing and replication now accept explicit unicast IPv4 endpoints "
              "outside private ranges. Restrict the port to the configured peer. "
              "Mutual TLS, key pinning and console verification are unchanged.\n\n"
              if version == "0.3.0-rc4" else "")
    return change + ("Windows x64 runtime for Apache 2.4 and source distribution. "
            "Use the same version and identical map files on both peers. "
            "Read the pairing and upgrade instructions before installation.")


def assemble(version, revision, name, preview):
    order(version)
    require(SHA.fullmatch(revision) and git("rev-parse", "HEAD") == revision,
            "Checkout and requested commit differ")
    require(not git("status", "--porcelain", "-uno"), "Modified source checkout")
    if preview:
        prepare(version)
        git("add", "-u")
    require(version == current(), "Source version mismatch")
    source = git("write-tree") if preview else revision
    DEST.mkdir(parents=True)
    windows(version, revision, name)
    summary = notes(version)
    git("archive", "--format=tar.gz", f"--prefix={PACKAGE}-{version}/",
        "-o", str(DEST / f"{PACKAGE}-{version}.tar.gz"), source)
    binaries = sorted(DEST.iterdir())
    for algorithm in ("sha256", "sha512"):
        lines = "".join(f"{digest(file, algorithm)}  {file.name}\n" for file in binaries)
        (DEST / (algorithm.upper() + "SUMS")).write_bytes(lines.encode("ascii"))
    published_files(version)
    (OUT / "commit").write_text(revision + "\n", encoding="ascii")
    summary += ("\n\nVerify the unsigned downloads with SHA256SUMS or SHA512SUMS. "
                f"Source revision `{revision}`.\n")
    (OUT / "notes.md").write_text(summary, encoding="utf-8")


if __name__ == "__main__":
    assemble(os.environ["VERSION_INPUT"], os.environ["RELEASE_COMMIT"],
             os.environ["WINDOWS_PACKAGE"], os.environ["PREVIEW"] == "true")
