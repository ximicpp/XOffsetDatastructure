#!/usr/bin/env python3
"""Fail when a tracked file or path spells the library's old name outside the allowlist.

usage: check_old_name.py [--root DIR]

The library was renamed from XOffsetDatastructure to XBuffer for 2.0.0
(tools/rename/rename_to_xbuffer.py). The old spellings (XOffsetDatastructure, xoffsetdatastructure,
XOFFSET, XOffset, xoffset, X_OFFSET_) may stay only where the rename keeps them on purpose:

- history: released CHANGELOG entries, dated results and evidence (HISTORY_*);
- bytes and identities outside the source: published URLs and the repository identity, the
  handshake schema names "xoffset.hello" / "xoffset.hello.ack", the formal fixture seed
  "xoffset-competitor-v1", the test host bundle id, the Mac volume /Volumes/XOffsetCS (KEEP);
- the '#' header lines of the frozen benchmark MANIFESTs (their origin notes);
- the lines listed in ALLOWED_LINES (each with the reason).

Run by the meta step of tools/local_validate.sh next to tools/check_no_cjk.py.
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

OLD_NAME = re.compile(r"XOffsetDatastructure|xoffsetdatastructure|XOFFSET|XOffset|xoffset|(?<![A-Z0-9])X_OFFSET_")

HISTORY_PREFIXES = ("external/", "bench/cppcon2024/results/", "docs/validation/")
HISTORY_FILES = {
    "CHANGELOG.md",
    "docs/ARCHIVED_EVIDENCE.md",
    "bench/perf/ledger_archive.json",
    "tools/perf_gate/scorecard_v3.6.0.json",
    # the rename tool, its tests and this check spell the old names on purpose
    "tools/rename/rename_to_xbuffer.py",
    "tools/rename/README.md",
    "tools/tests/test_rename_to_xbuffer.py",
    "tools/check_old_name.py",
    "tools/tests/test_check_old_name.py",
}
MANIFESTS = {"bench/slg/MANIFEST", "bench/formal/MANIFEST", "bench/reloc/MANIFEST"}

# Release assets published under the old name (the archive and manifest of v2.0.0-preview.1 to
# v2.0.0-preview.8): a link to one of them keeps its real basename. The old basename with any other
# version names an asset that does not exist, for instance after a mechanical version bump of a
# download URL, so it is refused (the release PR rewrites the asset name inside each URL).
PUBLISHED_OLD_ASSETS = frozenset("2.0.0-preview.%d" % n for n in range(1, 9))
OLD_ASSET = re.compile(r"xoffsetdatastructure-(?P<version>[0-9][0-9A-Za-z.+-]*?)\.(?:tar\.gz|manifest\.json)",
                       re.IGNORECASE)

KEEP = [
    # the repository URL and its paths, up to (not including) an asset basename
    re.compile(r"https?://github\.com/ximicpp/xoffsetdatastructure(?:/(?!xoffsetdatastructure-)[^\s)\]\"'`<>,;/]*)*",
               re.IGNORECASE),
    re.compile(r"ximicpp/xoffsetdatastructure", re.IGNORECASE),
    re.compile(r"xoffset\.hello(?:\.ack)?"),
    re.compile(r"xoffset-competitor-v1"),
    re.compile(r"com\.ximicpp\.xoffset\.testhost"),
    re.compile(r"XOffsetCS"),
]

# (file, pattern): spans of one file that keep an old spelling, and why.
ALLOWED_LINES = [
    # the #error that stops a build defining a documented switch under its old name
    ("xbuffer_config.hpp", re.compile(r"defined\(XOFFSET_[A-Z_]+\)|old name XOFFSET_\*|-DXOFFSET_\.\.\.=|"
                                      r"XOffsetDatastructure before 2\.0\.0|XOFFSET_\*")),
    ("tests/config_check/old_switch_name.cpp", re.compile(r"XOFFSET_CHECK_UPLINK|XOFFSET_\*|XOffsetDatastructure")),
    ("tests/CMakeLists.txt", re.compile(r"\(XOFFSET_\*\)|-DXOFFSET_HARDENED=ON|XOFFSET_HARDENED is the old name")),
    # the configure guard that stops on an option or cache setting under its old name
    ("CMakeLists.txt", re.compile(r"XOFFSET_\*|XOFFSET_\$\{xbuffer_setting\}")),
    # gate tools that build a commit from before the rename detect it by its umbrella header
    ("tools/perf_gate/perf_gate.py", re.compile(r"xoffsetdatastructure\.hpp")),
    ("tools/perf_gate/xo_export.sh", re.compile(r"xoffsetdatastructure\.hpp")),
    ("tools/validation_differential.sh", re.compile(r"xoffsetdatastructure\.hpp")),
    # archived runs (bench/cppcon2024/results/) name the library by its old bench id
    ("bench/cppcon2024/summarize.py", re.compile(r'"xoffset"')),
    # the frozen F header inside an archived tarball (docs/validation/) keeps its file name
    ("tools/tests/test_stage3_wire_generator.py", re.compile(r'"final/xoffsetdatastructure\.hpp"')),
    ("tools/tests/test_stage3_candidates_index.py", re.compile(r'"final/xoffsetdatastructure\.hpp"')),
]


def tracked(root):
    out = subprocess.run(["git", "-C", str(root), "ls-files", "-z"], check=True, capture_output=True).stdout
    return [name for name in out.decode("utf-8").split("\0") if name]


def leftovers(rel, text):
    allowed = [pattern for name, pattern in ALLOWED_LINES if name == rel]
    for number, line in enumerate(text.splitlines(), 1):
        if rel in MANIFESTS and line.startswith("#"):
            continue
        rest = OLD_ASSET.sub(lambda m: "" if m.group("version") in PUBLISHED_OLD_ASSETS else m.group(0), line)
        for pattern in KEEP + allowed:
            rest = pattern.sub("", rest)
        if OLD_NAME.search(rest):
            yield number, line


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args(argv)
    bad = 0
    for rel in tracked(args.root):
        if rel in HISTORY_FILES or rel.startswith(HISTORY_PREFIXES):
            continue
        if OLD_NAME.search(rel):
            print("%s: the path spells the old name" % rel)
            bad += 1
        path = args.root / rel
        if path.is_symlink() or not path.is_file():
            continue
        data = path.read_bytes()
        text = data.decode("utf-8", errors="replace")
        for number, line in leftovers(rel, text):
            print("%s:%d: %s" % (rel, number, line.strip()[:160]))
            bad += 1
    if bad:
        print("check_old_name: %d lines or paths spell the old name (XOffsetDatastructure); "
              "use the XBuffer names, or add the line to the allowlist with its reason" % bad, file=sys.stderr)
        return 1
    print("check_old_name: no old name outside the allowlist")
    return 0


if __name__ == "__main__":
    sys.exit(main())
