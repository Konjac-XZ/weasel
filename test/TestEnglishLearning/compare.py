"""Compare two candidate_replay builds against fresh, isolated Moran fixtures."""
import argparse
from contextlib import ExitStack
import hashlib
import json
import math
from pathlib import Path
import random
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
CASES = HERE.parent / "TestSentenceSearch/replay_cases.tsv"


def corpus():
    groups = {"single": [], "prefix": [], "suffix": []}
    for row in CASES.read_text(encoding="utf-8").splitlines():
        kind, reference, code = row.split("\t")
        assert len(code) == 2 * len(reference) and code.isalpha()
        groups[kind].append((reference, code))
    matrix = [(a + b, x + y) for a, x in groups["prefix"] for b, y in groups["suffix"]]
    random.Random(20261219).shuffle(matrix)
    return groups["single"], matrix


def prepare(src, dst, backend=None, options=""):
    """Copy static resources only. No live DBs, custom phrases or native modules."""
    dst.mkdir()
    build = dst / "build"
    build.mkdir()
    lua = dst / "lua"
    lua.mkdir()
    if not backend:
        for path in (src / "build").iterdir():
            if path.suffix in (".bin", ".yaml"):
                shutil.copyfile(path, build / path.name)
        for path in (src / "lua").iterdir():
            if path.suffix in (".lua", ".txt") and not path.name.startswith("msime"):
                shutil.copyfile(path, lua / path.name)
        # The old isolated test bundle predates the switch to the Lua
        # KeyEvent.modifier property. Normalize both copies, never the source.
        processor = lua / "moran_processor.lua"
        script = processor.read_text(encoding="utf-8")
        if "key:modifier()" in script:
            processor.write_text(script.replace("key:modifier()", "key.modifier"),
                                 encoding="utf-8")
        shutil.copytree(src / "opencc", dst / "opencc")
        shutil.copyfile(src / "zh-hans-t-essay-bgw.gram", dst / "zh-hans-t-essay-bgw.gram")
        schema = build / "moran.schema.yaml"
        text = schema.read_text(encoding="utf-8")
        text = "".join(line for line in text.splitlines(True)
                       if "@*msime" not in line and "native_module:" not in line)
        schema.write_text(text.replace("\nsmart:\n", "\nsmart:\n" + options), encoding="utf-8")
        return
    for path in (src / "build").glob("moran_english.*.bin"):
        shutil.copyfile(path, build / path.name)
    shutil.copyfile(HERE / "replay_seed.lua", lua / "replay_seed.lua")
    (build / "default.yaml").write_text("schema_list: [{schema: replay}]\n", encoding="utf-8")
    (build / "replay.schema.yaml").write_text(f"""\
schema: {{schema_id: replay, name: replay, version: '1'}}
engine:
  processors: ["lua_processor@*replay_seed", speller, selector, navigator, express_editor]
  segmentors: [abc_segmentor]
  translators: ["table_translator@english"]
speller:
  alphabet: abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ
menu:
  page_size: 9
english:
  dictionary: moran_english
  enable_sentence: false
  enable_user_dict: true
  db_class: {backend}
  completion_order: adaptive
  case_insensitive: true
  learn_unknown_on_space: true
{options}""", encoding="utf-8")


def seed(user, count):
    # Broad, narrow and empty prefixes. Include mixed case and duplicate texts.
    expected = set()
    with (user / "seed.tsv").open("w", encoding="utf-8") as f:
        for i in range(count):
            code = ("qa" if i % 5 == 0 else "xy") + "".join(
                chr(97 + i // 26**j % 26) for j in range(4))
            text = "Repeated" if i % 113 == 0 else code.capitalize()
            if code.startswith("qa"):
                expected.add(text)
            f.write(f"{code.upper() if i % 3 else code}\t{text}\t{1 + i % 23}\n")
        f.write("QZxv\tExact\t2\nqzxvExtra\tCompletion\t80\n")
    return expected


def decode(line):
    ns, *fields = line.rstrip(b"\r\n").split(b"\t")
    return int(ns) / 1e6, [bytes.fromhex(x.decode()).decode() for x in fields]


def run(binary, user, shared, schema, operations):
    commands = "".join(f"{op} {limit} {code}\n" for _, op, limit, code in operations)
    result = subprocess.run([binary / "candidate_replay.exe", user, shared, schema],
                            cwd=user, input=commands.encode(), capture_output=True,
                            timeout=900)
    if result.returncode:
        raise RuntimeError(f"{binary}: {result.returncode} {result.stderr[-1500:]!r}")
    rows = [decode(line) for line in result.stdout.splitlines()]
    expected = sum(len(code) if op == "type" else 0 if op == "seed" else
                   2 if op in ("learn", "metrics", "details") else 1
                   for _, op, _, code in operations)
    if len(rows) != expected:
        raise RuntimeError(f"expected {expected} outputs, received {len(rows)}")
    return rows


def smoke(binary, args, backend):
    """Exercise multiple Memory observers and check the result after reopening."""
    with tempfile.TemporaryDirectory(dir=args.output.resolve()) as work:
        user = Path(work) / "user"
        prepare(args.fixture, user)
        path = user / "build/moran.schema.yaml"
        schema = path.read_text(encoding="utf-8")
        if "@*english_test_probe" not in schema or "\nenglish:\n" not in schema:
            raise RuntimeError("--smoke requires the prepared English test fixture")
        path.write_text(schema.replace("\nenglish:\n", f"\nenglish:\n  db_class: {backend}\n"),
                        encoding="utf-8")
        shared = args.shared.resolve()
        result = subprocess.run([binary / "english_api_smoke.exe", user, shared, user],
                                cwd=user, capture_output=True, timeout=120)
        if result.returncode:
            raise RuntimeError(f"{backend} smoke failed: {result.stderr[-1500:]!r}")
        rows = run(binary, user, shared, "moran", [("", "query", 3, "QzxvShared")])
        if rows[0][1][3::2] != ["QzxvSharedSecond"]:
            raise RuntimeError(f"{backend} deleted the wrong word after reopen")
        return result.stdout.decode().strip()


def moran_ops(short):
    single, matrix = corpus()
    ops = [("single", "query", 18, code) for _, code in single]
    ops += [("matrix", "query", 18, code) for _, code in matrix[:20 if short else None]]
    ops += [("keys", "type", 9, code) for _, code in single[:3 if short else None]]
    ops += [("mixed", "type", 9, code) for code in
            ("Computer", "coMputer", "APple", "QzxvNative", "niHao", "API", "hello")]
    return ops


def paired_moran(binaries, args, iteration):
    """Alternate which process runs first on every input, including typed sequences."""
    ops = moran_ops(args.short)
    queries = sum(op == "query" for _, op, _, _ in ops)
    streams = {}
    rows = {side: [] for side in binaries}
    with ExitStack() as stack:
        for side, binary in binaries.items():
            work = stack.enter_context(tempfile.TemporaryDirectory(dir=args.output.resolve()))
            user = Path(work) / "user"
            prepare(args.fixture, user)
            process = subprocess.Popen(
                [binary / "candidate_replay.exe", user, args.shared.resolve(), "moran"],
                cwd=user, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
            streams[side] = stack.enter_context(process)
        for i, (_, op, limit, code) in enumerate(ops):
            for side in list(streams)[::(-1 if (iteration + i) % 2 else 1)]:
                process = streams[side]
                process.stdin.write(f"{op} {limit} {code}\n".encode())
                process.stdin.flush()
                for _ in range(len(code) if op == "type" else 1):
                    line = process.stdout.readline()
                    if not line:
                        raise RuntimeError(f"{side} exited before replying to {code}")
                    rows[side].append(decode(line))
        for side, process in streams.items():
            process.stdin.close()
            if process.wait(timeout=30):
                raise RuntimeError(f"{side} failed during shutdown")
            if not all(fields[3:] for _, fields in rows[side][:queries]):
                raise RuntimeError("missing Chinese candidates")
    return ops, rows


def exercise(binary, user, shared, suite, history, short):
    single, matrix = corpus()
    if suite == "scores":
        ops = [("diagnostic", "details", 18, f"{code} {ref}")
               for ref, code in single + matrix[:20 if short else None]]
        rows = run(binary, user, shared, "moran", ops)
        if not any(fields[0] for _, fields in rows[1::2]):
            raise RuntimeError("no sentence diagnostics were reported")
        return ops, rows
    expected = seed(user, history)
    ops = [("seed", "seed", 0, str(history + 2)), ("cold", "query", 9, "Qzxv")]
    for i in range(4 if short else 40):
        ops += [("wide", "query", 9, "qa" if i % 2 else "QA"),
                ("narrow", "query", 9, "qaaf"),
                ("learn", "learn", 9, "qzxv"),
                ("after_learn", "query", 9, "QZXV")]
    ops += [("deep", "query", history + 10000, "qa"),
            ("delete", "delete", 9, "Qzxv"),
            ("after_delete", "query", 9, "qzxv")]
    rows = run(binary, user, shared, "replay", ops)
    reopen = [("reopen", "query", 9, "qzxv")]
    rows += run(binary, user, shared, "replay", reopen)
    if (rows[0][1][3:7:2] != ["Completion", "Exact"] or
            rows[-2][1][3::2] != ["Exact"] or rows[-1][1][3::2] != ["Exact"]):
        raise RuntimeError("learning, deletion or persistence failed")
    deep = rows[-4][1][3::2]
    if set(deep[:len(expected)]) != expected or len(set(deep)) != len(deep):
        raise RuntimeError("truncated or duplicate candidates on later pages")
    return ops + reopen, rows


def summary(suite, ops, rows):
    timings = {}
    pos = 0
    for label, op, _, code in ops:
        if op == "seed":
            continue
        length = len(code) if op == "type" else 1
        timings.setdefault(label, []).extend(t for t, _ in rows[pos:pos + length])
        pos += length + (op in ("learn", "details"))
    report = {}
    for label, values in timings.items():
        values.sort()
        report[label] = {"n": len(values), "p50_ms": values[len(values) // 2],
                         "p95_ms": values[math.ceil(.95 * len(values)) - 1]}
    if suite == "moran":
        offset = 0
        for key, refs in zip(("single", "matrix"), corpus()):
            n = report[key]["n"]
            for k in (1, 5):
                report[key][f"top{k}"] = sum(
                    ref in row[3:3 + 2 * k:2]
                    for (ref, _), (_, row) in zip(refs[:n], rows[offset:offset + n]))
            offset += n
    elif suite == "scores":
        details = [json.loads(fields[0]) for _, fields in rows[1::2] if fields[0]]
        report["diagnostic"]["graphs"] = len(details)
        report["diagnostic"]["sentences"] = sum(map(len, details))
    else:
        report["deep"]["candidates"] = len(rows[-4][1][3::2])
    return report


def main():
    p = argparse.ArgumentParser()
    for key in ("before", "after", "fixture", "shared", "output"):
        p.add_argument("--" + key, type=Path, required=True)
    p.add_argument("--short", action="store_true")
    p.add_argument("--smoke", action="store_true",
                   help="also check native and Lua learning on the new DLL")
    p.add_argument("--rounds", type=int, default=1)
    p.add_argument("--suite", nargs="+", choices=["moran", "scores", "userdb", "plain_userdb"],
                   default=["moran", "userdb", "plain_userdb"])
    args = p.parse_args()
    if args.rounds < 1:
        p.error("--rounds must be positive")
    args.output.mkdir(parents=True, exist_ok=False)
    history = 1000 if args.short else 50000
    binaries = {"before": args.before.resolve(), "after": args.after.resolve()}
    sha = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
    report = {"dll": {k: sha(v / "rime.dll") for k, v in binaries.items()},
              "corpus": sha(CASES), "history": history, "runs": []}
    if args.smoke:
        report["smoke"] = {db: smoke(binaries["after"], args, db)
                           for db in ("userdb", "plain_userdb")}
        print(json.dumps(report["smoke"]), flush=True)
    for iteration in range(args.rounds):
        for suite in args.suite:
            pair = {"suite": suite, "round": iteration}
            outputs = {}
            if suite == "moran":
                ops, paired = paired_moran(binaries, args, iteration)
            for side in list(binaries)[::(-1 if iteration % 2 else 1)]:
                if suite == "moran":
                    rows = paired[side]
                else:
                    with tempfile.TemporaryDirectory(dir=args.output.resolve()) as work:
                        user = Path(work) / "user"
                        prepare(args.fixture, user, None if suite == "scores" else suite)
                        ops, rows = exercise(binaries[side], user, args.shared.resolve(),
                                             suite, history, args.short)
                pair[side] = summary(suite, ops, rows)
                outputs[side] = [fields for _, fields in rows]
                (args.output / f"{suite}-{iteration}-{side}.json").write_text(
                    json.dumps(rows, ensure_ascii=False), encoding="utf-8")
            diffs = [i for i, (a, b) in enumerate(zip(outputs["before"], outputs["after"]))
                     if a != b]
            pair["different"] = diffs
            report["runs"].append(pair)
            (args.output / "summary.json").write_text(json.dumps(report, indent=2))
            print(json.dumps(pair), flush=True)
    if any(r["different"] for r in report["runs"]):
        raise SystemExit("candidate replay mismatch")


if __name__ == "__main__":
    main()
