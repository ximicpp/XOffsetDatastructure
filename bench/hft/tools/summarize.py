#!/usr/bin/env python3
"""Tables for the HFT demo (bench/hft/run.sh): summarize.py OUT_DIR.

Reads OUT_DIR/time.jsonl (timed runs), OUT_DIR/lat.jsonl (per-update latency
runs), OUT_DIR/ir.jsonl (callgrind runs), the trading plan's replica.jsonl,
ckpt.jsonl, ring.jsonl and l6.jsonl, and OUT_DIR/handshake.json, checks
that every model and format of a case reaches the same digest (and that a
joining client ends with the state service's digest), and writes
OUT_DIR/summary.md. Exits 1 on a digest mismatch.
"""
import json
import statistics
import sys
from pathlib import Path

XPOOL = ["xo_pool_kv20", "xo_pool_kv19", "xo_pool_s20", "xo_pool_s19", "xo_pool_ext"]
STATE = ["pool", "std", "xo", "cista"] + XPOOL
HOT = ["raw", "fixed", "sbe", "xo", "xo_view"]
JOIN = ["xo", "xo_compact", "xo_verified", "pool", "cista", "cista_checked", "zpp", "fb", "fb_verified", "sbe"] + XPOOL
LAT = ["p50_ns", "p90_ns", "p99_ns", "p999_ns", "p9999_ns", "max_ns"]


def lines(path):
    if not path.exists():
        return []
    return [json.loads(l) for l in path.read_text().splitlines() if l.strip()]


def key(run):
    return run.get("model") or run.get("format")


def main():
    out = Path(sys.argv[1])
    timed = lines(out / "time.jsonl")
    lat = lines(out / "lat.jsonl")
    ir = lines(out / "ir.jsonl")
    l6 = lines(out / "l6.jsonl")
    runs = timed + lat + [r["run"] for r in ir] + [r for r in l6 if r["case"] == "state"]
    md = []
    ok = True

    # Digests: one per case; join ends where state ends.
    digests = {}
    for r in runs:
        digests.setdefault(r["case"], {}).setdefault(r["digest"], set()).add(key(r))
    md.append("## Digests\n")
    for case, d in sorted(digests.items()):
        state = "equal" if len(d) == 1 else "MISMATCH"
        ok &= len(d) == 1
        md.append(f"- {case}: {state} ({', '.join(f'{k} {sorted(v)}' for k, v in d.items())})")
    if "state" in digests and "join" in digests:
        same = set(digests["state"]) == set(digests["join"])
        ok &= same
        md.append(f"- join clients end with the state service's digest: {'yes' if same else 'NO'}")
    md.append("")

    def med(case, name, field):
        v = [r[field] for r in timed if r["case"] == case and key(r) == name and field in r]
        return statistics.median(v) if v else None

    def irv(case, name, phase):
        for r in ir:
            if r["ir_case"] == case and r["name"] == name and r["phase"] == phase:
                return r["ir"], r["run"]
        return None, None

    def f(v, fmt="{:.1f}"):
        return "" if v is None else fmt.format(v)

    reps = max([sum(1 for r in timed if r["case"] == "state" and key(r) == m) for m in STATE] + [0])

    # Claims C, A and B: only when their runs are there (not for --l6 alone).
    core = bool(timed or lat or any(r["ir_case"] != "l6" for r in ir))
    core_from = len(md)

    # Claim C: state service.
    md.append("## State service (claim C): apply every update of the window in place\n")
    md.append(f"Ir per update (callgrind); ns per update (median of {reps} timed runs).\n")
    md.append("| model | Ir/update | Ir vs pool | ns/update | snapshot bytes | levels | orders | longest queue |")
    md.append("|---|---:|---:|---:|---:|---:|---:|---:|")
    base = None
    for m in STATE:
        v, run = irv("state", m, "apply")
        per = v / run["updates"] if v else None
        if m == "pool":
            base = per
        any_run = run or next((r for r in timed if r["case"] == "state" and key(r) == m), None)
        if not any_run:
            continue
        md.append(f"| {m} | {f(per)} | {f(per / base if per and base else None, '{:.2f}x')} | "
                  f"{f(med('state', m, 'ns_per_update'))} | {any_run['snapshot_bytes'] or ''} | "
                  f"{any_run['levels']} | {any_run['orders']} | {any_run['max_queue']} |")
    md.append("")

    if lat:
        lreps = max(sum(1 for r in lat if key(r) == m) for m in STATE)
        md.append("### Latency of one update (--lat)\n")
        md.append(f"Each update of the window timed on its own; ns, median over {lreps} runs of each "
                  "percentile. The counter reads are included (overhead: an empty pair of reads).\n")
        md.append("| model | mean | p50 | p90 | p99 | p99.9 | p99.99 | max | overhead |")
        md.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|")
        for m in STATE:
            rs = [r["lat"] for r in lat if key(r) == m and r.get("lat")]
            if not rs:
                continue
            cell = lambda fld: f(statistics.median(r[fld] for r in rs))
            md.append(f"| {m} | {cell('mean_ns')} | " + " | ".join(cell(x) for x in LAT) + f" | {cell('overhead_ns')} |")
        md.append("")

    # Claim A: hot path.
    md.append("## Hot path (claim A): publish each packet into a ring slot, 4 readers read every field\n")
    md.append("| format | bytes/packet | encode Ir/packet | read Ir/packet/reader | encode ns/packet | read ns/packet/reader |")
    md.append("|---|---:|---:|---:|---:|---:|")
    for h in HOT:
        e, run = irv("hot", h, "encode")
        rd, _ = irv("hot", h, "read")
        any_run = run or next((r for r in timed if r["case"] == "hot" and key(r) == h), None)
        if not any_run:
            continue
        p = any_run["packets"]
        md.append(f"| {h} | {any_run['bytes_per_packet']:.1f} | {f(e / p if e else None)} | "
                  f"{f(rd / p / 4 if rd else None)} | {f(med('hot', h, 'encode_ns_per_packet'))} | "
                  f"{f(med('hot', h, 'read_ns_per_packet_per_reader'))} |")
    md.append("")

    # Claim B: late join.
    md.append("## Late join (claim B): snapshot at the middle of the window, client applies the rest\n")
    md.append("Instructions: callgrind of the second repetition (warm: the same wire string and client "
              "state again); the first (cold) differs by the allocations. Times: cold = the first "
              "repetition of a process, into fresh memory on both ends (median over processes); "
              "warm = repetitions 2..N into the same objects, median and 99th percentile over all "
              "warm repetitions of all processes. join = snapshot + ready.\n")
    md.append("| format | bytes | snapshot Ir | ready Ir | rest Ir/update | cold snapshot ms | cold ready ms | "
              "cold join ms | warm snapshot p50 ms | warm ready p50 ms | warm join p50 ms | warm join p99 ms | "
              "rest ns/update | index rebuild cold ms | index rebuild warm p50 ms |")
    md.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    for j in JOIN:
        s, run = irv("join", j, "snapshot")
        rdy, _ = irv("join", j, "ready")
        rest, _ = irv("join", j, "rest")
        jr = [r for r in timed if r["case"] == "join" and key(r) == j]
        any_run = run or (jr[0] if jr else None)
        if not any_run:
            continue
        ms = lambda v: f(v / 1e6 if v else None, "{:.2f}")
        cs, cr = med("join", j, "snapshot_ns"), med("join", j, "ready_ns")
        # Warm: the per-process medians of snapshot and ready; join p50 and
        # p99 over every warm sample of every process (nearest rank).
        wp50 = lambda fld: statistics.median(r[fld] for r in jr) if jr and jr[0].get("repeat", 1) > 1 else None
        pooled = sorted(v for r in jr for v in r.get("warm_join_ns", []))
        rank = lambda q: pooled[min(len(pooled) - 1, max(0, int(-(-len(pooled) * q // 1)) - 1))] if pooled else None
        wj50, wj99 = rank(0.5), rank(0.99)
        md.append(f"| {j} | {any_run['bytes']} | {f(s, '{:,}')} | {f(rdy, '{:,}')} | "
                  f"{f(rest / any_run['rest_updates'] if rest else None)} | {ms(cs)} | {ms(cr)} | "
                  f"{ms(cs + cr if cs and cr else None)} | {ms(wp50('warm_snapshot_p50_ns'))} | "
                  f"{ms(wp50('warm_ready_p50_ns'))} | {ms(wj50)} | {ms(wj99)} | "
                  f"{f(med('join', j, 'rest_ns_per_update'))} | {ms(med('join', j, 'rebuild_ns'))} | "
                  f"{ms(med('join', j, 'warm_rebuild_p50_ns'))} |")
    md.append("")
    if not core:
        del md[core_from:]

    # V1b: the pool's layout in one XBuffer, by index form, against the
    # XBuffer state without an index (xo_compact) and the hand-written pool.
    def pooled(name, field):
        return sorted(v for r in timed if r["case"] == "join" and key(r) == name for v in r.get(field, []))

    def rank(v, q):
        return v[min(len(v) - 1, max(0, int(-(-len(v) * q // 1)) - 1))] if v else None

    ref = {"cold": med("join", "xo_compact", "ready_ns"), "p50": rank(pooled("xo_compact", "warm_ready_ns"), 0.5),
           "p99": rank(pooled("xo_compact", "warm_ready_ns"), 0.99)}
    pool_ns = med("state", "pool", "ns_per_update")
    rows = [m for m in ["xo_compact"] + XPOOL + ["pool"] if any(r["case"] == "join" and key(r) == m for r in timed)]
    if any(m in XPOOL for m in rows):
        md.append("## Order index in the buffer (V1b): the pool's layout in one XBuffer\n")
        md.append("Ready = reload (admit) of a `save_compact_into` snapshot, plus the index rebuild where the "
                  "index is outside the buffer (ext, pool). Ratios against `xo_compact` (the XBuffer state "
                  "without an index: orders are found by scanning their level). State: ns per update "
                  "against the hand-written pool.\n")
        md.append("| form | snapshot bytes | ready cold ms | vs | ready warm p50 ms | vs | ready warm p99 ms | vs | "
                  "of which rebuild warm p50 ms | state ns/update | vs pool |")
        md.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
        for m in rows:
            jr = [r for r in timed if r["case"] == "join" and key(r) == m]
            w = pooled(m, "warm_ready_ns")
            c, p50, p99 = med("join", m, "ready_ns"), rank(w, 0.5), rank(w, 0.99)
            x = lambda v, b: f(v / b if v and b else None, "{:.2f}x")
            sn = med("state", m, "ns_per_update")
            md.append(f"| {m} | {jr[0]['bytes']} | {f(c / 1e6 if c else None, '{:.2f}')} | {x(c, ref['cold'])} | "
                      f"{f(p50 / 1e6 if p50 else None, '{:.2f}')} | {x(p50, ref['p50'])} | "
                      f"{f(p99 / 1e6 if p99 else None, '{:.2f}')} | {x(p99, ref['p99'])} | "
                      f"{f(med('join', m, 'warm_rebuild_p50_ns') / 1e6 if med('join', m, 'warm_rebuild_p50_ns') else None, '{:.2f}')} | "
                      f"{f(sn)} | {x(sn, pool_ns)} |")
        md.append("")

    # V2: replica deltas against the event stream.
    rep_all = lines(out / "replica.jsonl")
    rep = [r for r in rep_all if r.get("case") == "replica"]
    replay = [r for r in rep_all if r.get("case") == "replay"]
    if replay:
        md.append("## Replay (the default replication): the replica alone\n")
        md.append("The replica applies the stream's updates in the same periods (one edit each, prefaulted), "
                  "with no primary or delta beside it (`--replay-only 1`).\n")
        md.append("| form | period ms | periods | ns/update | period p50 µs | p99 | max |")
        md.append("|---|---:|---:|---:|---:|---:|---:|")
        for r in replay:
            pn = r["period_ns"]
            md.append(f"| {r['form']} | {r['period_ms']:g} | {r['periods']:,} | {r['ns_per_update']:.1f} | "
                      f"{pn['p50'] / 1e3:.1f} | {pn['p99'] / 1e3:.1f} | {pn['max'] / 1e3:.1f} |")
        md.append("")
    if rep:
        md.append("## Replica (V2): deltas of what changed against the event stream\n")
        md.append("The primary applies the window and, every period of feed time, writes a delta of what its "
                  "updates touched (`touched_only`); the replica applies it (admit). The alternative sends the "
                  "period's updates (48-byte fixed messages) and the replica applies them. Bytes per second over "
                  "the window (peak: the busiest second); zstd-3 not timed. Times per period, µs; deltas that "
                  "carry the digest (every 1000th) apart. Digests: primary, replica and event replica equal. "
                  "(touches): the baseline keeps no copy of the payload (`XDeltaRecord::touches`) and the delta "
                  "carries every touched byte, compared with nothing.\n")
        md.append("| form | period ms | deltas | delta B/s | zstd | peak B/s | event B/s | zstd | peak B/s | "
                  "encode p50 µs | p99 | p99.9 | replica apply p50 µs | p99 | event apply p50 µs | p99 | "
                  "primary ns/update | digest delta encode p50 µs | digests equal |")
        md.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|")
        us = lambda v: f(v / 1e3 if v is not None else None, "{:.1f}")
        label = lambda r: r["form"] + (" (touches)" if r.get("record") == "touches" else "")
        for r in rep:
            w = r["window_s"]
            eq = r["digest"] == r["replica_digest"] == r["event_digest"]
            ok &= eq
            md.append(f"| {label(r)} | {r['period_ms']:g} | {r['deltas']} | {r['delta_bytes_per_s']:,.0f} | "
                      f"{r['delta_zstd'] / w:,.0f} | {r['delta_peak_bytes_per_s']:,} | {r['event_bytes_per_s']:,.0f} | "
                      f"{r['event_zstd'] / w:,.0f} | {r['event_peak_bytes_per_s']:,} | {us(r['encode_ns']['p50'])} | "
                      f"{us(r['encode_ns']['p99'])} | {us(r['encode_ns']['p999'])} | {us(r['apply_ns']['p50'])} | "
                      f"{us(r['apply_ns']['p99'])} | {us(r['event_apply_ns']['p50'])} | {us(r['event_apply_ns']['p99'])} | "
                      f"{r['primary_ns_per_update']:.1f} | {us(r['encode_digest_ns']['p50'])} | {'yes' if eq else 'NO'} |")
        md.append("")
        md.append("Key delta and takeover (the replica cloned into a writable primary at the middle of the "
                  "window, which sends a key delta to a new replica), ms:\n")
        md.append("| form | period ms | key delta bytes | zstd | encode | apply | clone | indexes after clone | "
                  "new key delta bytes | encode | apply | new primary = old primary |")
        md.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|")
        msv = lambda v: f(v / 1e6, "{:.2f}")

        def takeover(r):
            nonlocal ok
            if "promote_digest_old" not in r:
                return ""
            eq = r["promote_digest_old"] == r["promote_digest_new"]
            ok &= eq
            return "yes" if eq else "NO"

        for r in rep:
            md.append(f"| {label(r)} | {r['period_ms']:g} | {r['key_bytes']:,} | {r['key_zstd']:,} | "
                      f"{msv(r['key_encode_ns'])} | {msv(r['key_apply_ns'])} | {msv(r['clone_ns'])} | "
                      f"{msv(r['promote_index_ns'])} | {r['promote_key_bytes']:,} | {msv(r['promote_key_encode_ns'])} | "
                      f"{msv(r['promote_key_apply_ns'])} | {takeover(r)} |")
        md.append("")

    # V3: replay checkpoints.
    ck = lines(out / "ckpt.jsonl")
    if ck:
        md.append("## Replay checkpoints (V3): load the latest checkpoint, replay to the moment\n")
        md.append("A checkpoint every N seconds of feed time; a jump reads the file (page cache), reloads it "
                  "(full check), rebuilds the process-local indexes and replays to the target. Disk: all the "
                  "window's checkpoints at that N. Jump times over the targets, ms. Mean checkpoint size "
                  "(compact / image / default emission) in the second table.\n")
        md.append("| form | kind | N s | checkpoints | disk MB | zstd MB | jump p50 ms | jump max ms | read p50 | "
                  "load p50 | replay p50 | save p50 ms | jump digests equal |")
        md.append("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|")
        for r in ck:
            ok &= r["jump_digests_equal"]
            for b in r["by_every"]:
                md.append(f"| {r['form']} | {r['kind']} | {b['every_s']} | {b['checkpoints']} | "
                          f"{b['disk_bytes'] / 1e6:,.0f} | {b['disk_zstd'] / 1e6:,.0f} | {b['jump_ns']['p50'] / 1e6:.2f} | "
                          f"{b['jump_ns']['max'] / 1e6:.2f} | {b['read_ns']['p50'] / 1e6:.2f} | "
                          f"{b['load_ns']['p50'] / 1e6:.2f} | {b['replay_ns']['p50'] / 1e6:.2f} | "
                          f"{r['save_ns']['p50'] / 1e6:.2f} | {'yes' if r['jump_digests_equal'] else 'NO'} |")
        md.append("")
        md.append("| form | mean compact bytes | mean image bytes | mean default-emission bytes | compact zstd | image zstd |")
        md.append("|---|---:|---:|---:|---:|---:|")
        seen = set()
        for r in ck:
            if r["form"] in seen:
                continue
            seen.add(r["form"])
            md.append(f"| {r['form']} | {r['mean_compact_bytes']:,.0f} | {r['mean_image_bytes']:,.0f} | "
                      f"{r['mean_auto_bytes']:,.0f} | {r['mean_compact_zstd']:,.0f} | {r['mean_image_zstd']:,.0f} |")
        md.append("")

    # V5: per-packet latency through a shared-memory ring.
    rg = lines(out / "ring.jsonl")
    if rg:
        n_runs = max(sum(1 for r in rg if r["format"] == x) for x in {r["format"] for r in rg})
        md.append("## Hot path tail (V5): per-packet latency through a shared-memory ring\n")
        md.append(f"One publisher process, {rg[0]['readers']} reader processes, a packet every "
                  f"{rg[0]['gap_ns']} ns, {rg[0]['packets']:,} packets. Round trip = on the publisher's counter, "
                  "from before encoding to its seeing the reader's done for the packet (end to end plus the way "
                  "back of one cache line); end to end = from the publisher's counter before encoding to the "
                  "reader's after its last field (needs the cores' counters to agree: negative = samples below "
                  "zero, counted as zero); read = from the reader seeing the packet. ns; each percentile the "
                  f"median over the readers of {n_runs} runs. vs raw: the p99 against the raw struct's.\n")
        md.append("| format | bytes/packet | round trip p50 | p90 | p99 | p99.9 | round trip p99 vs raw | "
                  "e2e p50 | p99 | e2e p99 vs raw | negative | read p50 | read p99 | read p99 vs raw | "
                  "publisher waits |")
        md.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
        def rcell(fmt, part, fld):
            v = [b[part][fld] for r in rg if r["format"] == fmt for b in r["by_reader"] if part in b]
            return statistics.median(v) if v else None
        fmts = []
        for r in rg:
            if r["format"] not in fmts:
                fmts.append(r["format"])
        for x in fmts:
            any_r = next(r for r in rg if r["format"] == x)
            waits = statistics.median(r["publisher_waits"] for r in rg if r["format"] == x)
            neg = statistics.median(b["negative"] / b["e2e"]["n"] for r in rg if r["format"] == x
                                    for b in r["by_reader"])
            rel = lambda part: f(rcell(x, part, "p99_ns") / rcell("raw", part, "p99_ns")
                                 if rcell("raw", part, "p99_ns") and rcell(x, part, "p99_ns") is not None
                                 else None, "{:.3f}x")
            c = lambda part, fld: f(rcell(x, part, fld), "{:.0f}")
            md.append(f"| {x} | {any_r['bytes_per_packet']:.1f} | {c('rtt', 'p50_ns')} | {c('rtt', 'p90_ns')} | "
                      f"{c('rtt', 'p99_ns')} | {c('rtt', 'p999_ns')} | {rel('rtt')} | {c('e2e', 'p50_ns')} | "
                      f"{c('e2e', 'p99_ns')} | {rel('e2e')} | {neg:.1%} | {c('read', 'p50_ns')} | "
                      f"{c('read', 'p99_ns')} | {rel('read')} | {waits:,.0f} |")
        digs = {r["digest"] for r in rg}
        ok &= len(digs) == 1
        md.append(f"\nRing digests: {'equal' if len(digs) == 1 else 'MISMATCH'} ({', '.join(sorted(digs))}).\n")

    # L6: pre-touching the buffer before the open.
    if l6:
        ok &= l6_section(md, l6, [r for r in ir if r["ir_case"] == "l6"], f)

    hs = out / "handshake.json"
    if hs.exists() and core:
        h = json.loads(hs.read_text())
        md.append("## Handshake (claim A): a strategy from another build connects\n")
        md.append(f"The feed sends order id {h['sent_order_id']}.\n")
        md.append("| strategy | verdict | same batch tag | view_fixed_batch | a raw cast reads order id | hello bytes |")
        md.append("|---|---|---|---|---:|---:|")
        for r in h["runs"]:
            md.append(f"| {r['strategy']} | {r['verdict']} | {r['same_batch_tag']} | {r['view_fixed_batch']} | "
                      f"{r['raw_cast_order_id']} | {r['hello_bytes']} |")
        md.append("")

    text = "\n".join(md)
    (out / "summary.md").write_text(text + "\n")
    print(text)
    return 0 if ok else 1


def l6_section(md, l6, ir, f):
    """Trading plan L6 tables (bench/hft/run.sh --l6); False on a digest mismatch."""
    ok = True
    us = lambda v: f(v / 1e3 if v is not None else None, "{:.1f}")
    ms = lambda v: f(v / 1e6 if v is not None else None, "{:.2f}")
    mb = lambda v: f(v / 2**20 if v is not None else None, "{:.0f}")
    pre = lambda r: "yes" if r["pretouch"] else "no"
    st = [r for r in l6 if r["case"] == "state"]
    timed = [r for r in st if not r["traced"]]
    traced = [r for r in st if r["traced"]]
    rep = [r for r in l6 if r["case"] == "replica"]
    page = next((r["page_bytes"] for r in st + rep if r.get("page_bytes")), None)
    md.append("## Pre-touching the buffer before the open (L6)\n")
    md.append(f"The state is sized (index and pools reserved), then, with pre-touch, every page of the buffer "
              f"(64 MiB, {page} B pages) is made resident before the seed; then the window. Page faults: minor "
              "faults of the process during the window (getrusage); preemptions: involuntary context switches.\n")
    if timed:
        n = max(sum(1 for r in timed if (r["model"], r["pretouch"]) == (x["model"], x["pretouch"])) for x in timed)
        md.append(f"Each update timed on its own (--lat); percentiles in ns, the median over {n} runs; max in µs, "
                  "the median and every run.\n")
        md.append("| form | pre-touch | pre-touch ms | window faults | preemptions | p50 | p99 | p99.9 | p99.99 | "
                  "max µs (median) | max µs (each run) | peak RSS MiB |")
        md.append("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---:|")
        groups = []
        for r in timed:
            k = (r["model"], r["pretouch"])
            if k not in groups:
                groups.append(k)
        for k in groups:
            rs = [r for r in timed if (r["model"], r["pretouch"]) == k]
            m = lambda fn: statistics.median(fn(r) for r in rs)
            lat = lambda fld: f(m(lambda r: r["lat"][fld]), "{:.0f}")
            md.append(f"| {k[0]} | {pre(rs[0])} | {ms(m(lambda r: r['pretouch_ns'])) if k[1] else ''} | "
                      f"{m(lambda r: r['window_faults']):,.0f} | {m(lambda r: r['window_preemptions']):.0f} | "
                      f"{lat('p50_ns')} | {lat('p99_ns')} | {lat('p999_ns')} | {lat('p9999_ns')} | "
                      f"{us(m(lambda r: r['lat']['max_ns']))} | "
                      f"{', '.join(us(r['lat']['max_ns']) for r in sorted(rs, key=lambda r: r['lat']['max_ns']))} | "
                      f"{mb(m(lambda r: r['peak_rss_bytes']))} |")
        md.append("")
    if traced:
        md.append("Traced runs (--faults 1, one each): the fault count read around every update, and whether the "
                  "update changed a capacity of the state (a book's pool or level array, or the index, grew or "
                  "moved). Discard: the library gives the pages of a retired block of that many bytes or more "
                  "back to the OS (Linux; 0 = off, a build with `XBUFFER_RETIRE_DISCARD_BYTES=0`). The extra "
                  "reads slow every update down; read the split, not the absolute percentiles. Latency in µs.\n")
        md.append("| form | pre-touch | discard | window faults | updates with a fault | p50 | p99 | max | "
                  "total ms | updates that grew | their faults | p50 | max | slowest without a fault |")
        md.append("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
        for r in traced:
            fl, g, c = r["lat_faulted"], r["lat_grown"], r["lat_clean"]
            md.append(f"| {r['model']} | {pre(r)} | {r['retire_discard_bytes'] or 'off'} | {r['window_faults']:,} | "
                      f"{r['faulted_updates']:,} | {us(fl['p50_ns'])} | {us(fl['p99_ns'])} | {us(fl['max_ns'])} | "
                      f"{ms(fl['mean_ns'] * fl['n'])} | {r['grown_updates']} | {r['faults_in_grown']:,} | "
                      f"{us(g['p50_ns'])} | {us(g['max_ns'])} | {us(c['max_ns'])} |")
        md.append("")
        md.append("The five slowest updates of each traced run: µs (faults, grew a capacity, action).\n")
        md.append("| form | pre-touch | discard | slowest updates |")
        md.append("|---|---|---:|---|")
        for r in traced:
            top = ", ".join(f"{us(x['ns'])} ({x['faults']}, {'grew' if x['grew'] else '-'}, {x['action']})"
                            for x in r["stalls"][:5])
            md.append(f"| {r['model']} | {pre(r)} | {r['retire_discard_bytes'] or 'off'} | {top} |")
        md.append("")
    if ir:
        md.append("Instructions of the window (callgrind, user space only: a page fault is the kernel's).\n")
        md.append("| form | pre-touch | Ir/update |")
        md.append("|---|---|---:|")
        for r in ir:
            md.append(f"| {r['run']['model']} | {pre(r['run'])} | {r['ir'] / r['run']['updates']:.2f} |")
        md.append("")
    if rep:
        md.append("Takeover (case replica, xo_pool_s19, 1 ms periods): at the middle of the window the replica "
                  "is copied into a writable buffer, the new primary. clone(): a new buffer; standby: "
                  "`clone_into()` a buffer made at the open with the primary's size and limit; pre-touched: the "
                  "same with the standby (and the primary) pre-touched. Copy ms over the runs; faults: of the copy, "
                  "and of the primary's own updates before and after the takeover (median); period: the "
                  "primary's apply time per 1 ms period, µs, median over the runs.\n")
        md.append("| target | runs | copy ms p50 | max | copy faults | copied MiB | pre-touch ms | primary faults "
                  "before | after | period p99 before | p99.9 | max | p99 after | p99.9 | max | digests equal |")
        md.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|")
        for k, name in [((False, False), "clone()"), ((True, False), "standby"), ((True, True), "standby, pre-touched"),
                        ((False, True), "clone(), primary pre-touched")]:
            rs = [r for r in rep if (r["standby"], r["pretouch"]) == k]
            if not rs:
                continue
            m = lambda fn: statistics.median(fn(r) for r in rs)
            eq = all(r["digest"] == r["replica_digest"] == r["event_digest"] and
                     r["promote_digest_old"] == r["promote_digest_new"] for r in rs)
            ok &= eq
            per = lambda part, fld: us(m(lambda r: r[part][fld]))
            md.append(f"| {name} | {len(rs)} | {ms(m(lambda r: r['clone_ns']))} | {ms(max(r['clone_ns'] for r in rs))} | "
                      f"{m(lambda r: r['clone_faults']):,.0f} | {mb(m(lambda r: r['clone_target_bytes']))} | "
                      f"{ms(m(lambda r: r['pretouch_standby_ns'])) if k[1] else ''} | "
                      f"{m(lambda r: r['primary_faults_before']):,.0f} | {m(lambda r: r['primary_faults_after']):,.0f} | "
                      f"{per('primary_period_before_ns', 'p99')} | {per('primary_period_before_ns', 'p999')} | "
                      f"{per('primary_period_before_ns', 'max')} | {per('primary_period_after_ns', 'p99')} | "
                      f"{per('primary_period_after_ns', 'p999')} | {per('primary_period_after_ns', 'max')} | "
                      f"{'yes' if eq else 'NO'} |")
        md.append("")
    return ok


if __name__ == "__main__":
    sys.exit(main())
