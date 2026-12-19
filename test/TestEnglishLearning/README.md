# Candidate replay

Build the same replay driver against two Release builds of librime with Lua
and Octagram enabled. Each driver loads the DLL copied into its own Release
directory. Use the same architecture and plugins on both sides.

From the Weasel root, adjust the core, fixture and shared data paths.

```powershell
$arch = 'x64'  # or Win32
foreach ($side in 'before', 'after') {
  $out = "build/replay-$side-$arch"
  cmake -S test/TestEnglishLearning -B $out -G 'Visual Studio 17 2022' -A $arch `
    "-DRIME_BUILD=$PWD/build/core-$side-$arch"
  cmake --build $out --config Release
}
uv run python -B test/TestEnglishLearning/compare.py `
  --before "build/replay-before-$arch/Release" --after "build/replay-after-$arch/Release" `
  --fixture build/english-learning-user --shared build/shared-data `
  --output "build/replay-results-$arch" --suite moran scores userdb plain_userdb
```

Use a prepared, isolated Moran fixture with compiled schemas and dictionaries
under `build/`, Lua scripts under `lua/`, `opencc/` and `zh-hans-t-essay-bgw.gram`.
The runner makes fresh copies, omits the native MSIME components and starts
with empty user databases. It normalizes older Lua calls to `key.modifier` in
both copies. The English-only suites need just the compiled `moran_english`
dictionary files and the shared Rime resources.

- `moran` compares preedit, commit preview, ordered candidate text and comments
  for full inputs and individual keystrokes. The [cases](../TestSentenceSearch/replay_cases.tsv)
  include individual sentences and combinations of prefixes and suffixes.
- `scores` separately compares sentence segmentation and reference diagnostics.
- `userdb` and `plain_userdb` exercise learning, deep paging, deletion and reopening.
- `--smoke` adds native learning and multi-observer deletion checks on the
  updated DLL. The fixture must include the `english_test_probe` Lua processor.
- `--short` reduces the corpus and seeded history for a quick check.

Choose a new output directory per run. It contains the raw responses and
`summary.json` with DLL hashes, hit counts and differing row indices.
Timing ends at first-page retrieval. The comparison excludes timing values.
