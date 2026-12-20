"""Make repeatable whole-code or local keystroke inputs without a live profile."""

import argparse
import csv
import gzip
import json
import re
from pathlib import Path

LOCAL = Path(__file__).resolve().parents[2] / "test/TestSentenceSearch/replay_cases.tsv"
INITIALS = {"zh": "v", "ch": "i", "sh": "u"}
FINALS = {
    syllable: key
    for key, syllables in (
        ("q", "iu"),
        ("z", "ei"),
        ("r", "uan"),
        ("t", "ue ve"),
        ("p", "un"),
        ("o", "uo"),
        ("x", "ie"),
        ("s", "ong iong"),
        ("l", "ai"),
        ("f", "en"),
        ("g", "eng"),
        ("h", "ang"),
        ("j", "an"),
        ("k", "ao"),
        ("y", "ing uai"),
        ("d", "iang uang"),
        ("b", "ou"),
        ("w", "ia ua"),
        ("c", "iao"),
        ("v", "ui"),
        ("n", "in"),
        ("m", "ian"),
    )
    for syllable in syllables.split()
}


def moran(reading):
    p = reading.lower().replace("ü", "v").replace("u:", "v")
    if p in ("a", "o", "e"):
        return p * 2
    if p in ("ai", "an", "ao", "ei", "en", "er", "ou"):
        return p
    if p in ("ang", "eng"):
        return p[0] + FINALS[p]
    if not re.fullmatch("[a-z]{2,6}", p) or p in ("ng", "hm", "hng"):
        raise ValueError(f"Unsupported reading {reading!r}")
    onset = p[:2] if p[:2] in INITIALS else p[0]
    final = p[len(onset) :]
    code = INITIALS.get(onset, onset) + FINALS.get(final, final)
    if len(code) != 2:
        raise ValueError(f"Unsupported reading {reading!r}")
    return code


def cases(samples, local):
    if samples:
        with gzip.open(samples, "rt", encoding="utf-8-sig") as stream:
            for line in stream:
                sample = json.loads(line)
                if sample["style"] == "full":
                    yield {
                        "id": sample["id"],
                        "gold": sample["gold"],
                        "code": "".join(map(moran, sample["readings"])),
                        "source": sample["source"],
                        "unit": sample.get("unit"),
                        "context": sample["context"],
                    }
    seen = set()
    with local.open(encoding="utf-8-sig", newline="") as stream:
        for i, (_, gold, code) in enumerate(csv.reader(stream, delimiter="\t")):
            if (gold, code) in seen:
                continue
            seen.add((gold, code))
            yield {
                "id": f"local-{i:03}",
                "gold": gold,
                "code": code,
                "context": "",
                "source": "replay",
            }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--samples", type=Path, help="sentences-ctx-v1 sampled.jsonl.gz"
    )
    parser.add_argument("--local", type=Path, default=LOCAL)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    rows = list(cases(args.samples, args.local))
    if not rows or len({r["id"] for r in rows}) != len(rows):
        parser.error("Expected nonempty input with unique IDs")
    for row in rows:
        if not row["gold"] or not re.fullmatch("[a-z]+", row["code"]):
            parser.error(f"Invalid spelling or gold text in {row['id']}")
    with args.out.open("x", encoding="utf-8") as out:
        for row in rows:
            print(json.dumps(row, ensure_ascii=False), file=out)
    print(f"Wrote {len(rows)} cases to {args.out}")


if __name__ == "__main__":
    main()
