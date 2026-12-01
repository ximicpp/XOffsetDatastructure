#!/usr/bin/env python3
"""Rename the library from XOffsetDatastructure to XBuffer (2.0.0).

usage:
  rename_to_xbuffer.py [--root DIR] [--dry-run]   rewrite the tracked files of a git checkout
  rename_to_xbuffer.py --export DIR [--dry-run]   rewrite an exported tree of an older commit (no git)

The rules below are applied in order to every text file outside the exclusions, then the paths that
spell the old name are moved. The script is deterministic and uses the standard library only. It is
not idempotent, so it refuses a tree that already has xbuffer.hpp.

Text rules (in this order):
  a  XBuffer (the untyped class, whole word)          -> XUntypedBuffer
  b  TypedXBuffer (whole word)                        -> XBuffer
  c  XOffsetDatastructure as a namespace              -> xbuffer
     (before "::", after "namespace", "= XOffsetDatastructure;" aliases)
  d  XOffsetDatastructure (CMake package, prose)      -> XBuffer
  e  xoffsetdatastructure                             -> xbuffer
  f  XOFFSET                                          -> XBUFFER
  g  XOffset                                          -> XBuffer
  h  xoffset                                          -> xbuffer
  i  X_OFFSET_DATA_STRUCTURE_HPP                      -> XBUFFER_HPP, then X_OFFSET_ -> XBUFFER_
The class rules a and b run first: the later rules create XBuffer tokens that mean the library.

Spans that keep the old spelling (masked before the rules run, see KEEP): published URLs and the
repository identity, the handshake schema names "xoffset.hello" / "xoffset.hello.ack" (registered
schema names; a 2.0.0 peer must still complete the handshake with a preview peer), the formal fixture
seed "xoffset-competitor-v1", the test host bundle id, and the Mac volume /Volumes/XOffsetCS.

Files that are not rewritten (EXCLUDED_*): external/, binary files, symbolic links, dated results and
evidence, the released CHANGELOG entries, and the files their own tools regenerate afterwards
(SOURCE_MANIFEST.json, the three frozen benchmark MANIFESTs).

Before anything is written the script checks that no new identifier and no new path already exists
in the tree and that no two different old identifiers map to one new identifier (except the intended
merges in ALLOWED_MERGES). A hit stops the script with the names.
"""
import argparse
import os
import re
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

# Path prefixes and files whose text is never rewritten (paths are relative, '/'-separated).
EXCLUDED_PREFIXES = (
    "external/",
    "bench/cppcon2024/results/",   # dated results of the CppCon 2024 benchmark
    "docs/validation/",            # dated validation evidence
)
EXCLUDED_FILES = {
    "CHANGELOG.md",                              # released entries stay as published
    "docs/ARCHIVED_EVIDENCE.md",                 # history
    "bench/perf/ledger_archive.json",            # history
    "tools/perf_gate/scorecard_v3.6.0.json",     # history
    "SOURCE_MANIFEST.json",                      # regenerated: tools/prepare_release.py create
    "bench/slg/MANIFEST",                        # regenerated: bench/check_manifest.py --write
    "bench/formal/MANIFEST",
    "bench/reloc/MANIFEST",
}
# This tool itself and the leftover check name the old spellings on purpose.
SELF_FILES = {"tools/rename/rename_to_xbuffer.py", "tools/rename/README.md", "tools/check_old_name.py",
              "tools/tests/test_rename_to_xbuffer.py"}

# Spans that keep the old spelling. Order matters only for overlapping matches (longest first).
KEEP = [
    re.compile(r"https?://github\.com/ximicpp/xoffsetdatastructure[^\s)\]\"'`<>,;]*", re.IGNORECASE),
    re.compile(r"ximicpp/xoffsetdatastructure", re.IGNORECASE),
    re.compile(r"xoffset\.hello(?:\.ack)?"),
    re.compile(r"xoffset-competitor-v1"),
    re.compile(r"com\.ximicpp\.xoffset\.testhost"),
    re.compile(r"XOffsetCS"),
]

NAMESPACE_CONTEXTS = [
    # XOffsetDatastructure::name, ::XOffsetDatastructure::name
    (re.compile(r"\bXOffsetDatastructure(?=\s*::)"), "xbuffer"),
    # namespace XOffsetDatastructure {, using namespace XOffsetDatastructure;, // namespace XOffsetDatastructure,
    # prose "namespace `XOffsetDatastructure`"
    (re.compile(r"(\bnamespace\s+`?)XOffsetDatastructure\b"), r"\1xbuffer"),
    # namespace aliases: namespace xo = XOffsetDatastructure; / = ::XOffsetDatastructure;
    (re.compile(r"(=\s*(?:::)?\s*)XOffsetDatastructure(?=\s*;)"), r"\1xbuffer"),
]

RULES = [
    ("a", re.compile(r"\bXBuffer\b"), "XUntypedBuffer"),
    ("b", re.compile(r"\bTypedXBuffer\b"), "XBuffer"),
    ("d", re.compile(r"XOffsetDatastructure"), "XBuffer"),
    ("e", re.compile(r"xoffsetdatastructure"), "xbuffer"),
    ("f", re.compile(r"XOFFSET"), "XBUFFER"),
    ("g", re.compile(r"XOffset"), "XBuffer"),
    ("h", re.compile(r"xoffset"), "xbuffer"),
    ("i1", re.compile(r"\bX_OFFSET_DATA_STRUCTURE_HPP\b"), "XBUFFER_HPP"),
    ("i2", re.compile(r"\bX_OFFSET_"), "XBUFFER_"),
]

# New identifiers that more than one old identifier maps to, on purpose.
ALLOWED_MERGES = {
    # the typed class becomes the one public class; the library (prose, CMake package) has its name
    "XBuffer": {"TypedXBuffer", "XOffset", "XOffsetDatastructure"},
    # namespace, umbrella header / FetchContent name, CMake target and bench id
    "xbuffer": {"XOffsetDatastructure", "xoffsetdatastructure", "xoffset"},
}

OLD_NAME = re.compile(r"XOffsetDatastructure|xoffsetdatastructure|XOFFSET|XOffset|xoffset|\bX_OFFSET_")
TOKEN = re.compile(r"[A-Za-z0-9_]+")
MASK_OPEN, MASK_CLOSE = "", ""


def excluded(rel):
    return rel in EXCLUDED_FILES or rel in SELF_FILES or rel.startswith(EXCLUDED_PREFIXES)


def mask(text):
    """Replace every KEEP span by a private-use placeholder; return (masked text, spans)."""
    spans = []

    def keep(match):
        spans.append(match.group(0))
        return MASK_OPEN + str(len(spans) - 1) + MASK_CLOSE

    for pattern in KEEP:
        text = pattern.sub(keep, text)
    return text, spans


def unmask(text, spans):
    return re.sub(MASK_OPEN + r"(\d+)" + MASK_CLOSE, lambda m: spans[int(m.group(1))], text)


def rename_text(text):
    if MASK_OPEN in text or MASK_CLOSE in text:
        raise ValueError("text contains the private-use mask characters U+E000/U+E001")
    text, spans = mask(text)
    for pattern, replacement in NAMESPACE_CONTEXTS:
        text = pattern.sub(replacement, text)
    for _, pattern, replacement in RULES:
        text = pattern.sub(replacement, text)
    return unmask(text, spans)


def rename_path(rel):
    """Path rule: the text rules without the class and namespace rules (no path spells those)."""
    out = rel
    for name, pattern, replacement in RULES:
        if name in ("a", "b"):
            continue
        out = pattern.sub(replacement, out)
    return out


def token_targets(token):
    """Every new spelling an old token can take (a namespace use of XOffsetDatastructure differs)."""
    targets = {rename_text(token)}
    if token == "XOffsetDatastructure":
        targets.add("xbuffer")
    return targets


def read_text(path):
    """The file's text, or None for a binary or non-UTF-8 file."""
    data = path.read_bytes()
    if b"\0" in data:
        return None
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        return None


def list_files(root, export):
    if export:
        out = []
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = sorted(d for d in dirnames if d != ".git")
            for name in sorted(filenames):
                out.append(Path(dirpath, name).relative_to(root).as_posix())
        return out
    listing = subprocess.run(["git", "-C", str(root), "ls-files", "-z"], check=True,
                             capture_output=True).stdout.decode("utf-8")
    return [name for name in listing.split("\0") if name]


def plan(root, export):
    files = list_files(root, export)
    rewrites, skipped_binary = {}, []
    old_tokens = set()
    for rel in files:
        path = root / rel
        if rel.startswith("external/") or path.is_symlink() or not path.is_file():
            continue
        if excluded(rel):
            continue
        text = read_text(path)
        if text is None:
            if OLD_NAME.search(path.read_bytes().decode("latin-1")):
                skipped_binary.append(rel)
            continue
        old_tokens.update(TOKEN.findall(mask(text)[0]))
        new = rename_text(text)
        if new != text:
            rewrites[rel] = new
    moves = {}
    for rel in files:
        if rel.startswith("external/"):
            continue
        new = rename_path(rel)
        if new != rel:
            moves[rel] = new
    return files, rewrites, moves, old_tokens, skipped_binary


def check(files, moves, old_tokens):
    """Collision checks; returns a list of problems."""
    problems = []
    sources = defaultdict(set)
    for token in old_tokens:
        if not OLD_NAME.search(token) and token not in ("XBuffer", "TypedXBuffer"):
            continue
        for target in token_targets(token):
            if target != token:
                sources[target].add(token)
    for target, olds in sorted(sources.items()):
        # an existing token that keeps its spelling would now mean something else
        if target in old_tokens and rename_text(target) == target:
            problems.append("new identifier already exists in the tree: %s (from %s)" % (target, ", ".join(sorted(olds))))
        if len(olds) > 1 and not olds <= ALLOWED_MERGES.get(target, set()):
            problems.append("identifiers merge: %s -> %s" % (", ".join(sorted(olds)), target))
    existing = set(files)
    folded = defaultdict(set)
    for rel in files:
        folded[moves.get(rel, rel).lower()].add(rel)
    for rel, new in sorted(moves.items()):
        if new in existing and new not in moves:
            problems.append("new path already exists: %s -> %s" % (rel, new))
    for new, olds in sorted(folded.items()):
        if len(olds) > 1:
            problems.append("paths collide (ignoring case): %s -> %s" % (", ".join(sorted(olds)), new))
    return problems


def apply(root, export, rewrites, moves):
    for rel, text in sorted(rewrites.items()):
        (root / rel).write_bytes(text.encode("utf-8"))
    for rel, new in sorted(moves.items()):
        (root / new).parent.mkdir(parents=True, exist_ok=True)
        if export:
            os.replace(root / rel, root / new)
        else:
            subprocess.run(["git", "-C", str(root), "mv", "--", rel, new], check=True)
    # remove directories the moves left empty
    for rel in sorted(moves, key=lambda r: -r.count("/")):
        parent = (root / rel).parent
        while parent != root and parent.is_dir() and not any(parent.iterdir()):
            parent.rmdir()
            parent = parent.parent


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--root", type=Path, help="git checkout to rewrite (default: this script's repository)")
    parser.add_argument("--export", type=Path, metavar="DIR", help="exported tree of an older commit (no git)")
    parser.add_argument("--dry-run", action="store_true", help="check and report, write nothing")
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args(argv)
    export = args.export is not None
    root = (args.export if export else args.root or Path(__file__).resolve().parents[2]).resolve()
    if (root / "xbuffer.hpp").exists():
        print("rename_to_xbuffer: %s already has xbuffer.hpp (the rules are not idempotent)" % root, file=sys.stderr)
        return 2
    if not (root / "xoffsetdatastructure.hpp").is_file():
        print("rename_to_xbuffer: %s has no xoffsetdatastructure.hpp" % root, file=sys.stderr)
        return 2
    files, rewrites, moves, old_tokens, skipped_binary = plan(root, export)
    problems = check(files, moves, old_tokens)
    if problems:
        for problem in problems:
            print("rename_to_xbuffer: " + problem, file=sys.stderr)
        return 1
    if not args.quiet:
        print("rename_to_xbuffer: %d files rewritten, %d paths moved%s" % (
            len(rewrites), len(moves), " (dry run)" if args.dry_run else ""))
        for rel in skipped_binary:
            print("rename_to_xbuffer: binary file left as is: " + rel)
    if not args.dry_run:
        apply(root, export, rewrites, moves)
    return 0


if __name__ == "__main__":
    sys.exit(main())
