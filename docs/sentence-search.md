# Bounded multi-sentence composition

This local Weasel build includes a source-built librime 1.17.0 with the sentence
search validated in `D:/Experiments/librime-sentence-search`. It preserves the
existing asynchronous neural reranker and IPC/TSF changes. No new model is needed.

The change belongs to librime's script translator, before candidate filters.
Schemas with `max_sentences > 1` now default to unique text admission and a bounded
context-state graph followed by best-first complete-path enumeration. The existing
gate for sentence generation still applies: this does not replace a reliable
complete dictionary phrase, and does not change single-sentence generation.

The default score is `0.75 * sum(dictionary weights) + sum(grammar scores) -
2 * word_count`. The existing last-two-word statistical grammar context is used.
The per-layer state budget is 64, complete-path expansion budget 20000, and pool
budget 32. With diversity disabled, only the requested number of unique complete
sentences is extracted. Output remains capped by the schema's `max_sentences`.
When no cutoff is specified, packed search uses 1.0; explicit schema settings win.
No character-context mode, diversity reranking, grammar-query cache or profiling
is enabled by default.

All paths share a single terminal node. The last edge still carries its
dictionary entry and the grammar score for the end of a sentence. After four
duplicate completed paths, enumeration also discards repeated prefixes at the
same context node. A rolling hash locates possible matches and exact byte
comparison across word boundaries confirms them. Different contexts remain
eligible even if their text is identical. This lets highly ambiguous inputs
reach additional distinct candidates within the same expansion budget.

Settings use the script translator's namespace (`smart` for Moran).

```yaml
patch:
  smart/sentence_packed_search: false  # restore legacy search and score defaults
```

This opt-out also restores the original admission and default cutoff unless
separately overridden. The regular `translator` namespace works in the same way.
The build itself does not edit any user schema or user dictionary.

Additional settings include `sentence_unique_entries`, `sentence_state_budget`,
`sentence_pool_budget`, `sentence_expansion_budget`, `sentence_entry_scale`,
`sentence_grammar_scale`, `sentence_word_bonus`, `sentence_character_context`,
`sentence_diversity`, `sentence_diversity_window` and `sentence_query_cache`.

Enable `sentence_metrics` to publish `sentence_search_metrics` with counters
including `pruned_prefixes`. Enable `sentence_profile` for counters and phase
timings. Both switches default to false. The isolated evaluator enables
counters explicitly. The independent `sentence_diagnostic_reference` property
requests path diagnostics without participating in candidate selection.
See [candidate replay](../test/TestEnglishLearning/README.md) for a separate
cross-version check using the Moran dictionary and grammar.

The low-level table lookup also combines Access/Advance node location and avoids
constructing empty accessors, without changing dictionary results or traversal.
Both the old path and the packed path benefit from this part.

Before packaging, review the source, run the isolated sentence and table tests,
the existing x64/Win32 async integration tests, and compare the packaged x64 core
against the frozen 1000-case and independent 500-case results. The dataset tests
use empty isolated user databases and complete-input queries. They do not prove
live frontend latency or accuracy on arbitrary dictionaries and personal history.

Build with `scripts/Build-SentenceRelease.ps1`. It never quits the running input
method, installs the package, or modifies the live Rime directory. The installer
contains both x64 and Win32 binaries; ARM binaries are not included in this local
release. Build logs, reviews and a hash manifest accompany the installer.
