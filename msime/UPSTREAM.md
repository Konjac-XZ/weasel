# MSIME Rime adapter and inference sources

The original MSIME adapter used the Apache-2.0 [reference crate at
4e745be](https://github.com/metasequoiaime/chinese-ime-lm/tree/4e745be72f1c49e9c7b5dadea819fbb1fcda0e13/reference).
Its local changes already covered cooperative cancellation, previous-decision
KV reuse, lazy terminal rows, cached log normalizers, a compile-time AVX2
kernel, and the cancellable scoring interface. The adapter also supplied
the Windows Lua and Weasel bridge, personal counts, SQLite storage, and the
Moran candidate and dictionary policy.

This tree incorporates the candidate batch planner, causal attention over
shared prefix chains, portable blocked projection and associated comparison
tests from the [Apache-2.0 reference implementation at
0b36d3f](https://github.com/metasequoiaime/chinese-ime-lm/tree/0b36d3fcdf524fc3388e7713839ec4530ad1304e/reference).
The version in the local Cargo manifest identifies the original baseline.
The source here is a local modification, with these additional changes.

- `src/lib.rs` in the vendored crate validates the two v2 geometries and
  selects GELU, context truncation and target-logit semantics per model.
  Legacy metadata and scoring remain supported.
- `batch.rs` uses the shared committed KV once, retains suffixes only,
  projects vocabulary rows in cancellable tiles and publishes a complete
  decision atomically. `prefix_extension.rs` reuses the old prefix and
  applicable candidate rows after an append. A shifted window recomputes
  the prefix to respect absolute position embeddings. A layer progress
  callback lets the fast worker serve one time-sensitive suffix request
  during a long prefill. The temporary scorer shares the weights and has
  no candidate history. A completed full prefill supersedes a cached
  suffix result on the next matching request.
- `candidate_cache.rs` keeps a bounded prefix tree across multiple decisions
  and reuses cached branches after a deletion. Committed-prefix positions and
  candidate suffixes have separate ownership. `ranking.rs` cancels common
  log normalizers only when all score denominators match. Close decisions,
  mixed lengths and absolute scoring retain full normalization.
- `kernels.rs` selects AVX2 at runtime. The adapter enables the optional
  x86-64 `avx512` feature, which also checks for AVX2, AVX-512F and AVX-512DQ.
  With support, the loader interleaves eight projection rows in memory and
  leaves token embeddings intact. Its kernels preserve accumulation order.
  The portable path in `portable.rs` also checks for obsolete requests
  between blocks.
- `batched_tests.rs`, `cancellation_tests.rs` and `tests/bounded_encoding.rs`
  in the vendored source compare the new representation to complete,
  sequential runs. The golden tests use an independent FP64 implementation.
- The outer adapter adds single-call dual inference, shared per-path loading,
  candidate deduplication with original indices, cancellable post-commit
  prefill, absolute deadlines and cadence-aware deferral. The Windows workers
  use per-session waitable timers with condition-variable fallback. The filter
  rejects stale tickets, skips refreshes when choices agree, and scopes
  continuous context to the current input session and document. The personal
  evidence weighting is unchanged.

Both weights are unchanged [rerank-v2-safetensors release
files](https://github.com/metasequoiaime/chinese-ime-lm/releases/tag/rerank-v2-safetensors).
The packaged NOTICE includes their individual attribution fields. The release
includes the adapter MIT license, the reference implementation's Apache 2.0
license, and notices for Cargo dependencies. No training pipeline is linked.
