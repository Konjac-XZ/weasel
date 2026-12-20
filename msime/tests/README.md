# Replaying Moran on Windows

These tests use an offline Moran deployment and a real x64 librime with Lua.
The Python harness hosts the `weasel_async` API, dispatches the completion
callbacks and inspects the first page. It measures model work, the Rime
translation pipeline and diagnostic reads. IPC, TSF edit scheduling and
painting are outside this timing boundary.

## Fixture

Supply a clean `--pool` directory with these paths.

- `rime.dll` and `s/opencc/` from a compatible x64 Weasel build.
- `u/build/` containing deployed `default.yaml`, `moran.schema.yaml`, dictionaries and prisms.
- `u/lua/` with the Moran modules, including the blocked-candidate module and the corresponding history module, `u/opencc/` and `u/*.gram`.

Use five sentence candidates and the compiled `msime` section with
`lua_filter@*msime_filter@msime`. Keep private dictionaries, history and
databases out of the fixture. The harness creates a temporary profile, links
immutable binaries where possible, inserts the matching history processor
after `ascii_composer`, and replaces the temporary `msime` section. Personal
ranking is disabled during measured inputs. `--verify-commits` enables it for
isolated checks after measurement. There is no deployment. Pass `--core` to
override the DLL in the pool, and `--header` for a different Rime API header.

Run PowerShell from the Weasel source root, with an x64 Python 3.11 or later.
The report checks run without a fixture using
`uv run python -m unittest discover -s msime/tests`.
The replay examples assume `msime/build.ps1` has staged the plugin.

```powershell
$run = 'msime/tests/replay.py'
$stage = 'msime/target/stage-v3'
$base = @('--pool','fixture','--core','host/rime.dll',
          '--lua',"$stage/lua/msime_filter_v3.lua",
          '--dll',"$stage/lua/msime_native_v3.dll",
          '--fallback',"$stage/dist/msime/models/rerank-6x256.safetensors",
          '--model',"$stage/dist/msime/models/rerank-8x448.safetensors")
$pair = $base + @('--mode','dual')
uv run python $run @pair --verify --verify-commits --require-skip --require-reuse --settle --out settled.jsonl
uv run python $run @pair --verify --hold --out held.jsonl
uv run python $run @pair --out burst.jsonl
uv run python msime/tests/compare.py settled.jsonl held.jsonl burst.jsonl --match
uv run python $run @pair --cases msime/tests/restore.jsonl --require-restore --out restore.jsonl
```

The default test-only budget is 50 ms to minimize accidental timeouts in
correctness tests. Pass `--budget-ms 10` for production timing. `--settle`
waits at each pending key. `--hold` lets an intermediate result post before
advancing the key revision and discarding it. By default inputs are sent back
to back. `--interval-ms 35` paces the keys. Check `gap_ms` for achieved timing.
Every final key waits for completion. `--no-adaptive` disables review deferral.

## Failure and cancellation

A missing large model falls back to full-context 8M. A missing fast model
leaves the asynchronous worker in charge. Use the same context policy for
single-model comparisons. A zero budget forces timeouts on uncached, pending
dual calls. Use this case without `--verify`, which requires a real fast score.

```powershell
$legacy = $pair + @('--legacy-context','--cold-limit','0','--settle')
uv run python $run @legacy --verify --out dual.jsonl
uv run python $run @legacy --verify --missing small --out large.jsonl
uv run python $run @legacy --verify --missing large --out small.jsonl
uv run python $run @legacy --budget-ms 0 --out timeout.jsonl
uv run python $run @base --mode async --verify --settle --out desktop.jsonl
uv run python $run @base --mode sync --verify --settle --out quick.jsonl
uv run python $run @base --mode fallback --verify --settle --out fallback.jsonl
uv run python msime/tests/compare.py desktop.jsonl dual.jsonl large.jsonl timeout.jsonl --match
uv run python msime/tests/compare.py quick.jsonl small.jsonl fallback.jsonl --match
```

The Lua probe records `LS` for one dual request sharing candidate data,
`LSL` after a disagreement refreshes the page, and `L` on a completed cache
hit. A matching review returns false without refreshing. The visible result
and the reviewed index must agree. `--require-skip` checks that the same
request then hits the completed cache. `--verify` also forces a disagreement
on an unmeasured input and tests invalidation and shutdown. The standalone
restoration fixture follows a real model disagreement. Its candidate order
depends on the dictionary and grammar versions.

## Whole-code assessment

Generate the spelling inputs using the repository's replay cases alone or
combine them with the public [sentences-ctx-v1 archive](https://github.com/metasequoiaime/chinese-ime-lm/tree/0b36d3fcdf524fc3388e7713839ec4530ad1304e/eval/sentences-ctx-v1).
The tested `sampled.jsonl.gz` has SHA-256
`00687bff34192338ea27a9fadb4f621ddab17ab1665b50da56bcaf0e68eeadda`.
The converter uses full readings and this Moran layout, preserving the
spelling from local cases. It creates new files and never opens a profile.

```powershell
uv run python msime/tests/make_cases.py --out keys.jsonl
uv run python msime/tests/make_cases.py --samples sampled.jsonl.gz --out joined.jsonl
uv run python $run @pair --cases keys.jsonl --budget-ms 10 --interval-ms 35 --out paced.jsonl
uv run python $run @pair --cases keys.jsonl --budget-ms 10 --interval-ms 35 --no-adaptive --out immediate.jsonl
uv run python msime/tests/compare.py immediate.jsonl paced.jsonl --match
```

Each `joined.jsonl` record supplies a unique `id`, `source`, Moran `code`,
`gold` text and optional `context`. The optional `candidates` and `goldpos`
fields describe an independent static snapshot and are used for reporting
only. The generator omits them, so static coverage counts and the
`reachable_multi` subset need a separate candidate snapshot. The real
translator regenerates the menu for every row. A new
composition is started for each complete code and adaptive review is disabled
to avoid treating adjacent cases as one spelling. Each run uses a single
session with models already loaded. Upper limits derived from a recorded
candidate list do not necessarily apply to the regenerated menus.

```powershell
$all = $pair + @('--cases','joined.jsonl','--corpus','--settle')
uv run python $run @all --budget-ms 8 --preheat --out warm-8.jsonl
uv run python $run @all --budget-ms 10 --preheat --out warm-10.jsonl
uv run python $run @all --budget-ms 10 --out unscheduled.jsonl
uv run python $run @all --budget-ms 10 --prefill-lead-ms 20 --out lead20.jsonl
uv run python msime/tests/corpus_report.py --require-dual --cases joined.jsonl --out summary.json warm-8.jsonl warm-10.jsonl unscheduled.jsonl lead20.jsonl
uv run python msime/tests/paired_report.py --cases joined.jsonl --out pairs.json --match warm-8.jsonl warm-10.jsonl --match unscheduled.jsonl warm-10.jsonl --match lead20.jsonl warm-10.jsonl
```

The paired report accepts multiple pairs of settled whole-code logs.
`--match OLD NEW` fails on any changed final first choice or observed
context, even if the number of correct decisions stays the same.
Use `--pair OLD NEW` for deliberate changes such as a different context
policy. Both modes check spelling, order, answers, timing, client callbacks
and dual-model usage. They report corrections and regressions separately.
`fast_both` restricts the early comparison to cases scored in both runs.
Changed contexts are grouped by their new length. The optional public
`unit` field from the sample archive groups decisions from a common source
so repeated examples can be distinguished from independent gains. Only
counts are written for those groups. Give each input log a unique filename
stem and use a new output file for the paired report.

The probe seeds only the preceding text, split into Han and punctuation
records. Without a prefill option, no commit notification is simulated.
`--preheat` invokes the production prefill hook and waits for both workers
before timing each case. `preheat_ms` measures that wait separately.
`--prefill-lead-ms` issues the same prefill without a completion barrier.
It records `prefill_lead_ms` from submission to the end of the requested
wait. The harness then drains callbacks and resets diagnostics before
starting the input timer. Empty contexts clear previous work.

Percentiles use nearest rank. `first_ms` ends after reading the initial
page, `post_ms` at the asynchronous worker post, and `ready_ms` after
dispatch and reading the final state. For intermediate paced keys a new key
can arrive first. Only interpret settled or final rows as completed reviews.
For final rows, `final_top_available_ms` uses the initial read if the first
choice text stayed the same and the final read if it changed. This is a
retrospective measurement. A client cannot know in advance whether a review
will change the first choice.
The comparison checks final first choices and observed contexts. Structured
statistics are differences of cumulative worker totals across the measured
window. The separate counts file can also include unmeasured validation
events. The strict report rejects mismatched or incomplete fixtures and
requires both fast decisions and completed reviews in every run.

## Windows host and rollback

Build Weasel in a separate source tree using the same headers and import
libraries as the target binaries. `handler_fixture.ps1` copies the host
libraries, creates disposable data, links the real handler, provides an
isolated notification window and executes a real Rime, Lua and model path.
The tests use a substitute client and review actual responses. No keystrokes
go to a desktop application.

```powershell
.\msime\tests\handler_fixture.ps1 -TestRoot D:\scratch\handler -HostBuild D:\build\weasel -Pool fixture -Core host\rime.dll -Stage $stage -Runs 3
.\msime\tests\Test-HostSwap.ps1 -TestRoot D:\scratch\swap
.\msime\tests\Test-Profile.ps1 -Stage $stage -TestRoot D:\scratch\profile
```

The swap and profile tests use new scratch directories. They exercise
conflicting files, concurrent edits, interrupted transactions and restoration.
To check the raw command line under Windows PowerShell 5.1, use
`powershell.exe -NoProfile -File msime/tests/Test-InstallerCommands.ps1 -Stage msime/target/stage-v3 -TestRoot D:\scratch\commands`.
This test builds a temporary argument recorder in a path with spaces. It
checks the exact quit, start and deploy arguments without running Weasel.
The host's CMake suite and TSF tests are documented in `docs/async-plugins.md`.
