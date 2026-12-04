#!/usr/bin/env python3
"""The trading scorecard (docs/PERFORMANCE.md, "Trading scorecard").

    python3 bench/hft/tools/scorecard.py DIR

DIR is the output of bench/hft/scorecard.sh: time.jsonl, lat.jsonl, ir.jsonl
(with --ir), replica.jsonl, ckpt.jsonl, ring.jsonl, handshake.json, shm.jsonl
and env.txt. Writes DIR/scorecard.md and DIR/scorecard.json and prints the
Markdown.

Cells 1, 2, 3, 4 and 6 are judged on instruction counts (ir.jsonl: callgrind
on cloud x86_64); a run without --ir (the Apple M4 run) reports times only.
Times, latencies and cell 5 are reported, never judged. A ratio is XBuffer
over the strongest rival: a win below 0.95, a tie up to 1.05, a loss above.
Cell 1 has a line instead (the hand-written pool is a floor, not a rival):
at most 1.25x. Cell 6 has a line of 1.05x against the raw structs.

Exit status: 1 when a check of cell 7 fails, 0 otherwise (a lost cell is a
result, not an error).
"""

import json
import os
import statistics
import sys

WIN, TIE = 0.95, 1.05
STATE_LINE = 1.25
HOT_LINE = 1.05
HOT_READERS = 4  # case_hot.hpp: kReaders, each reads every packet

X = "xo_pool_x19"
X_VERIFIED = "xo_pool_x19_verified"
JOIN_RIVALS = ["pool", "zpp", "sbe", "fb", "cista"]
CKPT_RIVALS = ["zpp", "fb_verified", "cista_checked"]
CKPT_REFERENCE = ["sbe", "pool"]  # loads that check nothing (case_join.hpp)
JOIN_REFERENCE = ["xo_compact", "xo_verified"]
HOT_CASES = [("hot", "feed packets"), ("hot_batch1", "1 update per packet"), ("hot_batch48", "48 updates per packet")]


def load_jsonl(path):
    out = []
    if not os.path.exists(path):
        return out
    with open(path) as f:
        for line in f:
            line = line.strip()
            if line.startswith("{"):
                out.append(json.loads(line))
    return out


def load_json(path):
    if not os.path.exists(path):
        return None
    with open(path) as f:
        return json.load(f)


def med(values):
    values = [v for v in values if v is not None]
    return statistics.median(values) if values else None


def ratio(a, b):
    return a / b if a is not None and b else None


def verdict(r):
    if r is None:
        return "n/a"
    return "win" if r < WIN else "tie" if r <= TIE else "loss"


def line_verdict(r, line):
    if r is None:
        return "n/a"
    return "within the line" if r <= line else "over the line"


def headroom(c, line):
    """How far XBuffer's Ir may rise before a cell judged against a line
    crosses it: a fraction, and Ir per update (negative when over)."""
    x, floor = c.get("xbuffer_ir"), c.get("rival_ir")
    if x is None or not floor:
        return None, None
    return line * floor / x - 1, line * floor - x


def line_tail(c, sep=", ", line=None):
    t = f_headroom(c, STATE_LINE if line is None else line)
    return sep + t if t else ""


def hot_tail(c6):
    """The cell's tightest packet size, for the summary row."""
    k = c6.get("tightest")
    if k is None:
        return ""
    v = c6["cases"][k]
    return f"; tightest {v['label']} {f_x(v['fixed_ratio'])}, {f_headroom(v, HOT_LINE)}"


def f_headroom(c, line):
    frac, ir = headroom(c, line)
    if frac is None:
        return ""
    if frac >= 0:
        return f"headroom {frac * 100:.1f}%, {ir:.1f} Ir/update"
    return f"{-frac * 100:.1f}% over, {-ir:.1f} Ir/update"


def f_ir(v):
    return "-" if v is None else f"{v:,.0f}" if v >= 100 else f"{v:,.1f}"


def f_x(r):
    return "-" if r is None else f"{r:.3f}x"


def f_ms(ns):
    return "-" if ns is None else f"{ns / 1e6:.2f} ms"


def f_us(ns):
    return "-" if ns is None else f"{ns / 1e3:.1f} µs"


def f_ns(ns):
    return "-" if ns is None else f"{ns:,.0f} ns" if ns >= 100 else f"{ns:.1f} ns"


def f_mb(b):
    return "-" if b is None else f"{b / 1e6:.2f} MB"


class Ir:
    """Instruction counts by (case, name, phase), the median of repeated runs."""

    def __init__(self, rows):
        self.runs = {}
        by = {}
        for r in rows:
            key = (r["ir_case"], r["name"], r["phase"])
            by.setdefault(key, []).append(r["ir"])
            self.runs.setdefault(key, r.get("run") or {})
        self.ir = {k: med(v) for k, v in by.items()}

    def __bool__(self):
        return bool(self.ir)

    def get(self, case, name, phase):
        return self.ir.get((case, name, phase))

    def run(self, case, name, phase):
        return self.runs.get((case, name, phase), {})

    def sum(self, case, name, *phases):
        vals = [self.get(case, name, p) for p in phases]
        return None if any(v is None for v in vals) else sum(vals)


def rows_where(rows, **match):
    return [r for r in rows if all(r.get(k) == v for k, v in match.items())]


def med_field(rows, *path):
    vals = []
    for r in rows:
        v = r
        for p in path:
            v = v.get(p) if isinstance(v, dict) else None
        if isinstance(v, (int, float)) and not isinstance(v, bool):
            vals.append(v)
    return med(vals)


# ---- cells ------------------------------------------------------------------------------


def cell_state(ir, time, lat, replica):
    c = {"cell": 1, "name": "State update",
         "judged": "Ir per update on the primary (no touches), xo_pool_x19 over the hand-written pool", "line": STATE_LINE}
    per = {}
    for m in ("pool", X):
        a = ir.get("state", m, "apply")
        n = ir.run("state", m, "apply").get("updates")
        per[m] = {
            "ir_per_update": a / n if a is not None and n else None,
            "ns_per_update": med_field(rows_where(time, case="state", model=m), "ns_per_update"),
            "lat_p50_ns": med_field(rows_where(lat, case="state", model=m), "lat", "p50_ns"),
            "lat_p99_ns": med_field(rows_where(lat, case="state", model=m), "lat", "p99_ns"),
            "lat_p9999_ns": med_field(rows_where(lat, case="state", model=m), "lat", "p9999_ns"),
            "lat_max_ns": med_field(rows_where(lat, case="state", model=m), "lat", "max_ns"),
        }
    c["forms"] = per
    c["ratio"] = ratio(per[X]["ir_per_update"], per["pool"]["ir_per_update"])
    c["verdict"] = line_verdict(c["ratio"], STATE_LINE)
    c["xbuffer_ir"], c["rival_ir"] = per[X]["ir_per_update"], per["pool"]["ir_per_update"]
    c["headroom"] = headroom(c, STATE_LINE)[0]
    c["time_ratio"] = ratio(per[X]["ns_per_update"], per["pool"]["ns_per_update"])
    # Reported: the same updates with the touches of the delta path (the
    # replica case's primary, a 1 ms edit per period).
    a = ir.get("replica", X, "primary")
    n = ir.run("replica", X, "primary").get("updates")
    c["touched"] = {"ir_per_update": a / n if a is not None and n else None,
                    "ns_per_update": med_field(rows_where(replica, case="replica", form=X), "primary_ns_per_update")}
    return c


def join_forms(ir, time, names):
    out = {}
    for f in names:
        rs = rows_where(time, case="join", format=f)
        warm = ir.sum("join", f, "snapshot", "ready")
        cold = ir.sum("join", f, "snapshot_cold", "ready_cold")
        if warm is None and not rs:
            continue
        out[f] = {
            "warm_ir": warm,
            "cold_ir": cold,
            "snapshot_ir": ir.get("join", f, "snapshot"),
            "ready_ir": ir.get("join", f, "ready"),
            "bytes": med_field(rs, "bytes") or ir.run("join", f, "snapshot").get("bytes"),
            "warm_join_p50_ns": med_field(rs, "warm_join_p50_ns"),
            "warm_join_p99_ns": med_field(rs, "warm_join_p99_ns"),
            "cold_join_ns": med([r["snapshot_ns"] + r["ready_ns"] for r in rs]) if rs else None,
            "warm_rebuild_p50_ns": med_field(rs, "warm_rebuild_p50_ns"),
            "order_index": all(r.get("order_index") for r in rs) if rs else None,
        }
    return out


def strongest(forms, rivals, key):
    cands = [(forms[f][key], f) for f in rivals if f in forms and forms[f][key] is not None]
    return min(cands) if cands else (None, None)


def cell_join(ir, time):
    c = {"cell": 2, "name": "Late join", "judged": "snapshot + ready Ir (warm), xo_pool_x19 (admit) over the strongest rival"}
    forms = join_forms(ir, time, [X] + JOIN_RIVALS + JOIN_REFERENCE)
    c["forms"] = forms
    best, who = strongest(forms, JOIN_RIVALS, "warm_ir")
    xw = forms.get(X, {}).get("warm_ir")
    c["rival"] = who
    c["ratio"] = ratio(xw, best)
    c["verdict"] = verdict(c["ratio"])
    cbest, cwho = strongest(forms, JOIN_RIVALS, "cold_ir")
    c["cold_rival"] = cwho
    c["cold_ratio"] = ratio(forms.get(X, {}).get("cold_ir"), cbest)
    tbest, c["time_rival"] = strongest(forms, JOIN_RIVALS, "warm_join_p50_ns")
    c["time_ratio"] = ratio(forms.get(X, {}).get("warm_join_p50_ns"), tbest)
    return c


def cell_replica(ir, replica, state):
    c = {"cell": 3, "name": "Replica keeps up",
         "judged": "Ir per update of the replica replaying the stream (1 ms periods), xo_pool_x19 over the hand-written "
                   "pool applying the same updates", "line": STATE_LINE}
    run = ir.run("replica", X, "encode") or ir.run("replica", X, "primary")
    rs = rows_where(replica, case="replica", form=X)
    periods = run.get("deltas") or med_field(rs, "deltas")
    per = {}
    for ph in ("primary", "encode", "apply", "event_apply"):
        v = ir.get("replica", X, ph)
        per[ph] = v / periods if v is not None and periods else None
    # The touches: the primary's updates with them, less the same updates
    # without (the event replica's, on the same form).
    per["touch"] = (None if per["primary"] is None or per["event_apply"] is None else
                    max(0.0, per["primary"] - per["event_apply"]))
    c["ir_per_period"] = per
    c["periods"] = periods
    # Judged: the replica replays the period's messages (one edit per
    # period); the floor is the hand-written pool applying the same updates
    # (cell 1's row: replay is the state update again).
    updates = run.get("updates") or med_field(rs, "updates")
    ev = ir.get("replica", X, "event_apply")
    c["updates"] = updates
    c["xbuffer_ir"] = ev / updates if ev is not None and updates else None
    c["rival_ir"] = state["forms"]["pool"]["ir_per_update"]
    c["ratio"] = ratio(c["xbuffer_ir"], c["rival_ir"])
    c["verdict"] = line_verdict(c["ratio"], STATE_LINE)
    c["headroom"] = headroom(c, STATE_LINE)[0]
    # Reported: the delta path against replay, per period (touches on the
    # primary, its encode, the replica's apply).
    parts = (per["touch"], per["encode"], per["apply"])
    c["delta_ir"] = None if any(v is None for v in parts) else sum(parts)
    c["delta_ratio"] = ratio(c["delta_ir"], per["event_apply"])
    w = med_field(rs, "window_s")

    def per_s(field):
        v = med_field(rs, field)
        return v / w if v is not None and w else None

    c["times"] = {
        "encode_p50_ns": med_field(rs, "encode_ns", "p50"),
        "encode_p99_ns": med_field(rs, "encode_ns", "p99"),
        "apply_p50_ns": med_field(rs, "apply_ns", "p50"),
        "apply_p99_ns": med_field(rs, "apply_ns", "p99"),
        "event_apply_p50_ns": med_field(rs, "event_apply_ns", "p50"),
        "event_apply_p99_ns": med_field(rs, "event_apply_ns", "p99"),
        "primary_period_p50_ns": med_field(rs, "primary_period_ns", "p50"),
        "primary_period_p99_ns": med_field(rs, "primary_period_ns", "p99"),
        "delta_bytes_per_s": med_field(rs, "delta_bytes_per_s"),
        "delta_zstd_per_s": per_s("delta_zstd"),
        "event_bytes_per_s": med_field(rs, "event_bytes_per_s"),
        "event_zstd_per_s": per_s("event_zstd"),
        "takeover_clone_ns": med_field(rs, "clone_ns"),
        "takeover_index_ns": med_field(rs, "promote_index_ns"),
        "standby": all(r.get("standby") for r in rs) if rs else None,
        "pretouch_method": rs[0].get("pretouch_method") if rs else None,
    }
    t = c["times"]
    # The same sum in time, from the means (touches: the primary's period
    # less the event replica's).
    pm, em = med_field(rs, "primary_period_ns", "mean"), med_field(rs, "event_apply_ns", "mean")
    enc_m, app_m = med_field(rs, "encode_ns", "mean"), med_field(rs, "apply_ns", "mean")
    t["touch_mean_ns"] = None if pm is None or em is None else max(0.0, pm - em)
    parts_t = (t["touch_mean_ns"], enc_m, app_m)
    c["delta_time_ratio"] = ratio(None if any(v is None for v in parts_t) else sum(parts_t), em)
    # The replay's time comes from the replaying replica run alone
    # (--replay-only): inside the replica case the primary and the delta
    # share its core and caches.
    rp = rows_where(replica, case="replay", form=X)
    t["replay_ns_per_update"] = med_field(rp, "ns_per_update")
    t["replay_period_p50_ns"] = med_field(rp, "period_ns", "p50")
    t["replay_period_p99_ns"] = med_field(rp, "period_ns", "p99")
    t["replay_runs"] = len(rp)
    # The floor's time: the pool runs beside the replay runs (run.sh), else
    # cell 1's.
    paired = med_field(rows_where(replica, case="state", model="pool"), "ns_per_update")
    t["pool_paired"] = paired is not None
    t["pool_ns_per_update"] = paired if paired is not None else state["forms"]["pool"]["ns_per_update"]
    c["time_ratio"] = ratio(t["replay_ns_per_update"], t["pool_ns_per_update"])
    c["bytes_ratio"] = ratio(t["delta_bytes_per_s"], t["event_bytes_per_s"])
    c["zstd_ratio"] = ratio(t["delta_zstd_per_s"], t["event_zstd_per_s"])
    return c


def cell_ckpt(ir, time, ckpt):
    c = {"cell": 4, "name": "Checkpoint",
         "judged": "save + full-check load to ready Ir (warm), xo_pool_x19_verified over the strongest checked rival"}
    forms = join_forms(ir, time, [X_VERIFIED] + CKPT_RIVALS + CKPT_REFERENCE)
    c["forms"] = forms
    best, who = strongest(forms, CKPT_RIVALS, "warm_ir")
    c["rival"] = who
    c["ratio"] = ratio(forms.get(X_VERIFIED, {}).get("warm_ir"), best)
    c["verdict"] = verdict(c["ratio"])
    tbest, c["time_rival"] = strongest(forms, CKPT_RIVALS, "warm_join_p50_ns")
    c["time_ratio"] = ratio(forms.get(X_VERIFIED, {}).get("warm_join_p50_ns"), tbest)
    jumps = {}
    for r in rows_where(ckpt, case="ckpt", form=X):
        for e in r.get("by_every", []):
            j = jumps.setdefault(e["every_s"], {"p50": [], "max": [], "disk": [], "zstd": [], "n": []})
            j["p50"].append(e["jump_ns"]["p50"])
            j["max"].append(e["jump_ns"]["max"])
            j["disk"].append(e["disk_bytes"])
            j["zstd"].append(e["disk_zstd"])
            j["n"].append(e["checkpoints"])
    c["jumps"] = {k: {"jump_p50_ns": med(v["p50"]), "jump_max_ns": med(v["max"]), "disk_bytes": med(v["disk"]),
                      "disk_zstd": med(v["zstd"]), "checkpoints": med(v["n"])} for k, v in sorted(jumps.items())}
    return c


def shm_runs(shm_rows, out_dir):
    runs = {r["run"]: r["result"] for r in shm_rows if "run" in r and isinstance(r.get("result"), dict)}
    for name in ("alone", "lease4", "stress"):
        if name not in runs:
            j = load_json(os.path.join(out_dir, "shm", name + ".json"))
            if isinstance(j, dict):
                runs[name] = j
    return runs


def cell_shm(runs):
    c = {"cell": 5, "name": "Shared-memory publication", "judged": None}
    rows = {}
    for name in ("alone", "lease4", "stress"):
        r = runs.get(name)
        if not r:
            continue
        w = (r.get("writers") or [{}])[0]
        row = {"publish_p50_ns": w.get("publish_p50_ns"), "publish_p99_ns": w.get("publish_p99_ns"),
               "publish_max_ns": w.get("publish_max_ns"), "bytes": w.get("bytes"), "readers": {}}
        for mode in ("lease", "copy"):
            rr = [x for x in r.get("reader_runs", []) if x.get("mode") == mode]
            if rr:
                row["readers"][mode] = {"n": len(rr), "first_p50_ns": med([x["first_p50_ns"] for x in rr]),
                                        "first_p99_ns": max(x["first_p99_ns"] for x in rr),
                                        "reads": sum(x["reads"] for x in rr)}
        rows[name] = row
    c["runs"] = rows
    alone = rows.get("alone", {}).get("publish_p50_ns")
    c["writer_vs_alone"] = {k: ratio(v.get("publish_p50_ns"), alone) for k, v in rows.items() if k != "alone"}
    return c


def cell_hot(ir, time, ring):
    c = {"cell": 6, "name": "Hot path messages", "judged": "encode + read Ir per update, fixed messages over the raw structs",
         "line": HOT_LINE}
    cases = {}
    for case, label in HOT_CASES:
        fm = {}
        for f in ("raw", "fixed", "sbe"):
            e, r = ir.get(case, f, "encode"), ir.get(case, f, "read")
            run = ir.run(case, f, "encode") or ir.run(case, f, "read")
            ts = rows_where(time, case=case, format=f)
            n = run.get("updates") or med_field(ts, "updates")
            pk = run.get("packets") or med_field(ts, "packets")
            one = None if e is None or r is None else e + r / HOT_READERS
            fm[f] = {
                "ir_per_update": one / n if one is not None and n else None,
                "ir_per_packet": one / pk if one is not None and pk else None,
                "encode_ir_per_update": e / n if e is not None and n else None,
                "read_ir_per_update": r / HOT_READERS / n if r is not None and n else None,
                "ns_per_update": None,
                "bytes_per_packet": med_field(ts, "bytes_per_packet") or run.get("bytes_per_packet"),
            }
            enc_ns, rd_ns, tp, tn = (med_field(ts, "encode_ns_per_packet"), med_field(ts, "read_ns_per_packet_per_reader"),
                                     med_field(ts, "packets"), med_field(ts, "updates"))
            if enc_ns is not None and rd_ns is not None and tp and tn:
                fm[f]["ns_per_update"] = (enc_ns + rd_ns) * tp / tn
        if not any(v["ir_per_update"] is not None or v["ns_per_update"] is not None for v in fm.values()):
            continue
        raw = fm["raw"]["ir_per_update"]
        cases[case] = {"label": label, "formats": fm,
                       "fixed_ratio": ratio(fm["fixed"]["ir_per_update"], raw),
                       "sbe_ratio": ratio(fm["sbe"]["ir_per_update"], raw),
                       "fixed_time_ratio": ratio(fm["fixed"]["ns_per_update"], fm["raw"]["ns_per_update"])}
        cases[case]["verdict"] = line_verdict(cases[case]["fixed_ratio"], HOT_LINE)
        cases[case]["xbuffer_ir"], cases[case]["rival_ir"] = fm["fixed"]["ir_per_update"], raw
        cases[case]["headroom"] = headroom(cases[case], HOT_LINE)[0]
    c["cases"] = cases
    judged = [k for k in cases if cases[k]["headroom"] is not None]
    c["tightest"] = min(judged, key=lambda k: cases[k]["headroom"]) if judged else None
    rt = {}
    for f in ("raw", "fixed", "sbe"):
        readers = [b for r in rows_where(ring, case="ring", format=f) for b in r.get("by_reader", [])]
        if readers:
            rt[f] = {"rtt_p50_ns": med([b["rtt"]["p50_ns"] for b in readers]),
                     "rtt_p99_ns": med([b["rtt"]["p99_ns"] for b in readers]),
                     "read_p50_ns": med([b["read"]["p50_ns"] for b in readers]),
                     "runs": len(rows_where(ring, case="ring", format=f))}
    c["ring"] = rt
    c["ring_p99_ratio"] = ratio(rt.get("fixed", {}).get("rtt_p99_ns"), rt.get("raw", {}).get("rtt_p99_ns"))
    over = [cases[k]["label"] for k in cases if cases[k]["verdict"] == "over the line"]
    within = [cases[k]["label"] for k in cases if cases[k]["verdict"] == "within the line"]
    c["verdict"] = ("n/a" if not over and not within else
                    "within the line" if not over else "over the line at " + ", ".join(over))
    return c


def cell_checks(time, lat, ir, replica, ckpt, ring, handshake, shm):
    checks = []

    def add(name, ok, detail):
        checks.append({"check": name, "ok": bool(ok), "detail": detail})

    # One final state: every case that applies the whole window ends in it.
    finals = []
    for r in time + lat:
        if r.get("case") in ("state", "join"):
            finals.append((r["case"] + ":" + (r.get("model") or r.get("format")), r["digest"]))
    for (case, name, phase), run in ir.runs.items():
        if case in ("state", "join", "replica") and run.get("digest"):
            finals.append((f"ir {case}:{name}:{phase}", run["digest"]))
    for r in replica:
        for k in ("digest", "replica_digest", "event_digest"):
            if k in r:
                finals.append((f"{r.get('case')}:{r.get('form')}:{k}", r.get(k)))
    for r in ckpt:
        finals.append((f"ckpt:{r.get('form')}", r.get("digest")))
    digests = {d for _, d in finals}
    odd = [n for n, d in finals if d != (statistics.mode([d for _, d in finals]) if finals else None)]
    add("final state digests equal (state, join, replica, primary, events, checkpoint)", finals and len(digests) == 1,
        f"{len(finals)} digests, {len(digests)} distinct" + (f"; differ: {', '.join(odd[:5])}" if odd else ""))

    hot_bad = []
    for case, _ in HOT_CASES:
        ds = {r["digest"] for r in time if r.get("case") == case}
        ds |= {run.get("digest") for (c, _, _), run in ir.runs.items() if c == case}
        ds.discard(None)
        if len(ds) > 1:
            hot_bad.append(case)
    add("hot path: every format reads the same updates", not hot_bad, "differ: " + ", ".join(hot_bad) if hot_bad else
        "raw, fixed and sbe agree per packet size")

    # (A one-way sample below zero is a clock offset between the processes,
    # not a wrong read: the round trip is timed on the publisher's counter.)
    ring_ds, ring_bad, ring_neg = set(), 0, 0
    for r in ring:
        ring_ds.add(r.get("digest"))
        ring_bad += sum(1 for b in r.get("by_reader", []) if b.get("digest") != r.get("digest"))
        ring_neg += sum(1 for b in r.get("by_reader", []) if b.get("negative"))
    add("ring: every reader of every format reads the same updates", ring and len(ring_ds) == 1 and not ring_bad,
        f"{len(ring)} runs, {len(ring_ds)} distinct digests, {ring_bad} readers off"
        + (f" ({ring_neg} readers with one-way samples below zero: clock offset, not counted)" if ring_neg else ""))

    jumps = [r.get("jump_digests_equal") for r in ckpt]
    add("checkpoint: each jump lands on the replayed state", jumps and all(jumps), f"{len(jumps)} runs")

    prom = [(r.get("promoted"), r.get("promote_digest_old"), r.get("promote_digest_new")) for r in replica
            if r.get("case") == "replica"]
    add("takeover: the new primary equals the old one", prom and all(p and o == n for p, o, n in prom),
        f"{len(prom)} takeovers")

    want = {"same": "same", "swapped": "reject_names", "renamed": "reject_names", "widened": "reject_unknown"}
    got = {r["strategy"]: r["verdict"] for r in (handshake or {}).get("runs", [])}
    bad = [f"{k}: {got.get(k)} (want {v})" for k, v in want.items() if got.get(k) != v]
    acc = {r["strategy"]: r["accepted"] for r in (handshake or {}).get("runs", [])}
    if acc.get("same") is not True or any(acc.get(k) for k in want if k != "same"):
        bad.append("accepted flags")
    add("handshake: swapped fields and renamed meaning refused by name, a stale build as unknown", handshake and not bad,
        "; ".join(bad) if bad else ", ".join(f"{k} -> {got[k]}" for k in want))

    torn = stale = errs = reads = 0
    oks = []
    for name, r in shm.items():
        oks.append(r.get("ok"))
        for x in r.get("reader_runs", []):
            torn += x.get("torn", 0)
            stale += x.get("stale", 0)
            errs += x.get("errors", 0)
            reads += x.get("reads", 0)
    add("shared memory: no torn or stale read", shm and all(oks) and not torn and not stale and not errs,
        f"{reads:,} reads in {len(shm)} runs: {torn} torn, {stale} stale, {errs} errors")
    return {"cell": 7, "name": "Correctness", "checks": checks, "verdict": "pass" if all(c["ok"] for c in checks) else "FAIL"}


# ---- Markdown -----------------------------------------------------------------------------


def md(card):
    L = []
    a = L.append
    ir_ok = card["has_ir"]
    a("# Trading scorecard")
    a("")
    a(f"Results: `{card['dir']}`. " + ("; ".join(card["env"]) if card["env"] else ""))
    a("")
    a("Judged on instruction counts (callgrind, cloud x86_64); times are reported only. Ratio = XBuffer over the "
      "strongest rival: win < 0.95, tie <= 1.05, loss above." + ("" if ir_ok else
      " **This run has no instruction counts (no --ir): times only, nothing judged.**"))
    a("")
    c1, c2, c3, c4, c5, c6, c7 = (card["cells"][k] for k in ("state", "join", "replica", "ckpt", "shm", "hot", "checks"))
    a("| Cell | Judged on | XBuffer | Rival | Ratio | Verdict | Time ratio (report) |")
    a("|---|---|---:|---:|---:|---|---:|")
    s = c1["forms"]
    a(f"| 1 State update | Ir/update, no touches | {f_ir(s[X]['ir_per_update'])} | pool {f_ir(s['pool']['ir_per_update'])} | "
      f"{f_x(c1['ratio'])} | {c1['verdict']} (line {STATE_LINE}x{line_tail(c1)}) | {f_x(c1['time_ratio'])} |")
    j = c2["forms"]
    a(f"| 2 Late join | snapshot + ready Ir, warm | {f_ir(j.get(X, {}).get('warm_ir'))} | {c2['rival'] or '-'} "
      f"{f_ir(j.get(c2['rival'], {}).get('warm_ir'))} | {f_x(c2['ratio'])} | {c2['verdict']} | "
      f"{f_x(c2['time_ratio'])} ({c2['time_rival'] or '-'}) |")
    a(f"| 3 Replica keeps up | replay Ir/update | {f_ir(c3['xbuffer_ir'])} | pool {f_ir(c3['rival_ir'])} | "
      f"{f_x(c3['ratio'])} | {c3['verdict']} (line {STATE_LINE}x{line_tail(c3)}) | {f_x(c3['time_ratio'])} |")
    k = c4["forms"]
    a(f"| 4 Checkpoint | save + checked load Ir, warm | {f_ir(k.get(X_VERIFIED, {}).get('warm_ir'))} | "
      f"{c4['rival'] or '-'} {f_ir(k.get(c4['rival'], {}).get('warm_ir'))} | {f_x(c4['ratio'])} | {c4['verdict']} | "
      f"{f_x(c4['time_ratio'])} ({c4['time_rival'] or '-'}) |")
    lease = c5["runs"].get("lease4", {}).get("readers", {}).get("lease", {})
    a(f"| 5 Shared memory | (report only) | lease first field p50 {f_ns(lease.get('first_p50_ns'))} | - | - | report | - |")
    h = c6["cases"]
    hx = h.get("hot_batch48") or h.get("hot") or {}
    a(f"| 6 Hot path | encode + read Ir/update, 48 per packet | {f_ir(hx.get('formats', {}).get('fixed', {}).get('ir_per_update'))} | "
      f"raw {f_ir(hx.get('formats', {}).get('raw', {}).get('ir_per_update'))} | {f_x(hx.get('fixed_ratio'))} | "
      f"{c6['verdict']} (line {HOT_LINE}x{hot_tail(c6)}) | {f_x(hx.get('fixed_time_ratio'))} |")
    a(f"| 7 Correctness | checks | {sum(c['ok'] for c in c7['checks'])}/{len(c7['checks'])} | - | - | {c7['verdict']} | - |")
    a("")

    a("## 1. State update")
    a("")
    a("Every update of the window applied to the state of one shard. The hand-written pool is the floor, not a rival: "
      f"the line is {STATE_LINE}x.")
    a("")
    a("| Form | Ir/update | ns/update | p50 | p99 | p99.99 | max |")
    a("|---|---:|---:|---:|---:|---:|---:|")
    for m in (X, "pool"):
        v = s[m]
        ns = "-" if v["ns_per_update"] is None else f"{v['ns_per_update']:.1f}"
        a(f"| {m} | {f_ir(v['ir_per_update'])} | {ns} | "
          f"{f_ns(v['lat_p50_ns'])} | {f_ns(v['lat_p99_ns'])} | {f_ns(v['lat_p9999_ns'])} | {f_ns(v['lat_max_ns'])} |")
    tt = c1["touched"]
    a(f"| {X} with touches (report) | {f_ir(tt['ir_per_update'])} | "
      f"{'-' if tt['ns_per_update'] is None else format(tt['ns_per_update'], '.1f')} | - | - | - | - |")
    a("")
    a(f"Ratio {f_x(c1['ratio'])} in Ir ({c1['verdict']}{line_tail(c1, '; ')}), {f_x(c1['time_ratio'])} in time "
      "(report only). The judged rows are the "
      "primary's updates, which touch nothing (replay is the default replication). The row with touches is the delta "
      "path's primary (the replica case: one edit per 1 ms period, each change touched): "
      f"{f_x(ratio(tt['ir_per_update'], s[X]['ir_per_update']))} of the row without. The latencies time each update "
      "on its own (`--lat`).")
    a("")

    def join_table(forms, names, title_extra):
        a("| Form | Bytes | Warm Ir | Cold Ir | Warm p50 | Warm p99 | Cold | Rebuild p50 |")
        a("|---|---:|---:|---:|---:|---:|---:|---:|")
        for f in names:
            if f not in forms:
                continue
            v = forms[f]
            a(f"| {f}{title_extra.get(f, '')} | {f_mb(v['bytes'])} | {f_ir(v['warm_ir'])} | {f_ir(v['cold_ir'])} | "
              f"{f_ms(v['warm_join_p50_ns'])} | {f_ms(v['warm_join_p99_ns'])} | {f_ms(v['cold_join_ns'])} | "
              f"{f_us(v['warm_rebuild_p50_ns'])} |")
        a("")

    a("## 2. Late join")
    a("")
    a("A joiner receives a snapshot and is ready when it can find an order by its id and read the book: the rivals "
      "decode and rebuild the order-id index (`--order-index 1`); xo_pool_x19 reloads with `admit` and uses the index "
      "in the buffer. Ir and times are snapshot (on the sender) plus ready (on the joiner).")
    a("")
    join_table(j, [X] + JOIN_RIVALS + JOIN_REFERENCE, {f: " (reference)" for f in JOIN_REFERENCE})
    a(f"Warm: {f_x(c2['ratio'])} against {c2['rival'] or '-'} ({c2['verdict']}). Cold: {f_x(c2['cold_ratio'])} "
      f"against {c2['cold_rival'] or '-'}, warm p50 time {f_x(c2['time_ratio'])} against {c2['time_rival'] or '-'} "
      "(report only).")
    a("")

    a("## 3. Replica keeps up")
    a("")
    a("The replica replays the gateway's stream: it applies each 1 ms period's messages in one edit. Judged: its Ir "
      f"per update against the hand-written pool applying the same updates, the floor (line {STATE_LINE}x, as cell 1).")
    a("")
    t = c3["times"]
    ns = "-" if t["replay_ns_per_update"] is None else f"{t['replay_ns_per_update']:.1f}"
    pool_ns = t["pool_ns_per_update"]
    a("| Replay | Ir/update | ns/update |")
    a("|---|---:|---:|")
    a(f"| {X} replica | {f_ir(c3['xbuffer_ir'])} | {ns} |")
    a(f"| pool | {f_ir(c3['rival_ir'])} | {'-' if pool_ns is None else format(pool_ns, '.1f')} |")
    a("")
    a(f"Ratio {f_x(c3['ratio'])} ({c3['verdict']}{line_tail(c3, '; ')}); in time {f_x(c3['time_ratio'])} (report only; the replica "
      f"replaying alone, `--replay-only`, {t['replay_runs']} runs, period p50 {f_us(t['replay_period_p50_ns'])}, p99 "
      f"{f_us(t['replay_period_p99_ns'])}, prefaulted; "
      + ("the pool's runs alternate with them)." if t["pool_paired"] else "the pool's time is cell 1's)."))
    a("")
    a("The delta path, for state that replay does not fit (report only). Per 1 ms period: the primary touches what it "
      "changes and encodes a touched-only delta, the replica applies it. The touches are the primary's updates with "
      "them less the same updates without (the replaying replica's).")
    a("")
    p = c3["ir_per_period"]
    a("| Per period | Ir | p50 | p99 |")
    a("|---|---:|---:|---:|")
    a(f"| Replica replays the period | {f_ir(p['event_apply'])} | {f_us(t['replay_period_p50_ns'])} | {f_us(t['replay_period_p99_ns'])} |")
    a(f"| Primary updates with touches | {f_ir(p['primary'])} | {f_us(t['primary_period_p50_ns'])} | {f_us(t['primary_period_p99_ns'])} |")
    a(f"| Of which touches | {f_ir(p['touch'])} | - | - |")
    a(f"| Primary delta encode | {f_ir(p['encode'])} | {f_us(t['encode_p50_ns'])} | {f_us(t['encode_p99_ns'])} |")
    a(f"| Replica delta apply | {f_ir(p['apply'])} | {f_us(t['apply_p50_ns'])} | {f_us(t['apply_p99_ns'])} |")
    a("")
    pe = ratio(None if p["touch"] is None or p["encode"] is None else p["touch"] + p["encode"], p["event_apply"])
    a(f"{'-' if c3['periods'] is None else format(c3['periods'], ',.0f')} periods. Touches + encode + apply over replay: "
      f"{f_x(c3['delta_ratio'])} in Ir, {f_x(c3['delta_time_ratio'])} in time from the means of the replica case "
      "(where the replay shares the core); on the primary alone, "
      f"touches + encode are {f_x(pe)} of the updates.")
    a("")
    a(f"Bytes per second: deltas {f_mb(t['delta_bytes_per_s'])} ({f_mb(t['delta_zstd_per_s'])} zstd), events "
      f"{f_mb(t['event_bytes_per_s'])} ({f_mb(t['event_zstd_per_s'])} zstd): {f_x(c3['bytes_ratio'])} raw, "
      f"{f_x(c3['zstd_ratio'])} zstd. Takeover into a {'prefaulted ' if t['pretouch_method'] == 'prefault' else ''}"
      f"standby: clone {f_ms(t['takeover_clone_ns'])}, index {f_us(t['takeover_index_ns'])}.")
    a("")

    a("## 4. Checkpoint")
    a("")
    a("Save one checkpoint and load it with a check, to ready (as cell 2). xo_pool_x19_verified loads with the full "
      "check; the rivals decode with their verifiers and rebuild the order-id index. sbe and pool check nothing on "
      "load and are listed for reference.")
    a("")
    join_table(k, [X_VERIFIED] + CKPT_RIVALS + CKPT_REFERENCE, {f: " (reference)" for f in CKPT_REFERENCE})
    a(f"Warm: {f_x(c4['ratio'])} against {c4['rival'] or '-'} ({c4['verdict']}). Warm p50 time: "
      f"{f_x(c4['time_ratio'])} against {c4['time_rival'] or '-'} (report only).")
    a("")
    if c4["jumps"]:
        a("| Every | Checkpoints | Disk | zstd | Jump p50 | Jump max |")
        a("|---:|---:|---:|---:|---:|---:|")
        for e, v in c4["jumps"].items():
            a(f"| {e} s | {v['checkpoints']:.0f} | {f_mb(v['disk_bytes'])} | {f_mb(v['disk_zstd'])} | "
              f"{f_ms(v['jump_p50_ns'])} | {f_ms(v['jump_max_ns'])} |")
        a("")

    a("## 5. Shared-memory publication (report only)")
    a("")
    a("One writer publishes the state every 10 ms; lease readers read the first field in place, copy readers copy "
      "the whole state. No rival library; the line is set after two rounds."
      + (" On macOS the bench's clock counts whole microseconds (0 is under 1 µs)." if card["macos"] else ""))
    a("")
    a("| Run | Publish p50 | Publish p99 | Publish max | vs alone | Lease first p50 | Lease first p99 | Copy first p50 |")
    a("|---|---:|---:|---:|---:|---:|---:|---:|")
    for name, v in c5["runs"].items():
        le, co = v["readers"].get("lease", {}), v["readers"].get("copy", {})
        a(f"| {name} | {f_ms(v['publish_p50_ns'])} | {f_ms(v['publish_p99_ns'])} | {f_ms(v['publish_max_ns'])} | "
          f"{f_x(c5['writer_vs_alone'].get(name)) if name != 'alone' else '-'} | {f_ns(le.get('first_p50_ns'))} | "
          f"{f_ns(le.get('first_p99_ns'))} | {f_us(co.get('first_p50_ns'))} |")
    a("")

    a("## 6. Hot path messages")
    a("")
    a(f"Ir per update for one sender and one receiver (the bench's {HOT_READERS} readers counted once). raw writes "
      "the structs with a type tag and a byte count, and its reader checks both; fixed is the library's fixed "
      f"messages; sbe is SBE. The line is {HOT_LINE}x of raw.")
    a("")
    a("| Packets | raw Ir | fixed Ir | sbe Ir | fixed/raw | sbe/raw | fixed/raw time | Verdict |")
    a("|---|---:|---:|---:|---:|---:|---:|---|")
    for case, v in h.items():
        fm = v["formats"]
        a(f"| {v['label']} | {f_ir(fm['raw']['ir_per_update'])} | {f_ir(fm['fixed']['ir_per_update'])} | "
          f"{f_ir(fm['sbe']['ir_per_update'])} | {f_x(v['fixed_ratio'])} | {f_x(v['sbe_ratio'])} | "
          f"{f_x(v['fixed_time_ratio'])} | {v['verdict']}{line_tail(v, ', ', HOT_LINE)} |")
    a("")
    if c6["ring"]:
        a("Through a shared-memory ring (report only):")
        a("")
        a("| Format | Round trip p50 | Round trip p99 | Read p50 | Runs |")
        a("|---|---:|---:|---:|---:|")
        for f, v in c6["ring"].items():
            a(f"| {f} | {f_ns(v['rtt_p50_ns'])} | {f_ns(v['rtt_p99_ns'])} | {f_ns(v['read_p50_ns'])} | {v['runs']} |")
        a("")
        a(f"Round trip p99, fixed over raw: {f_x(c6['ring_p99_ratio'])}.")
        a("")

    a("## 7. Correctness")
    a("")
    a("| Check | Result | Detail |")
    a("|---|---|---|")
    for ch in c7["checks"]:
        a(f"| {ch['check']} | {'ok' if ch['ok'] else 'FAIL'} | {ch['detail']} |")
    a("")
    return "\n".join(L)


def main():
    if len(sys.argv) != 2:
        sys.stderr.write(__doc__)
        return 2
    d = sys.argv[1]
    time = load_jsonl(os.path.join(d, "time.jsonl"))
    lat = load_jsonl(os.path.join(d, "lat.jsonl"))
    ir = Ir(load_jsonl(os.path.join(d, "ir.jsonl")))
    replica = load_jsonl(os.path.join(d, "replica.jsonl"))
    ckpt = load_jsonl(os.path.join(d, "ckpt.jsonl"))
    ring = load_jsonl(os.path.join(d, "ring.jsonl"))
    handshake = load_json(os.path.join(d, "handshake.json"))
    shm = shm_runs(load_jsonl(os.path.join(d, "shm.jsonl")), d)
    env = []
    env_path = os.path.join(d, "env.txt")
    if os.path.exists(env_path):
        lines = [x.strip() for x in open(env_path) if x.strip()]
        for x in lines:
            if x.startswith("Model name:"):
                env.append(x.split(":", 1)[1].strip())
            elif x.startswith("Apple "):
                env.append(x)
            elif len(x) == 40 and all(ch in "0123456789abcdef" for ch in x):
                env.append("commit " + x[:12])
        if lines and lines[0].startswith("Darwin"):
            env.insert(0, "macOS")
    state = cell_state(ir, time, lat, replica)
    card = {
        "dir": d,
        "env": env,
        "has_ir": bool(ir),
        "macos": bool(env) and env[0] == "macOS",
        "cells": {
            "state": state,
            "join": cell_join(ir, time),
            "replica": cell_replica(ir, replica, state),
            "ckpt": cell_ckpt(ir, time, ckpt),
            "shm": cell_shm(shm),
            "hot": cell_hot(ir, time, ring),
            "checks": cell_checks(time, lat, ir, replica, ckpt, ring, handshake, shm),
        },
    }
    text = md(card)
    with open(os.path.join(d, "scorecard.md"), "w") as f:
        f.write(text + "\n")
    with open(os.path.join(d, "scorecard.json"), "w") as f:
        json.dump(card, f, indent=1, sort_keys=True)
    print(text)
    return 0 if card["cells"]["checks"]["verdict"] == "pass" else 1


if __name__ == "__main__":
    sys.exit(main())
