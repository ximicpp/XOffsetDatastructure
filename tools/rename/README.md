# Rename to XBuffer

`rename_to_xbuffer.py` renamed the library from XOffsetDatastructure to XBuffer for 2.0.0. The
rename commit is exactly its output, so a reviewer reads the rules in the script instead of the
600 files it touched:

```sh
git checkout <the commit before the rename output>
python3 tools/rename/rename_to_xbuffer.py
git add -A && git diff --cached <the rename output commit>   # empty
```

| Old | New |
| --- | --- |
| Namespace `XOffsetDatastructure` | `xbuffer` |
| CMake project and package `XOffsetDatastructure` | `XBuffer` |
| Umbrella header `xoffsetdatastructure.hpp`, FetchContent name, archive base name | `xbuffer.hpp`, `xbuffer` |
| Headers `xoffset_*.hpp` | `xbuffer_*.hpp` |
| Macros, CMake options, environment variables `XOFFSET_*` | `XBUFFER_*` |
| CMake targets `XOffset::xoffset`, `XOffset::storage` | `XBuffer::xbuffer`, `XBuffer::storage` |
| Version file `XOFFSET_VERSION` | `XBUFFER_VERSION` |
| Class `TypedXBuffer<T>` | `XBuffer<T>` |
| Class `XBuffer` (untyped) | `XUntypedBuffer` |

What keeps the old spelling, and why, is listed in the script's docstring (`KEEP`, `EXCLUDED_*`):
the bytes and identities that do not belong to the source (published URLs, the repository
identity, the handshake schema names, the formal fixture seed, the test host bundle id, a Mac volume
name) and the history (released CHANGELOG entries, dated results and evidence).
`tools/check_old_name.py` (the `meta` step of `tools/local_validate.sh`) keeps the old name from
coming back.

## Old commits in the gate

The gate builds older commits with the head's benchmark and test sources (`tools/perf_gate`,
`tools/local_validate.sh`, `tools/validation_differential.sh`). For a commit from before the rename
those tools export the commit and then run

```sh
python3 tools/rename/rename_to_xbuffer.py --export <exported tree>
```

so that the head's sources compile against it. The rename changes no machine code (the `asm` step
compares instructions without symbol names), so the comparison is the same as before the rename.
