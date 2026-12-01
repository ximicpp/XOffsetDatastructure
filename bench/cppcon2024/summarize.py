#!/usr/bin/env python3
"""Median of cppcon2024_bench runs, as Markdown tables next to the CppCon 2024 numbers."""
import statistics
import sys

# CppCon 2024 README (tag v1.0.0), 100k iterations in ms -> ns per iteration (x10).
# Its encode/decode loop timed an empty move for XBuffer (sender buffer moved away on the
# first iteration), and its read/write loop timed 85 mt19937_64 draws per iteration too.
Y2024 = {
    # lib: (encode/decode ns, rw ns, raw bytes, zlib bytes)
    "xbuffer 4.0": (0.53, 498.465, 4184, 3075),
    "zpp::bits": (4531.36, 753.239, 2916, 2769),
    "MessagePack": (9577.0, 680.446, 3222, 3064),
    "Protocol Buffers": (15780.6, 565.378, 4100, 3759),
    "FlatBuffers": (6794.42, 680.446, 3672, 3247),
    "Cap'n Proto": (2592.25, 680.446, 3656, 3205),
    "cista raw": (5315.57, 655.362, 5392, 3294),
    "cista offset": (5845.49, 692.177, 5392, 3336),
}
ORDER = list(Y2024)
STD_RW = {"zpp::bits", "MessagePack", "FlatBuffers", "Cap'n Proto"}


def load(paths):
    vals = {}
    for p in paths:
        for line in open(p, encoding="utf-8"):
            if line.startswith("#") or not line.strip():
                continue
            lib, metric, value = line.rsplit(maxsplit=2)
            # runs archived before the 2.0.0 rename (results/) name the library "xoffset"
            lib = lib.replace("xoffset", "xbuffer")
            vals.setdefault((lib, metric), []).append(float(value))
    return {k: statistics.median(v) for k, v in vals.items()}, len(paths)


def main():
    m, n = load(sys.argv[1:])
    g = lambda lib, metric: m.get((lib, metric))
    xr, xf, xrw = g("xbuffer 4.0", "sr_reuse"), g("xbuffer 4.0", "sr_fresh"), g("xbuffer 4.0", "rw")
    out = [f"Median of {n} process runs (each metric: median of its rounds), ns per message / iteration.", ""]
    out += ["### Send + receive (ns per message)", "",
            "| Library | 2024 encode+decode | 4.0 reuse | 4.0 fresh | XBuffer ÷ lib (reuse) | XBuffer ÷ lib (fresh) |",
            "| --- | ---: | ---: | ---: | ---: | ---: |"]
    for lib in ORDER:
        r, f = g(lib, "sr_reuse"), g(lib, "sr_fresh")
        out.append(f"| {lib} | {Y2024[lib][0]:,.1f} | {r:,.1f} | {f:,.1f} | {xr / r:.3f} | {xf / f:.3f} |")
    out += ["", "Report-only rows:", "",
            "| Row | reuse | fresh |", "| --- | ---: | ---: |"]
    for lib in ("xbuffer 4.0 full", "FlatBuffers view"):
        f = g(lib, "sr_fresh")
        out.append(f"| {lib} | {g(lib, 'sr_reuse'):,.1f} | {'' if f is None else f'{f:,.1f}'} |")
    # The rows above send a buffer that was filled once and never modified. After the
    # read/write rounds it carries spare capacity and free blocks, which are part of the wire.
    if g("xbuffer 4.0", "sr_reuse_after_rw") is not None:
        out += ["", "### Send + receive of a modified XBuffer buffer (reuse, report-only)", "",
                "| Row | Wire bytes | zstd-3 | ns per message | ÷ zpp::bits | ÷ cista raw |",
                "| --- | ---: | ---: | ---: | ---: | ---: |"]
        for lib, tier, zpp, cista in (("xbuffer 4.0", "xbuffer 4.0", "zpp::bits", "cista raw"),
                                      ("xbuffer 4.0", "xbuffer 4.0 full", "zpp::bits", "cista raw"),
                                      ("xbuffer inline", "xbuffer inline", "zpp::bits inline", "cista raw inline")):
            z, c = g(zpp, "sr_reuse"), g(cista, "sr_reuse")
            if z is None or c is None or g(tier, "sr_reuse_after_rw") is None:
                continue
            v = g(tier, "sr_reuse")
            out.append(f"| {tier}, as filled | {g(lib, 'bytes'):,.0f} | {g(lib, 'bytes_zstd3'):,.0f} | {v:,.1f} | {v / z:.3f} | {v / c:.3f} |")
            v = g(tier, "sr_reuse_after_rw")
            out.append(f"| {tier}, after the read/write rounds | {g(lib, 'bytes_after_rw'):,.0f} | {g(lib, 'bytes_after_rw_zstd3'):,.0f} | {v:,.1f} | {v / z:.3f} | {v / c:.3f} |")
    out += ["", "### Read/write loop (ns per iteration)", "",
            "| Library | Containers | 2024 | 4.0 | XBuffer ÷ lib |", "| --- | --- | ---: | ---: | ---: |"]
    for lib in ORDER:
        if lib in STD_RW:
            v, cont = g("std (shared)", "rw"), "std::* (shared, items = sorted vector)"
        elif lib == "xbuffer 4.0":
            v, cont = xrw, "XBuffer (edit() per iteration)"
        elif lib == "Protocol Buffers":
            v, cont = g(lib, "rw"), "google::protobuf message (removed messages freed)"
        else:
            v, cont = g(lib, "rw"), lib.replace("cista ", "cista::") + "::* (items = sorted vector)"
        out.append(f"| {lib} | {cont} | {Y2024[lib][1]:,.1f} | {v:,.1f} | {xrw / v:.3f} |")
    out.append(f"| xbuffer 4.0 plain_root (report-only) | XBuffer, plain reference | | {g('xbuffer 4.0 plain_root', 'rw'):,.1f} | |")
    out += ["", "### Wire size (bytes)", "",
            "| Library | 2024 raw | 2024 zlib | 4.0 raw | 4.0 zstd-3 |", "| --- | ---: | ---: | ---: | ---: |"]
    for lib in ORDER:
        out.append(f"| {lib} | {Y2024[lib][2]:,} | {Y2024[lib][3]:,} | {g(lib, 'bytes'):,.0f} | {g(lib, 'bytes_zstd3'):,.0f} |")
    out.append(f"\nXBuffer after the read/write rounds (report-only): save_verified {g('xbuffer 4.0', 'bytes_after_rw'):,.0f} B, "
               f"save_compact {g('xbuffer 4.0', 'bytes_after_rw_compact'):,.0f} B.")
    # The tuned layout and loop, the same for every model that can express it.
    inline = "xbuffer inline"
    if g(inline, "rw") is not None and g("std inline", "rw") is not None:
        ir, ifr, irw = g(inline, "sr_reuse"), g(inline, "sr_fresh"), g(inline, "rw")
        out += ["", "### Tuned layout and loop: read/write (ns per iteration)", "",
                "| Library | Tuning applied | 2024 layout | Tuned | XBuffer inline ÷ lib |",
                "| --- | --- | ---: | ---: | ---: |"]
        tuned_rw = (
            (inline, "xbuffer 4.0", "inline attributes, range append, erase at position; edit() per iteration"),
            ("std inline", "std (shared)", "inline attributes, range insert, erase at position"),
            ("Protocol Buffers bulk", "Protocol Buffers", "attributes added as one range (no inline array in a message); removed messages freed"),
            ("cista raw inline", "cista raw", "inline attributes, range insert, erase at position"),
            ("cista offset inline", "cista offset", "inline attributes, range insert, erase at position"),
        )
        for lib, base, what in tuned_rw:
            out.append(f"| {lib} | {what} | {g(base, 'rw'):,.1f} | {g(lib, 'rw'):,.1f} | {irw / g(lib, 'rw'):.3f} |")
        out += ["", "Report-only rows:", "", "| Row | ns |", "| --- | ---: |",
                f"| xbuffer inline, one edit() around all iterations of a round | {g(inline, 'rw_one_scope'):,.1f} |",
                f"| xbuffer bulk (2024 layout, bulk calls, edit() per iteration) | {g('xbuffer bulk', 'rw'):,.1f} |",
                f"| Protocol Buffers reuse (2024 layout, RemoveLast keeps removed messages for the next add_) | {g('Protocol Buffers reuse', 'rw'):,.1f} |"]
        out += ["", "### Tuned layout: send + receive (ns per message)", "",
                "| Library | reuse | fresh | XBuffer inline ÷ lib (reuse) | XBuffer inline ÷ lib (fresh) | raw bytes | zstd-3 |",
                "| --- | ---: | ---: | ---: | ---: | ---: | ---: |"]
        for lib in (inline, "zpp::bits inline", "cista raw inline", "cista offset inline"):
            r, f = g(lib, "sr_reuse"), g(lib, "sr_fresh")
            out.append(f"| {lib} | {r:,.1f} | {f:,.1f} | {ir / r:.3f} | {ifr / f:.3f} | {g(lib, 'bytes'):,.0f} | {g(lib, 'bytes_zstd3'):,.0f} |")
        out.append(f"\nXBuffer inline after the read/write rounds (report-only): save_verified {g(inline, 'bytes_after_rw'):,.0f} B "
                   f"(zstd-3 {g(inline, 'bytes_after_rw_zstd3'):,.0f}), save_compact {g(inline, 'bytes_after_rw_compact'):,.0f} B "
                   f"(zstd-3 {g(inline, 'bytes_after_rw_compact_zstd3'):,.0f}).")
        # One update and one message: what a server tick pays per changed object.
        out += ["", "### One read/write iteration + one send + receive (reuse), ns (sum of the medians above)", "",
                "| Library | 2024 layout | Tuned | XBuffer ÷ lib (2024 layout) | XBuffer inline ÷ lib (tuned) |",
                "| --- | ---: | ---: | ---: | ---: |"]
        x0, x1 = xrw + xr, irw + ir
        total = (
            ("xbuffer", x0, x1),
            ("zpp::bits (std model)", g("std (shared)", "rw") + g("zpp::bits", "sr_reuse"), g("std inline", "rw") + g("zpp::bits inline", "sr_reuse")),
            ("Protocol Buffers", g("Protocol Buffers", "rw") + g("Protocol Buffers", "sr_reuse"), g("Protocol Buffers bulk", "rw") + g("Protocol Buffers", "sr_reuse")),
            ("cista raw", g("cista raw", "rw") + g("cista raw", "sr_reuse"), g("cista raw inline", "rw") + g("cista raw inline", "sr_reuse")),
            ("cista offset", g("cista offset", "rw") + g("cista offset", "sr_reuse"), g("cista offset inline", "rw") + g("cista offset inline", "sr_reuse")),
        )
        for lib, t0, t1 in total:
            out.append(f"| {lib} | {t0:,.1f} | {t1:,.1f} | {x0 / t0:.3f} | {x1 / t1:.3f} |")
        # The same sum with XBuffer's send + receive of the buffer the loop has modified.
        xa, ia = g("xbuffer 4.0", "sr_reuse_after_rw"), g(inline, "sr_reuse_after_rw")
        if xa is not None and ia is not None:
            y0, y1 = xrw + xa, irw + ia
            out += ["", "With XBuffer sending the buffer the loop has modified (the rivals' rows are the same):", "",
                    "| Library | 2024 layout | Tuned | XBuffer ÷ lib (2024 layout) | XBuffer inline ÷ lib (tuned) |",
                    "| --- | ---: | ---: | ---: | ---: |"]
            for lib, t0, t1 in (("xbuffer, modified buffer", y0, y1),) + total[1:]:
                out.append(f"| {lib} | {t0:,.1f} | {t1:,.1f} | {y0 / t0:.3f} | {y1 / t1:.3f} |")
    print("\n".join(out))


if __name__ == "__main__":
    main()
