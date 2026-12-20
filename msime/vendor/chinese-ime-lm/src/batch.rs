//! Batched candidate evaluation, adapted from chinese-ime-lm 0b36d3f.
//! The local path preserves the cancellable kernels and commits history only
//! after an entire decision is complete.
use super::*;
use candidate_cache::{CandidateRun, Position, ROOT};

/// One new position. Its context is the longest cached prefix it continues.
/// A fresh parent is always earlier in the same batch.
struct BatchRow {
    token: u32,
    parent: Option<usize>,
    depth: usize,
    context: usize,
}

#[derive(Clone, Copy)]
struct BatchContext<'a> {
    prefix: &'a Prefix<'a>,
    history: Option<&'a CandidateCache>,
    path: &'a [usize],
}

impl<'a> BatchContext<'a> {
    fn of(prefix: &'a Prefix<'a>) -> Self {
        Self {
            prefix,
            history: None,
            path: &[],
        }
    }

    fn length(&self) -> usize {
        self.prefix.length + self.path.len()
    }
}

/// Attention sees the shared prefix, the retained path, then this chain of
/// newly computed positions. It never assembles a private copy per candidate.
impl BatchContext<'_> {
    #[inline]
    fn row<'s, const KEY: bool>(
        &'s self,
        step: usize,
        layer: usize,
        chain: &[usize],
        batch: &'s [f32],
        width: usize,
    ) -> &'s [f32] {
        if step < self.prefix.length {
            let layers = if KEY {
                &self.prefix.keys
            } else {
                &self.prefix.values
            };
            return &layers[layer][step * width..(step + 1) * width];
        }
        if step < self.length() {
            let id = self.path[step - self.prefix.length];
            let (key, value) = self.history.expect("cached path").node(id).layer(layer);
            return if KEY { key } else { value };
        }
        let row = chain[step - self.length()];
        &batch[row * width..(row + 1) * width]
    }
}

struct BatchStates {
    keys: Vec<Vec<f32>>,
    values: Vec<Vec<f32>>,
    hidden: Vec<f32>,
}

impl SentenceModel {
    pub(super) fn score_batch(&self, context: &str, candidates: &[&str]) -> Vec<f32> {
        if candidates.is_empty() {
            return Vec::new();
        }
        let longest = candidates
            .iter()
            .map(|text| text.chars().take(self.config.context).count())
            .max()
            .unwrap_or(0);
        let prefix = self.run_prefix(&self.prefix_tokens(context, longest));
        let limit = self.config.context.saturating_sub(prefix.length).max(1);
        let tails: Vec<Vec<u32>> = candidates
            .iter()
            .map(|text| self.encode_limited(text, limit))
            .collect();

        // Candidates of one decision usually share their first characters, and a position's state
        // depends only on the tokens up to it, so each distinct prefix of a candidate is run once.
        // `steps[c][i]` is the batch row whose state predicts token `i + 1` of candidate `c`. The
        // last token of a candidate predicts nothing and is never run.
        let mut rows: Vec<BatchRow> = Vec::new();
        let mut known: HashMap<(usize, u32), usize> = HashMap::new();
        let steps: Vec<Vec<usize>> = tails
            .iter()
            .map(|tail| {
                let mut parent = None;
                let mut path = Vec::with_capacity(tail.len().saturating_sub(1));
                for (depth, &token) in tail.iter().enumerate().take(tail.len().saturating_sub(1)) {
                    let key = (parent.map_or(0, |row| row + 1), token);
                    let row = *known.entry(key).or_insert_with(|| {
                        rows.push(BatchRow {
                            token,
                            parent,
                            depth,
                            context: 0,
                        });
                        rows.len() - 1
                    });
                    path.push(row);
                    parent = Some(row);
                }
                path
            })
            .collect();
        let hidden = self
            .run_batch(&[BatchContext::of(&prefix)], &rows, &|| false)
            .expect("uncancelled inference")
            .hidden;
        let mut normalizers = Vec::with_capacity(rows.len());
        self.log_normalizers_into(&hidden, &mut normalizers, &|| false)
            .expect("uncancelled inference");

        let n_embd = self.config.n_embd;
        tails
            .iter()
            .zip(&steps)
            .map(|(tail, path)| {
                let Some(&first) = tail.first() else {
                    return f32::NEG_INFINITY;
                };
                // The same additions in the same order as `run_tail`, so the sum is the same f32.
                let mut running = self.log_probability(&prefix.last_hidden, first);
                for (&row, &next) in path.iter().zip(&tail[1..]) {
                    let next = (next as usize).min(self.config.vocab - 1);
                    running +=
                        self.token
                            .dot_row(&hidden[row * n_embd..(row + 1) * n_embd], next, n_embd)
                            - normalizers[row];
                }
                running / tail.len() as f32
            })
            .collect()
    }

    /// Runs a batch of positions that each continue `prefix` or an earlier row of the batch, and
    /// returns every row's final normalized hidden state, `rows × n_embd`.
    ///
    /// This is `run_tail_states` for many candidates at once. A row attends to the prefix and then
    /// to its own chain of parents, exactly the positions a single candidate's run would have
    /// before it, so each row's state is bit-for-bit what that run computes; what changes is that
    /// the matrix products see every row of the decision together and can use the blocked kernel.
    fn run_batch(
        &self,
        contexts: &[BatchContext<'_>],
        rows: &[BatchRow],
        cancel: &dyn Fn() -> bool,
    ) -> Result<BatchStates, Cancelled> {
        checkpoint(cancel)?;
        let n_embd = self.config.n_embd;
        if rows.is_empty() {
            return Ok(BatchStates {
                keys: vec![Vec::new(); self.blocks.len()],
                values: vec![Vec::new(); self.blocks.len()],
                hidden: Vec::new(),
            });
        }
        #[cfg(test)]
        FORWARD_POSITIONS.with(|count| count.set(count.get() + rows.len()));
        // Every row's chain of batch rows, root first. Parents always come earlier in the batch.
        let mut chains: Vec<Vec<usize>> = Vec::with_capacity(rows.len());
        for (index, row) in rows.iter().enumerate() {
            checkpoint(cancel)?;
            let mut chain = Vec::with_capacity(row.depth + 1);
            if let Some(parent) = row.parent {
                debug_assert!(parent < index && rows[parent].depth + 1 == row.depth);
                debug_assert_eq!(
                    contexts[rows[parent].context].path,
                    contexts[row.context].path
                );
                chain.extend_from_slice(&chains[parent]);
            } else {
                debug_assert_eq!(row.depth, 0);
            }
            chain.push(index);
            chains.push(chain);
        }

        let mut x = vec![0.0; rows.len() * n_embd];
        for (row, slot) in rows.iter().zip(x.chunks_exact_mut(n_embd)) {
            let token = (row.token as usize).min(self.config.vocab - 1);
            let position =
                (contexts[row.context].length() + row.depth).min(self.config.context - 1);
            let position_row = &self.position[position * n_embd..(position + 1) * n_embd];
            self.token.embed_row(token, position_row, slot);
        }

        let mut feed_forward = FeedForwardScratch::default();
        let mut keys = Vec::with_capacity(self.blocks.len());
        let mut values = Vec::with_capacity(self.blocks.len());
        let mut attended = vec![0.0; rows.len() * n_embd];
        let longest = rows
            .iter()
            .map(|row| contexts[row.context].length() + row.depth + 1)
            .max()
            .unwrap_or(0);
        let mut scores = vec![0.0; longest];
        for (layer, block) in self.blocks.iter().enumerate() {
            self.normalize_attention_into(&x, block, &mut feed_forward);
            self.qkv_into_checked(block, &mut feed_forward, cancel)?;
            let mut layer_keys = Vec::with_capacity(rows.len() * n_embd);
            let mut layer_values = Vec::with_capacity(rows.len() * n_embd);
            for qkv in feed_forward.hidden.chunks_exact(3 * n_embd) {
                layer_keys.extend_from_slice(&qkv[n_embd..2 * n_embd]);
                layer_values.extend_from_slice(&qkv[2 * n_embd..]);
            }
            #[cfg(test)]
            ATTENTION_POSITIONS.with(|count| count.set(count.get() + rows.len()));
            attended.iter_mut().for_each(|slot| *slot = 0.0);
            for (((index, row), chain), target) in rows
                .iter()
                .enumerate()
                .zip(&chains)
                .zip(attended.chunks_exact_mut(n_embd))
            {
                checkpoint(cancel)?;
                let context = contexts[row.context];
                let length = context.length();
                let query = &feed_forward.hidden[index * 3 * n_embd..index * 3 * n_embd + n_embd];
                self.attend(
                    query,
                    length + row.depth + 1,
                    |step| context.row::<true>(step, layer, chain, &layer_keys, n_embd),
                    |step| context.row::<false>(step, layer, chain, &layer_values, n_embd),
                    &mut scores,
                    target,
                );
            }
            keys.push(layer_keys);
            values.push(layer_values);
            self.project_attention_into_checked(&attended, block, &mut feed_forward, cancel)?;
            for (slot, &value) in x.iter_mut().zip(&feed_forward.normalized) {
                *slot += value;
            }
            self.feed_forward_checked(&mut x, block, &mut feed_forward, cancel)?;
        }
        let mut hidden = vec![0.0; x.len()];
        layer_norm_into(
            &x,
            &self.final_weight,
            &self.final_bias,
            n_embd,
            &mut hidden,
        );
        Ok(BatchStates {
            keys,
            values,
            hidden,
        })
    }

    // At most a small tile of logits is live (12 x 12288 f32 for the
    // desktop model). Never publish a partial normalizer on cancellation.
    pub(super) fn log_normalizers_into(
        &self,
        hidden: &[f32],
        out: &mut Vec<f32>,
        cancel: &dyn Fn() -> bool,
    ) -> Result<(), Cancelled> {
        const TILE: usize = 12;
        let width = self.config.n_embd;
        let vocab = self.config.vocab;
        out.clear();
        if self.self_normalized() {
            checkpoint(cancel)?;
            out.resize(hidden.len() / width, 0.0);
            return Ok(());
        }
        VOCAB_SCRATCH.with(|scratch| {
            // Do not hold a RefCell borrow while calling the client's cancel hook.
            let mut logits = std::mem::take(&mut *scratch.borrow_mut());
            let scored = hidden.chunks(TILE * width).try_for_each(|rows| {
                checkpoint(cancel)?;
                let count = rows.len() / width;
                #[cfg(test)]
                VOCABULARY_PROJECTIONS.with(|c| c.set(c.get() + count));
                logits.resize(count * vocab, 0.0);
                linear_into_checked(rows, &self.token, &[], width, vocab, &mut logits, cancel)?;
                for row in logits.chunks_exact(vocab) {
                    checkpoint(cancel)?;
                    out.push(log_normalizer(row));
                }
                Ok(())
            });
            *scratch.borrow_mut() = logits;
            scored
        })
    }
    /// One query row against the first `visible` positions, every head, added into `target`.
    ///
    /// The positions are reached through `key` and `value` rather than as one contiguous buffer, so
    /// that a batch of candidates can attend to the shared prefix and to its own earlier rows
    /// without first copying them together. The arithmetic and its order are the same either way.
    fn attend<'k>(
        &self,
        query: &[f32],
        visible: usize,
        key: impl Fn(usize) -> &'k [f32],
        value: impl Fn(usize) -> &'k [f32],
        scores: &mut [f32],
        target: &mut [f32],
    ) {
        let heads = self.config.n_head;
        let width = self.config.n_embd / heads;
        let scale = 1.0 / (width as f32).sqrt();
        for head in 0..heads {
            let span = head * width..(head + 1) * width;
            let query = &query[span.clone()];
            let mut highest = f32::NEG_INFINITY;
            for (step, score) in scores[..visible].iter_mut().enumerate() {
                *score = dot(query, &key(step)[span.clone()]) * scale;
                highest = highest.max(*score);
            }
            let mut sum = 0.0;
            for score in &mut scores[..visible] {
                *score = (*score - highest).exp();
                sum += *score;
            }
            let target = &mut target[span.clone()];
            for (step, &score) in scores[..visible].iter().enumerate() {
                let weight = score / sum;
                for (slot, &item) in target.iter_mut().zip(&value(step)[span.clone()]) {
                    *slot += weight * item;
                }
            }
        }
    }
}
/// `highest + ln Σ exp(logit − highest)` over a row of logits, with the maximum and the sum taken
/// in the same order as `SentenceModel::project` takes them.
fn log_normalizer(logits: &[f32]) -> f32 {
    let mut highest = f32::NEG_INFINITY;
    for &logit in logits {
        highest = highest.max(logit);
    }
    let sum: f32 = logits.iter().map(|logit| (logit - highest).exp()).sum();
    highest + sum.ln()
}

/// Parent identity in the trie of old positions and the temporary batch of
/// new positions. The final character itself is only scored, never forwarded.
#[derive(Clone, Copy, Hash, PartialEq, Eq)]
enum Parent {
    Cached(usize),
    New(usize),
}

struct TailPlan {
    tokens: Vec<u32>,
    past: Vec<usize>,
    fresh: Vec<usize>,
}

/// The full decision is staged. All these references are shared and
/// read-only, apart from memoizing a complete vocabulary projection.
struct Plan<'a> {
    model: &'a SentenceModel,
    prefix: &'a Prefix<'a>,
    history: &'a CandidateCache,
    previous: &'a [ScoredTail],
    tails: Vec<TailPlan>,
    rows: Vec<BatchRow>,
    hidden: Vec<Arc<HiddenState>>,
}

impl Plan<'_> {
    fn predictor(&self, tail: &TailPlan, offset: usize) -> &HiddenState {
        if offset == 0 {
            &self.prefix.last_hidden
        } else if offset <= tail.past.len() {
            &self.history.node(tail.past[offset - 1]).hidden
        } else {
            &self.hidden[tail.fresh[offset - 1 - tail.past.len()]]
        }
    }

    /// Project each missing row once, including older rows whose log Z
    /// was deliberately left unset during an earlier relative comparison.
    fn project<'a>(
        &'a self,
        gathered: &mut Vec<f32>,
        skip: usize,
        cancel: &dyn Fn() -> bool,
    ) -> Result<u64, Cancelled> {
        if self.model.self_normalized() || self.tails.is_empty() {
            return Ok(0);
        }
        let mut skipped = 0;
        let mut pending: Vec<&HiddenState> = Vec::with_capacity(self.rows.len() + 1);
        let mut visit = |state: &'a HiddenState, position: usize| {
            if state.log_normalizer.get().is_none() {
                if position < skip {
                    skipped += 1;
                } else {
                    pending.push(state);
                }
            }
        };
        for (row, state) in self.rows.iter().zip(&self.hidden) {
            visit(state, self.tails[row.context].past.len() + row.depth + 1);
        }
        visit(&self.prefix.last_hidden, 0);
        let mut seen = vec![false; self.history.len()];
        for tail in &self.tails {
            checkpoint(cancel)?;
            for (index, &id) in tail.past.iter().enumerate() {
                if !std::mem::replace(&mut seen[id], true) {
                    visit(&self.history.node(id).hidden, index + 1);
                }
            }
        }
        if !pending.is_empty() {
            let width = self.model.config.n_embd;
            // Fresh hidden rows are already contiguous. Keep their storage
            // when none were skipped. Exact retries may reuse this buffer.
            let present = if skip == 0
                && pending.len() >= self.hidden.len()
                && self.hidden.iter().all(|h| h.log_normalizer.get().is_none())
                && gathered.len() == self.hidden.len() * width
            {
                self.hidden.len()
            } else {
                gathered.clear();
                0
            };
            gathered.reserve_exact((pending.len() - present) * width);
            for state in &pending[present..] {
                gathered.extend_from_slice(&state.values);
            }
            let mut normalizers = Vec::with_capacity(pending.len());
            self.model
                .log_normalizers_into(gathered, &mut normalizers, cancel)?;
            for (state, value) in pending.into_iter().zip(normalizers) {
                let _ = state.log_normalizer.set(value);
            }
        }
        Ok(skipped)
    }

    /// Only *the previous decision* and earlier candidates in this decision
    /// determine segmentation of the f32 sums. Older KV hits change the
    /// amount of forward work but never the arithmetic grouping.
    fn score(
        &self,
        skip: usize,
        scores: &mut Vec<f32>,
        cancel: &dyn Fn() -> bool,
    ) -> Result<Vec<Arc<CandidateRun>>, Cancelled> {
        scores.clear();
        let mut runs: Vec<Arc<CandidateRun>> = Vec::with_capacity(self.tails.len());
        for (index, tail) in self.tails.iter().enumerate() {
            checkpoint(cancel)?;
            let tokens = &tail.tokens;
            let earlier = self.tails[..index]
                .iter()
                .zip(&runs)
                .map(|(plan, run)| (&plan.tokens, run));
            let prior = self.previous.iter().map(|(tokens, run)| (tokens, run));
            let exact = earlier
                .clone()
                .chain(prior.clone())
                .find(|(old, _)| *old == tokens)
                .map(|(_, run)| run);
            let run = if let Some(run) = exact.filter(|run| run.skip == skip) {
                Arc::clone(run)
            } else {
                let matched = match exact {
                    Some(run) => Some((run, tokens.len())),
                    None => earlier
                        .chain(prior)
                        .map(|(old, run)| {
                            let n = old.iter().zip(tokens).take_while(|(a, b)| a == b).count();
                            (run, n.min(tokens.len() - 1))
                        })
                        .max_by_key(|(_, n)| *n)
                        .filter(|(_, n)| *n > 0),
                };
                let mut starts = Vec::new();
                let mut cumulative = Vec::with_capacity(tokens.len());
                if let Some((source, common)) = matched {
                    starts.extend(source.starts.iter().copied().take_while(|&x| x < common));
                    if common < tokens.len() {
                        starts.push(common);
                    }
                    if source.skip == skip {
                        cumulative.extend_from_slice(&source.cumulative[..common]);
                    }
                } else {
                    starts.push(0);
                }
                for (group, &start) in starts.iter().enumerate() {
                    if start < cumulative.len() {
                        continue;
                    }
                    let end = starts.get(group + 1).copied().unwrap_or(tokens.len());
                    let mut running = 0.;
                    for (offset, &token) in tokens.iter().enumerate().take(end).skip(start) {
                        let state = self.predictor(tail, offset);
                        let logp = if offset < skip {
                            checkpoint(cancel)?;
                            self.model.token.dot_row(
                                &state.values,
                                token as usize,
                                self.model.config.n_embd,
                            )
                        } else {
                            self.model.log_probability_checked(state, token, cancel)?
                        };
                        running = if offset == start {
                            logp
                        } else {
                            running + logp
                        };
                        cumulative.push(if start == 0 {
                            running
                        } else {
                            cumulative[start - 1] + running
                        });
                    }
                }
                Arc::new(CandidateRun {
                    cumulative,
                    starts,
                    skip,
                })
            };
            scores.push(run.cumulative[tokens.len() - 1] / tokens.len() as f32);
            runs.push(run);
        }
        Ok(runs)
    }
}

impl Reranker {
    pub(super) fn score_indices_into_checked(
        &mut self,
        context: &str,
        candidates: &[&str],
        indices: impl Iterator<Item = usize> + Clone,
        scores: &mut Vec<f32>,
        cancel: &dyn Fn() -> bool,
    ) -> Result<(), Cancelled> {
        self.score_indices_mode(context, candidates, indices, scores, cancel, (0, &[]))
            .map(|_| ())
    }

    pub(super) fn score_indices_mode(
        &mut self,
        context: &str,
        candidates: &[&str],
        indices: impl Iterator<Item = usize> + Clone,
        scores: &mut Vec<f32>,
        cancel: &dyn Fn() -> bool,
        (skip, priors): (usize, &[f64]),
    ) -> Result<bool, Cancelled> {
        checkpoint(cancel)?;
        let longest = indices
            .clone()
            .map(|i| {
                candidates[i]
                    .chars()
                    .take(self.model.config.context)
                    .count()
            })
            .max()
            .unwrap_or(0);
        let tokens = self.model.prefix_tokens(context, longest);
        // Preserve a same-context prefill as a no-op even when a very long
        // candidate reduced the attention window of this decision.
        let untrimmed = if tokens.len() <= self.model.context_chars()
            && tokens.len() + longest >= self.model.config.context
        {
            let full = self.model.prefix_tokens(context, 0);
            (tokens != full).then_some(full)
        } else {
            None
        };
        let matched = self.cached.as_ref().is_some_and(|(old, _)| *old == tokens);
        let mut extended = 0;
        let replacement = if matched {
            None
        } else {
            let (prefix, retained) = self.changed_prefix(&tokens, cancel)?;
            extended = retained;
            Some((tokens, prefix))
        };
        let (_, prefix) = replacement
            .as_ref()
            .or(self.cached.as_ref())
            .expect("prepared prefix");
        let previous = if matched { self.resume.as_slice() } else { &[] };
        let capacity = indices.size_hint().0;
        scores.clear();
        scores.reserve_exact(capacity);
        let limit = self
            .model
            .config
            .context
            .saturating_sub(prefix.length)
            .max(1);
        // The persistent trie supplies only full token-prefix hits. Share the
        // rest of the paths in a temporary trie until the last checkpoint.
        let mut tails = Vec::with_capacity(capacity);
        let mut included = Vec::with_capacity(capacity);
        let mut rows = Vec::new();
        let mut known: HashMap<(Parent, u32), usize> = HashMap::new();
        let mut reused = 0;
        let mut historical = 0;
        for index in indices {
            checkpoint(cancel)?;
            let tokens = self.model.encode_limited(candidates[index], limit);
            included.push(!tokens.is_empty());
            if tokens.is_empty() {
                continue;
            }
            let inputs = &tokens[..tokens.len() - 1];
            let past = if matched {
                self.history.path(inputs)
            } else {
                Vec::new()
            };
            reused += past.len() as u64;
            historical += past.iter().filter(|&&id| self.history.is_older(id)).count() as u64;
            let mut fresh = Vec::with_capacity(inputs.len() - past.len());
            let mut parent = Parent::Cached(past.last().copied().unwrap_or(ROOT));
            for (depth, &token) in inputs[past.len()..].iter().enumerate() {
                let id = *known.entry((parent, token)).or_insert_with(|| {
                    rows.push(BatchRow {
                        token,
                        context: tails.len(),
                        parent: match parent {
                            Parent::Cached(_) => None,
                            Parent::New(i) => Some(i),
                        },
                        depth,
                    });
                    rows.len() - 1
                });
                fresh.push(id);
                parent = Parent::New(id);
            }
            tails.push(TailPlan {
                tokens,
                past,
                fresh,
            });
        }
        let contexts: Vec<_> = tails
            .iter()
            .map(|tail| BatchContext {
                prefix,
                history: Some(&self.history),
                path: &tail.past,
            })
            .collect();
        let mut states = self.model.run_batch(&contexts, &rows, cancel)?;
        let hidden = states
            .hidden
            .chunks_exact(self.model.config.n_embd)
            .map(|row| Arc::new(HiddenState::new(row.to_vec())))
            .collect();
        let plan = Plan {
            model: &self.model,
            prefix,
            history: &self.history,
            previous,
            tails,
            rows,
            hidden,
        };
        let mut skipped = plan.project(&mut states.hidden, skip, cancel)?;
        let mut runs = plan.score(skip, scores, cancel)?;
        let exact = skip > 0 && ranking::needs_exact(scores, priors, longest);
        if exact {
            // Use this same set of hidden rows for the full comparison. No
            // near-tie shortcut or partial score is ever published first.
            states.hidden.clear();
            plan.project(&mut states.hidden, 0, cancel)?;
            runs = plan.score(0, scores, cancel)?;
            skipped = 0;
        }
        let Plan {
            tails,
            rows,
            hidden,
            ..
        } = plan;
        if included.len() != tails.len() {
            let mut index = tails.len();
            scores.resize(included.len(), f32::NEG_INFINITY);
            for (i, valid) in included.into_iter().enumerate().rev() {
                scores[i] = if valid {
                    index -= 1;
                    scores[index]
                } else {
                    f32::NEG_INFINITY
                };
            }
        }

        // Stage at most the bounded number of new positions. They cannot
        // point into the ephemeral batch or own an evicted ancestor.
        let mut positions = Vec::with_capacity(rows.len().min(self.history.limit));
        for (row, state) in hidden.into_iter().take(self.history.limit).enumerate() {
            checkpoint(cancel)?;
            positions.push(Position::from_batch(
                &states.keys,
                &states.values,
                row,
                state,
            ));
        }
        checkpoint(cancel)?;
        self.stats.context_hits += u64::from(matched);
        self.stats.extended_context_nodes += extended as u64;
        self.stats.reused_nodes += reused;
        self.stats.history_hits += historical;
        self.stats.skipped_normalizers += skipped;
        self.stats.computed_nodes +=
            (rows.len() + if matched { 0 } else { prefix.length - extended }) as u64;
        if replacement.is_some() {
            self.cached = replacement;
            self.history.clear();
        }
        self.untrimmed = untrimmed;
        self.history.begin_round();
        for tail in &tails {
            self.history.touch(&tail.past);
        }
        let mut inserted = Vec::with_capacity(positions.len());
        for (row, position) in rows.iter().zip(positions) {
            let parent = row.parent.map_or_else(
                || tails[row.context].past.last().copied().unwrap_or(ROOT),
                |i| inserted[i],
            );
            let Some(id) = self.history.insert(parent, row.token, position) else {
                break;
            };
            inserted.push(id);
        }
        self.resume_scratch.extend(
            tails
                .into_iter()
                .zip(runs)
                .map(|(tail, run)| (tail.tokens, run)),
        );
        std::mem::swap(&mut self.resume, &mut self.resume_scratch);
        self.resume_scratch.clear();
        Ok(skip > 0 && !exact)
    }
}
