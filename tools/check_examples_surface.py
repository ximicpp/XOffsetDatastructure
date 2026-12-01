#!/usr/bin/env python3
"""Fail when an example reaches below the public surface.

usage: check_examples_surface.py [--root DIR]

The examples (examples/, examples/game_server/ included) show the product: XBuffer<T> and the
other tier-1 names, and the tier-2 add-ons (docs/USER_GUIDE.md). They never name the low-level
class XUntypedBuffer or XBufferCore and never call raw(), which the library's own tests,
benchmarks and tools use. Run by the meta step of tools/local_validate.sh.
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

LOW_LEVEL = re.compile(r"\bXUntypedBuffer\b|\bXBufferCore\b|(?:\.|->)\s*raw\s*\(\s*\)")


def tracked(root):
    out = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--", "examples"],
                         check=True, capture_output=True).stdout
    return [name for name in out.decode("utf-8").split("\0") if name]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args(argv)
    bad = 0
    files = 0
    for rel in tracked(args.root):
        path = args.root / rel
        if path.is_symlink() or not path.is_file() or path.suffix not in {".cpp", ".hpp", ".h", ".cc"}:
            continue
        files += 1
        text = path.read_text(encoding="utf-8", errors="replace")
        for number, line in enumerate(text.splitlines(), 1):
            if LOW_LEVEL.search(line):
                print("%s:%d: %s" % (rel, number, line.strip()[:160]))
                bad += 1
    if bad:
        print("check_examples_surface: %d example lines use the low-level interface "
              "(XUntypedBuffer, XBufferCore, raw()); use XBuffer<T>" % bad, file=sys.stderr)
        return 1
    print("check_examples_surface: %d example sources on the public surface" % files)
    return 0


if __name__ == "__main__":
    sys.exit(main())
