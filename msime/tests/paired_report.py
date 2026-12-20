"""Compare settled dual-model runs by input, context length and source unit."""

import argparse
import json
from collections import Counter, defaultdict
from functools import cache
from pathlib import Path
from typing import NamedTuple

from corpus_report import load, top, valid_dual, valid_row


class Decision(NamedTuple):
    first: str
    final: str
    context: str
    scored: bool


def length_band(n):
    if n <= 5:
        return "0-5"
    if n <= 24:
        return "6-24"
    return "25-64" if n <= 64 else "65+"


def decisions(path, cases):
    rows = load(path)
    if len(rows) != len(cases):
        raise ValueError(f"{path} does not contain the full corpus")
    result = []
    for line, (row, case) in enumerate(zip(rows, cases, strict=True), 1):
        if row["id"] != case["id"] or not valid_row(row, case) or not valid_dual(row):
            raise ValueError(f"{path} reordered or invalid decision on line {line}")
        # Keep only the fields needed for subsequent pairs.
        result.append(
            Decision(
                top(row, "initial"),
                top(row),
                row["end"]["context"],
                row["initial"]["small_status"] in ("scored", "cached"),
            )
        )
    if not any(r.scored for r in result):
        raise ValueError(f"{path} has no successful fast decisions")
    return result


def compare(before, after, cases):
    counts = Counter(
        n=len(cases),
        first_changed=0,
        first_corrected=0,
        first_lost=0,
        final_changed=0,
        final_corrected=0,
        final_lost=0,
        context_changed=0,
        fast_both=0,
        fast_both_first_changed=0,
        fast_both_first_net=0,
    )
    lengths = defaultdict(Counter)
    units = defaultdict(Counter)
    for a, b, case in zip(before, after, cases, strict=True):
        gold = case["gold"]
        for stage, old, new in (
            ("first", a.first, b.first),
            ("final", a.final, b.final),
        ):
            counts[stage + "_changed"] += old != new
            counts[stage + "_corrected"] += new == gold and old != gold
            counts[stage + "_lost"] += old == gold and new != gold
        if a.scored and b.scored:
            counts["fast_both"] += 1
            counts["fast_both_first_changed"] += a.first != b.first
            counts["fast_both_first_net"] += (b.first == gold) - (a.first == gold)
        net = (b.final == gold) - (a.final == gold)
        if case["source"] != "replay" and case.get("unit") is not None:
            units[case["source"]][case["unit"]] += net
        if a.context != b.context:
            counts["context_changed"] += 1
            band = length_band(len(b.context))
            lengths[band]["n"] += 1
            lengths[band]["gained"] += net > 0
            lengths[band]["lost"] += net < 0
    for stage in ("first", "final"):
        counts[stage + "_net"] = counts[stage + "_corrected"] - counts[stage + "_lost"]
    return {
        **counts,
        "changed_context_by_length": dict(lengths),
        "source_unit": {
            name: {
                "units": len(group),
                "improved": sum(x > 0 for x in group.values()),
                "regressed": sum(x < 0 for x in group.values()),
                "net": sum(group.values()),
            }
            for name, group in units.items()
        },
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cases", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    for mode in ("pair", "match"):
        parser.add_argument(
            "--" + mode,
            nargs=2,
            metavar=("OLD", "NEW"),
            type=Path,
            action="append",
            default=[],
        )
    args = parser.parse_args()
    cases = load(args.cases)
    if not cases or len({c["id"] for c in cases}) != len(cases):
        parser.error("expected nonempty cases with unique IDs")
    if not (args.pair or args.match):
        parser.error("supply --pair or --match")

    @cache
    def read(path):
        return decisions(path, cases)

    report = {}
    sources = {}
    for require_match, pairs in ((False, args.pair), (True, args.match)):
        for a, b in pairs:
            if a.samefile(b):
                parser.error(f"cannot compare a run with itself: {a}")
            for path in (a, b):
                known = sources.setdefault(path.stem, path)
                if known != path and not known.samefile(path):
                    parser.error(f"ambiguous log stem {path.stem}")
            label = f"{a.stem} -> {b.stem}"
            if label in report:
                parser.error(f"duplicate comparison {label}")
            result = compare(read(a), read(b), cases)
            if require_match and (result["final_changed"] or result["context_changed"]):
                parser.error(f"{label} changed the final first choice or context")
            report[label] = result
    with args.out.open("x", encoding="utf-8") as f:
        json.dump(report, f, ensure_ascii=False, indent=2)
        f.write("\n")


if __name__ == "__main__":
    main()
