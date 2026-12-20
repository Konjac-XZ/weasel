"""Run with python -m unittest discover -s msime/tests. No Rime required."""

import io
import json
import sys
import tempfile
import unittest
from contextlib import redirect_stderr
from pathlib import Path
from unittest.mock import patch

import paired_report
from corpus_report import valid_dual


def decision(n, word, context=""):
    start = {
        "top": word,
        "context": context,
        "status": "async-pending",
        "large_status": "async-pending",
        "small_status": "scored",
        "small_index": "1",
        "backend": "dual_best_v3",
        "calls": "LS",
        "same_pool": "yes",
    }
    return {
        "id": n,
        "last": True,
        "gold": "你",
        "prefix": "ni",
        "initial": start,
        "end": dict(start, status="async-unchanged", msime_review_index="1"),
        "action": "skip",
        "first_ms": 1,
        "post_ms": 2,
        "ready_ms": 3,
    }


class PairedTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.cases = self.save(
            "cases",
            [
                {"id": n, "code": "ni", "gold": "你", "source": "gov", "unit": 1}
                for n in (1, 2)
            ],
        )
        self.old = self.save("old", [decision(1, "你"), decision(2, "拟")])
        self.out = self.root / "pairs.json"

    def save(self, name, rows):
        path = self.root / (name + ".jsonl")
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("".join(json.dumps(r) + "\n" for r in rows), encoding="utf8")
        return path

    def compare(self, new, flag="--match"):
        argv = ["paired", "--cases", self.cases, "--out", self.out, flag, self.old, new]
        with (
            patch.object(sys, "argv", list(map(str, argv))),
            redirect_stderr(io.StringIO()),
        ):
            paired_report.main()

    def test_equal_total_can_hide_different_winners(self):
        new = self.save("new", [decision(1, "拟"), decision(2, "你")])
        with self.assertRaises(SystemExit):
            self.compare(new)
        self.assertFalse(self.out.exists())
        self.compare(new, "--pair")
        r = json.loads(self.out.read_bytes())["old -> new"]
        self.assertEqual((r["final_net"], r["final_changed"]), (0, 2))
        self.assertEqual((r["final_corrected"], r["final_lost"]), (1, 1))
        self.assertEqual(r["source_unit"]["gov"]["units"], 1)

    def test_context_change_only(self):
        new = self.save("new", [decision(1, "你", "上文"), decision(2, "拟")])
        with self.assertRaises(SystemExit):
            self.compare(new)
        self.compare(new, "--pair")
        r = json.loads(self.out.read_bytes())["old -> new"]
        self.assertEqual((r["final_changed"], r["context_changed"]), (0, 1))
        self.assertEqual(r["changed_context_by_length"]["0-5"]["n"], 1)

    def test_reject_self_comparison_and_ambiguous_labels(self):
        other = self.save("folder/old", [decision(1, "你"), decision(2, "拟")])
        for path in (self.old, other):
            with self.subTest(path=path), self.assertRaises(SystemExit):
                self.compare(path)

    def test_incomplete_and_reordered_runs(self):
        rows = [decision(1, "你"), decision(2, "拟")]
        for records in (rows[:1], rows[::-1]):
            with self.assertRaises(ValueError):
                self.compare(self.save("new", records))

    def test_invalid_fields(self):
        self.assertTrue(valid_dual(decision(1, "你")))
        for bad in (decision(1, "你", None), decision(1, True), decision(1, "")):
            self.assertFalse(valid_dual(bad))
