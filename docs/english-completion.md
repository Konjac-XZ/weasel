# Adaptive English completion

This local librime feature is opt-in per table-translator namespace. Moran enables:

```yaml
english:
  completion_order: adaptive
  case_insensitive: true
  learn_unknown_on_space: true
```

`completion_order` defaults to `legacy`. Adaptive order promotes all matching
learned entries by native dynamic weight, descending; exact match breaks weight
ties. Unlearned dictionary candidates follow in the existing lazy order, without
truncating later pages. Manual Moran pins remain ahead of automatic ordering.
This mode is intended for the English table translator (`enable_sentence: false`).

`case_insensitive` folds ASCII for historical user-code lookup without rewriting
records. Static lookup uses the folded spelling: the prism must derive lowercase
keys for every original spelling, as Moran's English prism already does. Candidate
text variants remain distinct. Learned records keep their original database keys.
The first folded lookup builds one transient index for the open database.
All readers share it. LevelDB replays a successful write batch into the index
and discards aborted changes. TextDb updates it as each write becomes visible.
Reopening the database starts with a fresh index. Parsed records can be reused,
but dynamic scores are calculated with the current committed clock.

The adaptive translator builds a heap of indices into the matching entries.
Ties after weight and exactness retain the original lookup order. It creates
genuine Phrase candidates as the menu consumes them and continues into the
entire static tail. A delete request targets the selected candidate only,
even when a Lua Memory and a native translator both observe the same change.

The Moran English filter modifies display through a ShadowCandidate retaining the
underlying Phrase. Its genuine preedit is changed directly; constructing a fresh
SimpleCandidate would disable native learning and deletion.

With `learn_unknown_on_space`, an alphabetic uppercase-initial input with no English
exact match or completion gets an `english_raw` SimpleCandidate. Moran's processor
commits that candidate through the normal composition API on unmodified Space and
adds one native English user record (lowercase full code + original spelling).
Merely showing the candidate, Return, Escape, punctuation, modified Space and ASCII
direct input do not trigger raw-word learning. Existing completions still use
ordinary Space selection. No literal trailing space is added.

New flags do not change the C API/IPC or require rebuilding TSF host DLLs. Build
both core architectures with the existing sentence-release CMake build directories.
Only the running server's installed x64 core needs replacement on this installation;
no installed `Win32/rime.dll` exists. Keep the tested Win32 output for packaging.

## Verification

- [Candidate replay](../test/TestEnglishLearning/README.md) compares both DB
  backends, cold and warm timings, post-learning queries, complete paging and
  persisted deletion. [Folded index tests](../test/TestFoldedIndex/README.md)
  compare the incremental index against full scans.
- Rime `tests/english_learning_integration.py`: real production pipeline, isolated
  user DB; run for `--backend userdb` and `--backend plain_userdb`, then `--reopen`.
- Rime `tests/english_clock_regression.py`: no-probe mixed raw/native/raw text DB
  learning; checks global tick and both entry timestamps.
- Rime `tests/english_completion_benchmark.py`: 50k temporary history records;
  cold, warm and post-Chinese-commit query timings.
- `test/TestEnglishLearning`: native C API/Lua smoke on x64 and Win32. Prepare an
  isolated user with the Python test's `configure`, then pass user/shared/log dirs.
- Existing capital-append unit and real-engine tests, with
  `RIME_ENGLISH_ADAPTIVE=1` for the new production configuration.

These tests do not inject events into desktop applications or access live user DBs.
