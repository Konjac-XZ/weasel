"""Replay through an isolated real librime instance, with a versioned Weasel async host."""

import argparse
import ctypes as c
import json
import os
import queue
import re
import shutil
import subprocess
import sys
import tempfile
import time
from collections import Counter
from pathlib import Path

here = Path(__file__).resolve().parent
parser = argparse.ArgumentParser()
for name in ["pool", "dll", "lua", "model", "fallback", "out"]:
    parser.add_argument("--" + name, type=Path, required=True)
parser.add_argument(
    "--header", type=Path, default=here.parents[1] / "librime/src/rime_api.h"
)
parser.add_argument("--cases", type=Path, default=here / "cases.jsonl")
parser.add_argument(
    "--core", type=Path, help="alternative x64 rime.dll, leaving the fixture intact"
)
parser.add_argument(
    "--corpus",
    action="store_true",
    help="use joined.jsonl records and submit complete Moran codes in independent compositions",
)
parser.add_argument(
    "--whole",
    action="store_true",
    help="set the complete code instead of typing prefixes",
)
parser.add_argument("--verify", action="store_true")
parser.add_argument(
    "--verify-commits",
    action="store_true",
    help="Check real commits, protected input, editing, and session boundaries",
)
parser.add_argument("--legacy-context", action="store_true")
parser.add_argument("--no-adaptive", action="store_true")
parser.add_argument("--no-prefill", action="store_true")
parser.add_argument("--cold-limit", type=int, default=8)
parser.add_argument(
    "--preheat",
    action="store_true",
    help="Wait for both simulated commit prefills before timing each independent case",
)
parser.add_argument(
    "--prefill-lead-ms",
    type=int,
    help="Schedule prefill this many ms before typing, without waiting for completion",
)
parser.add_argument("--require-reuse", action="store_true")
parser.add_argument("--interval-ms", type=float, default=0)
parser.add_argument(
    "--mode", choices=["async", "fallback", "sync", "dual"], default="async"
)
parser.add_argument("--budget-ms", type=int, default=50)
parser.add_argument("--repeats", type=int, default=1)
parser.add_argument("--settle", action="store_true")
parser.add_argument(
    "--hold",
    action="store_true",
    help="hold earlier results until a new key invalidates them",
)
parser.add_argument(
    "--missing",
    choices=["small", "large"],
    help="simulate one missing weight in dual mode",
)
parser.add_argument(
    "--require-restore",
    action="store_true",
    help="require a real early promotion reversed by the large model",
)
parser.add_argument(
    "--require-skip",
    action="store_true",
    help="verify multiple completed reviews without recomposition",
)
args = parser.parse_args()
if args.corpus:
    args.whole = True
    # These are independent compositions. Identical source contexts and
    # overlapping codes across two rows must not masquerade as rapid typing.
    args.no_adaptive = True
if args.require_skip and (args.mode != "dual" or args.missing):
    parser.error("--require-skip needs dual mode and both models")
dual = args.mode == "dual"
if (args.missing or args.require_restore) and not dual:
    parser.error("--missing and --require-restore are dual mode checks")
if args.prefill_lead_ms is not None and (args.preheat or args.prefill_lead_ms < 0):
    parser.error("Use a nonnegative --prefill-lead-ms without --preheat")
simulate_prefill = args.preheat or args.prefill_lead_ms is not None
if simulate_prefill and (not dual or args.missing or args.no_prefill):
    parser.error(
        "Simulated prefill needs dual mode with both models and prefill enabled"
    )
if not 0 <= args.budget_ms <= 50 or not 0 <= args.cold_limit <= 64:
    parser.error("Expected 0..50 ms budget and 0..64 characters of fast context")
primary = args.mode == "async" or (dual and args.missing != "large")
if not __debug__:
    parser.error("Assertions must be enabled")
if args.hold and args.settle:
    parser.error("Use --hold or --settle separately")
if args.repeats < 1:
    parser.error("Expected positive repeats")
args.out.parent.mkdir(parents=True, exist_ok=True)
sys.stdout.reconfigure(encoding="utf8")
pool = args.pool.resolve()
if "MORAN_TEST_PARENT" not in os.environ:
    with tempfile.TemporaryDirectory(prefix="moran-") as td:
        proc = subprocess.run(
            [sys.executable, *sys.argv],
            timeout=3600 if args.corpus else 600,
            check=False,
            env={**os.environ, "MORAN_TEST_PARENT": td},
        )
    sys.exit(proc.returncode)
run = Path(os.environ["MORAN_TEST_PARENT"]) / "run"
run.mkdir()
u = run / "u"
(run / "logs").mkdir()


def link(src, dst):
    try:
        os.link(src, dst)
    except OSError:
        shutil.copy2(src, dst)


for sub in ["build", "lua", "opencc"]:
    shutil.copytree(
        pool / "u" / sub,
        u / sub,
        copy_function=lambda s, t: (
            link(s, t) if s.endswith(".bin") else shutil.copy2(s, t)
        ),
    )
for gram in (pool / "u").glob("*.gram"):
    link(gram, u / gram.name)
shutil.copy2(args.lua, u / "lua/production.lua")
history = args.lua.with_name("msime_history_v3.lua")
if history.exists():
    shutil.copy2(history, u / "lua/msime_history_v3.lua")
shutil.copy2(here / "probe.lua", u / "lua/msime_filter.lua")
shutil.copy2(args.dll, u / "lua/bench.dll")
schema = u / "build/moran.schema.yaml"
s = schema.read_text(encoding="utf8")
assert re.search("^msime:$", s, re.MULTILINE)
# The running profile has a history boundary processor after ascii_composer.
# Include it in both halves of a comparison, even with older offline fixtures.
processor = "msime_history_v3" if history.exists() else "msime_history"
s = re.sub(
    r'^    - "?lua_processor@\*msime_history(?:_v[0-9]+)?\*processor"?\n',
    "",
    s,
    flags=re.MULTILINE,
)
s, inserted = re.subn(
    r'^(    - "?ascii_composer"?)$',
    rf'\1\n    - "lua_processor@*{processor}*processor"',
    s,
    flags=re.MULTILINE,
)
assert inserted == 1
model = (
    args.model.resolve()
    if args.mode != "fallback" and args.missing != "large"
    else run / "missing.safetensors"
)
small = (
    args.fallback.resolve()
    if args.missing != "small"
    else run / "missing-small.safetensors"
)
assert (args.missing == "small" or small.is_file()) and (
    args.mode == "fallback" or args.missing == "large" or model.is_file()
)
if dual and not args.missing:
    assert not model.samefile(small), "dual requires distinct weights"
small_key = "model_8m" if dual else "model_4m"
s = re.sub(
    r"^msime:\n(?:  .*\n)+",
    f"""msime:
  native_module: "{(u / "lua/bench.dll").as_posix()}"
  {small_key}: "{small.as_posix()}"
  model_25m: "{model.as_posix()}"
  async: {str(args.mode != "sync").lower()}
  budget_ms: {args.budget_ms}
  fast_cold_context: {args.cold_limit}
  continuous_context: {str(not args.legacy_context).lower()}
  adaptive_review: {str(not args.no_adaptive).lower()}
  prefill: {str(not args.no_prefill).lower()}
  contextual_words: true
  debug: true
  dual: {str(dual).lower()}
  scan_limit: 32
""",
    s,
    flags=re.MULTILINE,
)
schema.write_text(s, encoding="utf8")
clock = time.perf_counter
P, S, I = c.c_void_p, c.c_char_p, c.c_int
dll = c.CDLL(str((args.core or pool / "rime.dll").absolute()))
dll.rime_get_api.restype = c.POINTER(P)
a = dll.rime_get_api()
names = re.findall(
    r"\(\*(\w+)\)",
    args.header.read_text(encoding="utf8").split("RIME_FLAVORED(rime_api_t) {")[1],
)


def fn(name, rest, *args):
    return c.CFUNCTYPE(rest, *args)(a[names.index(name) + 1])


class Traits(c.Structure):
    _fields_ = (
        [("size", I)]
        + [(n, S) for n in ["shared", "user", "d", "code", "v", "app"]]
        + [("modules", P), ("level", I), ("log", S), ("pre", S), ("stage", S)]
    )


tr = Traits(
    c.sizeof(Traits) - 4,
    bytes((pool / "s").absolute()),
    bytes(u.absolute()),
    app=b"rime.pool",
    level=1,
    log=bytes((run / "logs").absolute()),
)
fn("setup", None, P)(c.byref(tr))
q = queue.Queue()
sid = 0
F = c.CFUNCTYPE
U = c.c_uint64


class Async(c.Structure):
    _fields_ = [
        ("size", I),
        ("session", F(P)),
        ("capture", F(U, P)),
        ("post", F(I, P, U, P, P, P)),
    ]


revision = 1
counts = Counter()


def enqueue(session, ticket, apply, dispose, res):
    if session != sid or ticket != revision:
        counts["declined"] += 1
        return 0
    q.put((ticket, apply, dispose, res, time.perf_counter()))
    return 1


api = Async(
    c.sizeof(Async) - 4,
    F(P)(lambda: sid),
    F(U, P)(lambda session: revision if session == sid else 0),
    F(I, P, U, P, P, P)(enqueue),
)


class Mod(c.Structure):
    _fields_ = [
        ("size", I),
        ("name", S),
        ("init", F(None)),
        ("end", F(None)),
        ("api", F(P)),
    ]


mod = Mod(
    c.sizeof(Mod) - 4,
    b"weasel_async",
    F(None)(lambda: None),
    F(None)(lambda: None),
    F(P)(lambda: c.addressof(api)),
)
assert fn("register_module", I, P)(c.byref(mod))


class Candidate(c.Structure):
    _fields_ = [("text", S), ("comment", S), ("other", P)]


class Composition(c.Structure):
    _fields_ = [("data", I * 4), ("preedit", S)]


class Menu(c.Structure):
    _fields_ = [
        ("data", I * 4),
        ("n", I),
        ("candidates", c.POINTER(Candidate)),
        ("keys", S),
    ]


class Context(c.Structure):
    _fields_ = [
        ("size", I),
        ("comp", Composition),
        ("menu", Menu),
        ("preview", S),
        ("labels", P),
    ]


def prop(name, value=None):
    if value is not None:
        fn("set_property", None, P, S, S)(sid, name.encode(), value.encode())
        return
    buf = c.create_string_buffer(8192)
    fn("get_property", I, P, S, P, c.c_size_t)(sid, name.encode(), buf, len(buf))
    return buf.value.decode()


dual_keys = (
    [
        "calls",
        "same_pool",
        "original",
        "large_index",
        "small_index",
        "msime_review_index",
        "large_status",
        "small_status",
        "large_pick",
        "small_pick",
        "large_ms",
        "small_ms",
        "msime_margin",
        "msime_delay_ms",
    ]
    if dual
    else []
)


def pending(v):
    return (
        v["status"] != "async-unchanged"
        and "pending" in v["large_status" if dual else "status"]
    )


def view():
    ctx = Context(c.sizeof(Context) - 4)
    assert fn("get_context", I, P, P)(sid, c.byref(ctx))
    try:
        top = ctx.menu.candidates[0].text.decode() if ctx.menu.n else ""
    finally:
        fn("free_context", I, P)(c.byref(ctx))
    return {
        "top": top,
        "status": prop("msime_status"),
        "backend": prop("backend"),
        "context": prop("observed"),
        "selected": prop("pick"),
        "ms": prop("msime_ms"),
        "stats": prop("stats"),
        **{key: prop(key) for key in dual_keys},
    }


def dispatch(event):
    ticket, apply, dispose, result, stamp = event
    try:
        if ticket != revision:
            counts["disposed_stale"] += 1
            return
        changed = F(I, P, P)(apply)(sid, result)
        counts["refresh" if changed else "unchanged"] += 1
        return stamp, bool(changed)
    finally:
        F(None, P)(dispose)(result)


def drain():
    while not q.empty():
        dispatch(q.get_nowait())


def prefilled():
    prop("sample", "1")
    return tuple(map(int, prop("prefilled").split(",")))


def await_prefill(previous):
    deadline = clock() + 4
    while any(x <= y for x, y in zip(prefilled(), previous)):
        assert clock() < deadline, ("prefill stalled", previous, prefilled())
        time.sleep(0.001)


def verify_commits():
    """Only the isolated session is modified. No real client receives text."""
    clear = fn("clear_composition", None, P)
    key = fn("process_key", I, P, I, I)
    put = fn("set_input", I, P, S)
    commit = fn("commit_composition", I, P)
    option = fn("set_option", None, P, S, I)

    def begin():
        global revision
        revision += 1
        clear(sid)
        drain()
        prop("observed", "")
        prop("backend", "")
        prop("large_status", "")
        prop("calls", "")

    def version():
        prefilled()
        assert prop("store_gc") == "function", "history must have a valid finalizer"
        return int(prop("store_version"))

    def query(expected):
        begin()
        assert put(sid, b"mytmtmqizfmeyh")
        v = view()
        assert v["backend"] and v["context"] == expected, (expected, v, prop("limit"))

    begin()
    prop("seed", "99701:不会带入")
    prop("_weasel_input_boundary", "focus")
    before = prefilled()
    assert put(sid, b"tlwj")
    assert view()["top"] == "台湾"
    assert key(sid, ord("1"), 0)
    key(sid, ord("1"), 1 << 30)  # release after selecting the first candidate
    assert not fn("get_input", S, P)(sid)
    if not args.no_prefill:
        assert prop("warmed_text") == "台湾", ("digit release", prop("warmed_text"))
        await_prefill(before)
    query("台湾")
    # Backspace inside the composition must not destroy the previous commit.
    assert key(sid, 0xFF08, 0)
    key(sid, 0xFF08, 1 << 30)
    query("台湾")
    begin()
    if not args.legacy_context:
        before = prefilled()
        assert key(sid, ord(","), 0)
        key(sid, ord(","), 1 << 30)
        if not args.no_prefill:
            assert prop("warmed_text") == "台湾，", (
                "comma",
                prop("warmed_text"),
                prop("limit"),
            )
            await_prefill(before)
        query("台湾，")
        # A literal space enters librime's history without a commit event.
        # Account for it exactly once after a boundary, even with keyup.
        begin()
        assert not key(sid, ord(" "), 0)
        key(sid, ord(" "), 1 << 30)
        query("台湾，")
        begin()
        assert put(sid, b"tlwj")
        assert commit(sid)
        query("台湾， 台湾")
    for i, (name, reason) in enumerate(
        [
            ("_weasel_input_boundary", "edit"),
            ("_weasel_input_boundary", "focus"),
            ("client_app", "replay.switch"),
            ("msime_observed_boundary", "65288"),
        ]
    ):
        begin()
        prop("seed", str(99705 + i) + ":这里不该进入下一句")
        prop(name, reason)
        query("")
    if not args.legacy_context:
        for i, (seed, expected) in enumerate(
            [
                ("嗯|，|听说她", "嗯，听说她"),
                ("中123新", "新"),
                ("地😃北", "北"),
                ("甲  乙　，", "甲 乙 ，"),
                ("甲|！", "甲！"),
                ("，。", ""),
                ("甲a|乙", "乙"),
                ("字" * 72, "字" * 64),
            ]
        ):
            begin()
            prop("seed", str(99801 + i) + ":" + seed)
            query(expected)
    # No writes into the personal store or warmup across privacy boundaries.
    begin()
    option(sid, b"msime_personal_disabled", 0)
    for privacy in [b"private", b"password", b"sensitive", b"_no_learning"]:
        begin()
        prop("seed", "99830:之前")
        option(sid, privacy, 1)
        old = version()
        before = prefilled()
        assert put(sid, b"tlwj")
        hidden = view()
        assert hidden["status"] == "disabled" and not hidden["backend"], hidden
        assert commit(sid)
        option(sid, privacy, 0)
        assert version() == old and prefilled() == before and not prop("warmed_text"), (
            privacy
        )
        query("")
    begin()
    # Positive control: an ordinary commit must still be accepted by the same store.
    old = version()
    assert put(sid, b"tlwj")
    assert commit(sid)
    limit = clock() + 2
    while version() == old and clock() < limit:
        time.sleep(0.002)
    assert version() > old, "normal commit did not reach personal store"
    begin()
    option(sid, b"msime_disabled", 1)
    before = prefilled()
    for previous in ("", "台湾"):
        prop("record_previous", "unset")
        assert put(sid, b"tlwj")
        assert view()["top"] == "台湾"
        assert commit(sid)
        assert prop("record_previous") == previous, (
            "personal-only chain was not preserved"
        )
    assert prefilled() == before and not prop("warmed_text")
    option(sid, b"msime_disabled", 0)
    counts["personal_only_checked"] += 1
    option(sid, b"msime_personal_disabled", 1)
    # ApplySchema keeps the old Context and its commit history. Recreating
    # the filter must not re-expose text from the document we just left.
    begin()
    assert put(sid, b"tlwj")
    assert commit(sid)
    prop("_weasel_input_boundary", "focus")
    previous_instance = prop("msime_instance")
    assert fn("select_schema", I, P, S)(sid, b"moran")
    assert prop("msime_instance") != previous_instance
    option(sid, b"msime_personal_disabled", 1)
    query("")
    counts["schema_boundary_checked"] += 1
    begin()
    prop("seed", "99890:开关")
    option(sid, b"msime_disabled", 1)
    assert put(sid, b"mytmtmqizfmeyh")
    view()
    option(sid, b"msime_disabled", 0)
    enabled = view()
    assert pending(enabled), enabled
    assert dispatch(q.get(timeout=4)) is not None, enabled
    assert not pending(view()), "fresh request lost after re-enabling inference"
    counts["commits_and_boundaries_checked"] += 1


def next_event(deadline, paced):
    # Windows Queue.get(timeout) may overshoot by one scheduler tick. A
    # deferred decision must not stretch the configured key interval or
    # sneak a late post into the previous key. Only poll near a paced key.
    if not paced or sys.platform != "win32":
        return q.get(timeout=max(0, deadline - clock()))
    while True:
        remaining = deadline - clock()
        if remaining <= 0:
            raise queue.Empty
        try:
            if remaining > 0.020:
                return q.get(timeout=remaining - 0.018)
            return q.get_nowait()
        except queue.Empty:
            if remaining <= 0.020:
                time.sleep(min(0.0005, remaining))


def type_case(row, out, seq):
    global revision
    revision += 1
    fn("clear_composition", None, P)(sid)
    drain()
    prop("seed", str(seq) + ":" + row.get("context", ""))
    preheat_ms = lead_ms = None
    if simulate_prefill:
        previous = prefilled() if args.preheat else None
        t0 = clock()
        prop("preheat", str(seq))
        if prop("warmed_text"):
            if args.preheat:
                await_prefill(previous)
                preheat_ms = (clock() - t0) * 1000
                counts["preheated"] += 1
            else:
                remaining = t0 + args.prefill_lead_ms / 1000 - clock()
                if remaining > 0:
                    time.sleep(remaining)
                lead_ms = (clock() - t0) * 1000
                counts["prefill_scheduled"] += 1
    steps = (
        [(len(row["code"]) - 1, row["code"])] if args.whole else enumerate(row["code"])
    )
    previous_start = None
    for j, ch in steps:
        revision += 1
        drain()
        for name in [
            "backend",
            "observed",
            "pick",
            "msime_status",
            "msime_ms",
            "stats",
            *dual_keys,
        ]:
            prop(name, "")
        start = clock()
        gap_ms = (start - previous_start) * 1000 if previous_start is not None else None
        previous_start = start
        if args.whole:
            assert fn("set_input", I, P, S)(sid, ch.encode())
        else:
            assert fn("process_key", I, P, I, I)(sid, ord(ch), 0)
        initial = view()
        first = (clock() - start) * 1e3
        prefix = row["code"][: j + 1]
        assert fn("get_input", S, P)(sid).decode() == prefix
        last = j == len(row["code"]) - 1
        end = initial
        settled = last or args.settle
        deadline = start + (4 if settled else args.interval_ms / 1000)
        posted = action = callback_ms = review_ms = None
        if args.hold and not last:
            if pending(initial):
                timeout = clock() + 3
                while q.empty() and clock() < timeout:
                    time.sleep(0.001)
                assert not q.empty(), prefix
        else:
            while pending(end) and clock() < deadline:
                try:
                    e = next_event(deadline, not settled)
                except queue.Empty:
                    break
                if not settled and e[4] > deadline:
                    q.put(e)
                    break
                before = clock()
                outcome = dispatch(e)
                if outcome is not None:
                    stamp, changed = outcome
                    callback_ms = (clock() - before) * 1000
                    posted = (stamp - start) * 1000
                    end = view()
                    review_ms = (clock() - before) * 1000
                    if end["status"] == "async-unchanged":
                        # The model result arrived but Lua kept the existing
                        # page, so no second invocation of the filter is due.
                        assert dual and not changed, (prefix, end)
                        assert (
                            initial["calls"] == end["calls"]
                            and end["top"] == initial["top"]
                        ), (prefix, initial, end)
                        expected = initial["small_index"] or "1"
                        assert end["msime_review_index"] == expected, (
                            prefix,
                            initial,
                            end,
                        )
                        assert float(end["ms"]) >= 0, end
                        counts["skipped"] += 1
                        action = "skip"
                    else:
                        action = "refresh" if changed else "ignored"
            if settled:
                assert not pending(end), (prefix, end)
        ready = (clock() - start) * 1000
        assert fn("get_input", S, P)(sid).decode() == prefix
        if dual and not args.missing and args.verify and seq == 1 and last:
            assert pending(initial), initial
        if dual and pending(initial):
            if not args.missing:
                if args.verify:
                    assert initial["calls"] == "LS" and initial["same_pool"] == "yes", (
                        prefix,
                        initial,
                    )
                if initial["small_status"] in ("scored", "cached"):
                    counts["early_scored"] += 1
                    if (
                        initial["small_pick"] != initial["original"]
                        and initial["small_pick"] == initial["top"]
                    ):
                        counts["early_promotions"] += 1
                        if end["top"] == initial["original"] == end[
                            "large_pick"
                        ] and not pending(end):
                            counts["restored"] += 1
            if args.verify and seq == 1 and last and not args.missing:
                assert initial["small_status"] in ("cached", "scored"), initial
            if settled and args.verify and action != "skip":
                assert (
                    action == "refresh"
                    and end["calls"] == initial["calls"] + "L"
                    and end["large_status"] == "async-cached"
                ), (prefix, initial, end)
        if last and "expected_context" in row and end["backend"]:
            assert end["context"] == row["expected_context"], (row, end)
        print(
            json.dumps(
                {
                    "id": row["id"],
                    "seq": seq,
                    "prefix": prefix,
                    "last": last,
                    "initial": initial,
                    "end": end,
                    "first_ms": first,
                    "gap_ms": gap_ms,
                    "ready_ms": ready,
                    "post_ms": posted,
                    "preheat_ms": preheat_ms,
                    "prefill_lead_ms": lead_ms,
                    "action": action,
                    "callback_ms": callback_ms,
                    "review_ms": review_ms,
                    "gold": row.get("gold"),
                },
                ensure_ascii=False,
            ),
            file=out,
            flush=True,
        )
        if not last:
            time.sleep(max(0, start + args.interval_ms / 1000 - clock()))
    assert prop("msime_interface_version") == "2"
    return end


fn("initialize", None, P)(c.byref(tr))
sid = fn("create_session", P)()
try:
    assert sid and fn("select_schema", I, P, S)(sid, b"moran")
    for opt in [
        b"ascii_mode",
        b"inflexible",
        b"msime_disabled",
        b"msime_contextual_disabled",
        b"msime_personal_disabled",
    ]:
        fn("set_option", None, P, S, I)(sid, opt, opt == b"msime_personal_disabled")
    rows = [
        json.loads(l) for l in args.cases.read_text(encoding="utf-8-sig").splitlines()
    ]
    unified = dual and prop("unified") == "yes"
    if simulate_prefill and not unified:
        parser.error("Simulated prefill requires the v3 Lua and native dual interface")
    if unified and not args.legacy_context and not args.corpus:
        for row in rows:
            if row.get("id") == "separate" and row.get("context") == "嗯|，|听说她":
                row["expected_context"] = "嗯，听说她"
    if args.corpus:
        assert len({r["id"] for r in rows}) == len(rows)
        for row in rows:
            # Reconstruct separate committed Han and punctuation records from
            # public text. No candidate, answer or precomputed model score is seeded.
            prior = row.get("context", "")[-64:].replace("|", "#")
            row["context"] = "|".join(re.findall(r"[一-鿿]+|[^一-鿿]+", prior))
    # Exercise a real edit and exclude model loading from timings.
    time.sleep(0.5)
    with open(os.devnull, "w") as sink:
        warm_row = rows[0]
        if dual:
            # Warm the workers without making the first measured query an
            # exact hit in the full-request cache.
            warm_row = dict(warm_row, context="最近", expected_context="最近")
        warm = type_case(warm_row, sink, 0)
    print("warmup", warm, flush=True)
    initial_stats = {}
    if unified and not args.missing:
        prefilled()
        initial_stats = dict(
            pair.split("=") for pair in prop("totals").split(",") if "=" in pair
        )
    counts.clear()
    results = []
    with args.out.open("w", encoding="utf8") as out:
        for seq, row in enumerate(rows * args.repeats):
            end = type_case(row, out, seq + 1)
            results.append(end)
            if not args.corpus or seq % 100 == 0:
                print(row["id"], end if not args.corpus else seq + 1, flush=True)
    if args.require_skip:
        assert counts["skipped"] >= 2, counts
    if unified and not args.missing:
        prefilled()
        total = dict(
            pair.split("=") for pair in prop("totals").split(",") if "=" in pair
        )
        measured = {k: int(v) - int(initial_stats.get(k, 0)) for k, v in total.items()}
        assert min(measured.values()) >= 0, "worker counters moved backwards"
        args.out.with_suffix(".stats.json").write_text(
            json.dumps(measured), encoding="utf8"
        )
    if args.require_restore:
        assert counts["restored"] > 0, counts
    if args.verify:
        if dual and not args.missing:
            assert counts["early_scored"] > 0, counts
        expected = (
            ("dual_best_v3" if unified else "async_best_v2") if primary else "best_v2"
        )
        # A missing 25M is first discovered inside the combined call. It
        # already returns a real 8M decision, then closes the failed handle.
        initial_fallback = (
            unified
            and args.missing == "large"
            and warm["backend"] == "dual_best_v3"
            and "unavailable" in warm["large_status"]
            and warm["small_status"] in ("scored", "cached")
            and warm["calls"] == "LS"
        )
        assert (
            warm["backend"] == expected
            or initial_fallback
            or warm["status"] == "async-unchanged"
            or args.mode == "fallback"
        ), warm
        for item in results:
            if item["status"] == "async-unchanged":
                assert dual and primary and item["top"], item
                continue
            assert item["backend"] == expected and item["top"], item
            if primary:
                status = item["large_status" if dual else "status"]
                assert "cached" in status or "ready" in status, item
            else:
                assert item["small_status" if dual else "status"] in (
                    "scored",
                    "cached",
                ), item
        if primary:
            assert counts["refresh"] + counts["skipped"] > 0, counts
            if args.hold:
                assert counts["disposed_stale"] > 0, counts
    if args.require_reuse:
        stats = dict(
            pair.split("=", 1)
            for pair in results[-1]["stats"].split(",")
            if "=" in pair
        )
        assert (
            float(stats.get("completed", 0)) > 0
            and float(stats.get("reused_nodes", 0)) > 0
        ), stats
    if args.verify and dual and not args.missing:
        # Hold host dispatch until the artificial first-page loser is visible.
        # Only this unmeasured probe changes a model return value.
        revision += 1
        fn("clear_composition", None, P)(sid)
        drain()
        prop("seed", "99997:我想去")
        prop("force_second", "yes")
        prop("calls", "")
        assert fn("set_input", I, P, S)(sid, b"tlwj")
        early = view()
        prop("force_second", "")
        assert early["calls"] == "LS" and early["top"] == "太晚", early
        result = dispatch(q.get(timeout=4))
        assert result and result[1], "the forced disagreement must refresh"
        final = view()
        assert (
            final["calls"] == "LSL" and final["top"] == final["large_pick"] == "台湾"
        ), final
        counts["forced_restore_checked"] += 1
    if args.require_skip:
        # Explicitly re-query the same pool after a skipped refresh. Correct
        # caching must return L alone, not LS followed by another review.
        for attempt in range(2):
            revision += 1
            fn("clear_composition", None, P)(sid)
            drain()
            prop("seed", f"{90000 + attempt}:明年去")
            prop("calls", "")
            assert fn("set_input", I, P, S)(sid, b"tlwj")
            check = view()
            if attempt == 0:
                assert pending(check) and check["calls"] == "LS", check
                event = dispatch(q.get(timeout=4))
                assert event and not event[1]
                checked = view()
                assert (
                    checked["status"] == "async-unchanged" and checked["calls"] == "LS"
                ), checked
            else:
                assert (
                    check["calls"] == "L" and check["large_status"] == "async-cached"
                ), check
                assert check["top"] == checked["top"], (check, checked)
                counts["skip_cache_checked"] += 1
    if args.verify_commits:
        assert unified and not args.missing
        verify_commits()
    # Invalidate the handle while more work can still be in flight.
    if args.verify and primary:
        revision += 1
        fn("clear_composition", None, P)(sid)
        # Keep the host ticket unchanged. The plugin must reject its own
        # obsolete callback after a dependency is invalidated.
        prop("seed", "99998:再看看")
        assert fn("set_input", I, P, S)(sid, b"mytmtmqizfmeyh")
        prior = view()
        assert pending(prior), prior
        arrived = q.get(timeout=4)
        prop("client_app", "replay.other")
        refreshed = counts["refresh"]
        dispatch(arrived)
        assert prop("msime_status") != "async-unchanged", (
            "stale result labeled as reviewed"
        )
        assert counts["refresh"] == refreshed, "invalidated request refreshed the UI"
        revision += 1
        fn("clear_composition", None, P)(sid)
        prop("seed", "99999:现在")
        assert fn("set_input", I, P, S)(sid, b"mytmtmqizfmeyh")
        closing = view()
        assert pending(closing), closing
finally:
    revision += 1
    drain()
    removed = fn("destroy_session", I, P)(sid)
    drain()
    fn("finalize", None)()
    assert removed and q.empty()
    print(counts)
    args.out.with_suffix(".counts.json").write_text(json.dumps(counts), encoding="utf8")
    for p in (run / "logs").glob("*ERROR*"):
        print(p.read_text(encoding="utf8", errors="replace")[-1000:])
