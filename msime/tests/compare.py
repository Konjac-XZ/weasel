"""Compare serialized replay logs. Nearest-rank percentiles, no data trimming."""

import argparse
import json
import math
from collections import Counter
from pathlib import Path

p = argparse.ArgumentParser()
p.add_argument("paths", type=Path, nargs="+")
p.add_argument(
    "--match",
    action="store_true",
    help="require equal final suggestions and model context",
)
p.add_argument("--expect", choices=["best_v2", "async_best_v2", "dual_best_v3"])
p.add_argument("--require-stale", action="store_true")
args = p.parse_args()
if not __debug__:
    p.error("Assertions must be enabled")


def metrics(xs):
    a = sorted(xs)
    return (
        {f"p{q}": round(a[math.ceil(len(a) * q / 100) - 1], 3) for q in (50, 95, 99)}
        if a
        else {}
    )


base = baseline_inputs = None
for path in args.paths:
    rows = [json.loads(x) for x in path.read_text(encoding="utf8").splitlines()]
    finals = [r for r in rows if r["last"]]
    assert finals and all("pending" not in r["end"]["status"] for r in finals)
    if args.match:
        inputs = [(r["seq"], r["id"], r["prefix"], r["last"], r["gold"]) for r in rows]
        # Comparing just the last key can hide dropped or repeated earlier keys.
        assert len({i[:3] for i in inputs}) == len(inputs), f"Duplicate input in {path}"
        assert (
            len({r["seq"] for r in rows})
            == len({r["seq"] for r in finals})
            == len(finals)
        ), f"Missing or duplicate last key in {path}"
        if baseline_inputs is None:
            baseline_inputs = inputs
        assert inputs == baseline_inputs, (
            f"Input sequence or gold text differs in {path}"
        )
    countfile = path.with_suffix(".counts.json")
    counts = (
        json.loads(countfile.read_text(encoding="utf8")) if countfile.exists() else {}
    )
    if args.require_stale:
        assert counts.get("disposed_stale", 0) > 0
    if args.expect:
        assert all(r["end"]["backend"] == args.expect for r in finals)
    ok = lambda r, k: r[k]["top"] == r["gold"]
    indexed = {
        (r["seq"], r["id"], r["prefix"]): (r["end"]["top"], r["end"]["context"])
        for r in finals
    }
    if base is None:
        base = indexed
    diff = [
        (k, base.get(k), indexed.get(k))
        for k in sorted(base.keys() | indexed.keys())
        if base.get(k) != indexed.get(k)
    ]
    print(
        json.dumps(
            {
                "path": str(path),
                "keys": len(rows),
                "final": len(finals),
                "status": Counter(r["end"]["status"] for r in finals),
                "observed": sum(bool(r["end"]["backend"]) for r in finals),
                "top1": sum(ok(r, "end") for r in finals if r["gold"]),
                "rescued": sum(ok(r, "end") and not ok(r, "initial") for r in finals),
                "spoiled": sum(ok(r, "initial") and not ok(r, "end") for r in finals),
                "small_status": Counter(
                    r["initial"]["small_status"]
                    for r in rows
                    if r["initial"].get("small_status")
                ),
                "large_status": Counter(
                    (
                        "async-unchanged"
                        if r["end"]["status"] == "async-unchanged"
                        else r["end"]["large_status"]
                    )
                    for r in rows
                    if r["end"].get("large_status")
                ),
                "initial_top1": sum(ok(r, "initial") for r in finals if r["gold"]),
                "actions": Counter(r["action"] for r in rows if r.get("action")),
                "timing_by_action": {
                    action: {
                        field: metrics(
                            r[field]
                            for r in rows
                            if r.get("action") == action and r.get(field) is not None
                        )
                        for field in ["post_ms", "callback_ms", "review_ms", "ready_ms"]
                    }
                    for action in ["skip", "refresh"]
                },
                "first_ms": metrics(r["first_ms"] for r in rows),
                "gap_ms": metrics(
                    r["gap_ms"] for r in rows if r.get("gap_ms") is not None
                ),
                "final_ready_ms": metrics(r["ready_ms"] for r in finals),
                "final_top_changed": sum(
                    r["initial"]["top"] != r["end"]["top"] for r in finals
                ),
                # Earliest read of the text that ultimately wins. A background
                # confirmation can arrive later without changing that text.
                "final_top_available_ms": metrics(
                    r["first_ms"]
                    if r["initial"]["top"] == r["end"]["top"]
                    else r["ready_ms"]
                    for r in finals
                ),
                "final_post_ms": metrics(
                    r["post_ms"] for r in finals if r["post_ms"] is not None
                ),
                "counts": counts,
                "diff": diff,
            },
            ensure_ascii=False,
        )
    )
    if args.match:
        assert not diff
