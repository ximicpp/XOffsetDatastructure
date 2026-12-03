#!/usr/bin/env python3
"""Tables for the HFT demo (bench/hft/run.sh): summarize.py OUT_DIR.

Reads OUT_DIR/time.jsonl (timed runs), OUT_DIR/lat.jsonl (per-update latency
runs), OUT_DIR/ir.jsonl (callgrind runs), the trading plan's replica.jsonl,
ckpt.jsonl and ring.jsonl, and OUT_DIR/handshake.json, checks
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
    runs = timed + lat + [r["run"] for r in ir]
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
    rep = lines(out / "replica.jsonl")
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

    hs = out / "handshake.json"
    if hs.exists():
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


if __name__ == "__main__":
    sys.exit(main())
