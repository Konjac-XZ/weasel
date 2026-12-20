"""Aggregate whole-code replays. Output contains counts and times, never text or codes."""

import argparse
import json
import math
from collections import Counter
from pathlib import Path


def load(path):
    return [
        json.loads(line) for line in path.read_text(encoding="utf-8-sig").splitlines()
    ]


def quantiles(rows):
    ordered = sorted(value for value in rows if value is not None)
    if not ordered:
        return {}
    return {
        f"p{n}": round(ordered[math.ceil(len(ordered) * n / 100) - 1], 3)
        for n in (50, 95, 99)
    }


def top(row, stage="end"):
    return row[stage]["top"]


def correct(row, stage="end"):
    return top(row, stage) == row["gold"]


def index(row):
    item = row["end"]
    return item.get("msime_review_index") or item.get("large_index") or None


def valid_dual(row):
    """Allow protected inputs and full-request hits alongside real dual calls."""
    start, end = row["initial"], row["end"]
    for stage in (start, end):
        if (
            not isinstance(stage.get("top"), str)
            or not stage["top"]
            or not isinstance(stage.get("context"), str)
        ):
            return False
    if start["status"] in {"bypass", "protected-leader"}:
        return (
            not start["backend"]
            and not start["calls"]
            and not start["small_status"]
            and row["action"] is None
            and end == start
        )
    if start["status"] == "async-cached":
        return (
            start["backend"] in {"dual_best_v3", "async_best_v2"}
            and start["calls"] == "L"
            and start["large_status"] == "async-cached"
            and not start["small_status"]
            and row["action"] is None
            and end == start
        )
    if not (
        start["status"] == start["large_status"] == "async-pending"
        and start["backend"] in {"dual_best_v3", "best_v2"}
        and start["calls"] == "LS"
        and start["same_pool"] == "yes"
        and start["context"] == end["context"]
        and start["small_status"] in {"scored", "cached", "timeout"}
    ):
        return False
    if row["action"] == "skip":
        # The callback leaves the initial large_status property untouched.
        return (
            end["status"] == "async-unchanged"
            and end["calls"] == "LS"
            and end["msime_review_index"] == (start["small_index"] or "1")
            and top(row) == top(row, "initial")
        )
    return (
        row["action"] == "refresh"
        and end["calls"] == "LSL"
        and end["status"] == end["large_status"] == "async-cached"
        and end["backend"] in {"dual_best_v3", "async_best_v2"}
    )


def valid_row(row, case):
    first, ready, posted = row["first_ms"], row["ready_ms"], row.get("post_ms")
    durations = (
        first,
        ready,
        posted,
        row.get("preheat_ms"),
        row.get("prefill_lead_ms"),
    )
    return (
        row["last"] is True
        and row["prefix"] == case["code"]
        and row["gold"] == case["gold"]
        and "pending" not in row["end"]["status"]
        and first is not None
        and ready is not None
        and (row.get("preheat_ms") is None or row.get("prefill_lead_ms") is None)
        and all(
            type(v) in (int, float) and math.isfinite(v) and v >= 0
            for v in durations
            if v is not None
        )
        and first <= ready
        and (posted is None or posted <= ready)
        and (posted is None) == (row["action"] is None)
    )


def summary(rows, baseline, cases):
    pairs = list(zip(rows, baseline, strict=True))
    timed = [row for row in rows if row["initial"].get("small_status")]
    fast = Counter(r["initial"]["small_status"] for r in timed)
    heated = [r for r in rows if r.get("preheat_ms") is not None]
    initial = sum(correct(r, "initial") for r in rows)
    final = sum(correct(r) for r in rows)
    scored = {"cached", "scored"}
    both = [
        (r, b)
        for r, b in pairs
        if r["initial"].get("small_status") in scored
        and b["initial"].get("small_status") in scored
    ]
    return {
        "n": len(rows),
        "initial": initial,
        "final": final,
        "initial_pct": round(100 * initial / len(rows), 3),
        "final_pct": round(100 * final / len(rows), 3),
        "listed_in_fixture": sum(cases[r["id"]].get("goldpos", -1) >= 0 for r in rows),
        "final_gained": sum(correct(r) and not correct(b) for r, b in pairs),
        "final_lost": sum(correct(b) and not correct(r) for r, b in pairs),
        "final_changed": sum(top(r) != top(b) for r, b in pairs),
        "review_index_changed": sum(index(r) != index(b) for r, b in pairs),
        "both_scored": len(both),
        "both_initial_changed": sum(
            top(r, "initial") != top(b, "initial") for r, b in both
        ),
        "both_index_changed": sum(
            r["initial"].get("small_index") != b["initial"].get("small_index")
            for r, b in both
        ),
        "reviews_fix": sum(correct(r) and not correct(r, "initial") for r in rows),
        "reviews_spoil": sum(correct(r, "initial") and not correct(r) for r in rows),
        "fast_status": fast,
        "fast_attempts": len(timed),
        "timeout_pct_of_attempts": round(100 * fast["timeout"] / len(timed), 3)
        if timed
        else None,
        "preheated_count": len(heated),
        "preheated_then_ranked": sum(bool(r["initial"]["backend"]) for r in heated),
        "actions": Counter(r["action"] or "none" for r in rows),
        "changed_context": sum(
            r["end"]["context"] != b["end"]["context"] for r, b in pairs
        ),
        "first_ms": quantiles(r["first_ms"] for r in rows),
        "ready_ms": quantiles(r["ready_ms"] for r in rows),
        "final_top_changed": sum(top(r, "initial") != top(r) for r in rows),
        "final_top_available_ms": quantiles(
            r["first_ms"] if top(r, "initial") == top(r) else r["ready_ms"]
            for r in rows
        ),
        "posted_ms": quantiles(r.get("post_ms") for r in rows),
        "warmup_ms": quantiles(r.get("preheat_ms") for r in rows),
        "prefill_lead_ms": quantiles(r.get("prefill_lead_ms") for r in rows),
    }


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cases", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument(
        "--require-dual",
        action="store_true",
        help="require completed dual reviews and successful fast scoring in each run",
    )
    parser.add_argument("logs", type=Path, nargs="+")
    args = parser.parse_args()
    if not __debug__:
        parser.error("Assertions must be enabled")
    records = load(args.cases)
    cases = {case["id"]: case for case in records}
    if not cases or len(cases) != len(records):
        parser.error("expected a nonempty corpus with unique case IDs")
    if len({path.stem for path in args.logs}) != len(args.logs):
        parser.error("log stems must be unique")
    results, baseline = {}, None
    groups = {
        "all": lambda case: True,
        "public": lambda case: case["source"] != "replay",
        "local": lambda case: case["source"] == "replay",
        "reachable_multi": lambda case: (
            case["source"] != "replay"
            and case.get("goldpos", -1) >= 0
            and len(case.get("candidates", [])) > 1
        ),
    }
    for source in ("gov", "kdconv", "crosswoz", "risawoz"):
        groups[source] = lambda case, source=source: case["source"] == source
    for path in args.logs:
        rows = load(path)
        if [r["id"] for r in rows] != list(cases):
            parser.error(f"{path} missing, duplicate, or reordered rows")
        for line, row in enumerate(rows, 1):
            if not valid_row(row, cases[row["id"]]):
                parser.error(
                    f"{path} invalid case, timing or incomplete result on line {line}"
                )
            if args.require_dual and not valid_dual(row):
                parser.error(f"{path} invalid dual result on line {line}")
        if args.require_dual and not any(
            r["initial"]["small_status"] in {"scored", "cached"}
            and r["action"] in {"skip", "refresh"}
            for r in rows
        ):
            parser.error(f"{path} no successful fast decision with completed review")
        if baseline is None:
            baseline = rows
        entry = {}
        for name, condition in groups.items():
            subset = [i for i, r in enumerate(rows) if condition(cases[r["id"]])]
            if subset:
                entry[name] = summary(
                    [rows[i] for i in subset], [baseline[i] for i in subset], cases
                )
        for suffix in ("counts", "stats"):
            record = path.with_suffix(f".{suffix}.json")
            if record.exists():
                entry[suffix] = {
                    k: int(v)
                    for k, v in json.loads(record.read_text(encoding="utf8")).items()
                }
        results[path.stem] = entry
        all_rows = entry["all"]
        print(
            path.stem,
            all_rows["initial"],
            all_rows["final"],
            all_rows["fast_status"].get("timeout", 0),
            all_rows["first_ms"],
            all_rows["ready_ms"],
            "+",
            all_rows["final_gained"],
            "-",
            all_rows["final_lost"],
        )
    args.out.write_text(
        json.dumps(results, ensure_ascii=False, indent=2) + "\n", encoding="utf8"
    )


if __name__ == "__main__":
    main()
