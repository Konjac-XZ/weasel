//! Append committed text to a contiguous prefix. The previous decision can
//! still be used if this one is cancelled, so no cached layer is mutated.
use super::*;
use candidate_cache::CandidateCache;

impl Reranker {
    /// Prepare committed text without scoring a dummy candidate or flushing
    /// existing candidates for an unchanged context. A smaller position window
    /// requested later is checked by the ordinary scorer, as on a cold call.
    pub fn prefill_cancellable(
        &mut self,
        context: &str,
        cancel: &dyn Fn() -> bool,
    ) -> Result<(), Cancelled> {
        self.prefill_with_progress(context, cancel, &mut |_, _, _| {})
    }

    /// Report (completed layers, all layers, newly computed positions)
    /// between layers. A callback can briefly service a foreground request
    /// on the same thread. The partial prefix remains private until commit.
    pub fn prefill_with_progress(
        &mut self,
        context: &str,
        cancel: &dyn Fn() -> bool,
        progress: &mut dyn FnMut(usize, usize, usize),
    ) -> Result<(), Cancelled> {
        checkpoint(cancel)?;
        let tokens = self.model.prefix_tokens(context, 0);
        if self.cached.as_ref().is_some_and(|(old, _)| *old == tokens)
            || self.untrimmed.as_ref() == Some(&tokens)
        {
            return Ok(());
        }
        let (prefix, retained) = self.changed_prefix_with_progress(&tokens, cancel, progress)?;
        checkpoint(cancel)?;
        self.stats.prefills += 1;
        self.stats.extended_context_nodes += retained as u64;
        self.stats.computed_nodes += (tokens.len() - retained) as u64;
        self.cached = Some((tokens, prefix));
        self.untrimmed = None;
        self.resume.clear();
        self.history.clear();
        Ok(())
    }

    /// Reuse only positions with unchanged absolute position embeddings.
    pub(super) fn changed_prefix(
        &self,
        tokens: &[u32],
        cancel: &dyn Fn() -> bool,
    ) -> Result<(Prefix<'static>, usize), Cancelled> {
        self.changed_prefix_with_progress(tokens, cancel, &mut |_, _, _| {})
    }

    fn changed_prefix_with_progress(
        &self,
        tokens: &[u32],
        cancel: &dyn Fn() -> bool,
        progress: &mut dyn FnMut(usize, usize, usize),
    ) -> Result<(Prefix<'static>, usize), Cancelled> {
        let previous = self.cached.as_ref().and_then(|(old, prefix)| {
            tokens
                .strip_prefix(old.as_slice())
                .map(|extra| (prefix, extra))
        });
        let Some((prefix, extra)) = previous else {
            return Ok((
                self.model
                    .prefix_forward(None, None, tokens, cancel, progress)?,
                0,
            ));
        };
        debug_assert!(!extra.is_empty());
        // A committed word often appeared in an earlier decision. Pass
        // borrowed row indices directly to the layer loop, including when
        // the final character is still missing its forward pass.
        let path = self.history.path(extra);
        let retained = prefix.length + path.len();
        let extended = self.model.prefix_forward(
            Some(prefix),
            (!path.is_empty()).then_some((&self.history, path.as_slice())),
            &extra[path.len()..],
            cancel,
            progress,
        )?;
        Ok((extended, retained))
    }
}

impl SentenceModel {
    pub(super) fn run_prefix_checked(
        &self,
        tokens: &[u32],
        cancel: &dyn Fn() -> bool,
    ) -> Result<Prefix<'static>, Cancelled> {
        self.prefix_forward(None, None, tokens, cancel, &mut |_, _, _| {})
    }

    #[cfg(test)]
    pub(super) fn extend_prefix_checked(
        &self,
        prefix: &Prefix<'_>,
        tokens: &[u32],
        cancel: &dyn Fn() -> bool,
    ) -> Result<Prefix<'static>, Cancelled> {
        self.prefix_forward(Some(prefix), None, tokens, cancel, &mut |_, _, _| {})
    }

    fn prefix_forward(
        &self,
        prefix: Option<&Prefix<'_>>,
        path: Option<(&CandidateCache, &[usize])>,
        tokens: &[u32],
        cancel: &dyn Fn() -> bool,
        progress: &mut dyn FnMut(usize, usize, usize),
    ) -> Result<Prefix<'static>, Cancelled> {
        checkpoint(cancel)?;
        let width = self.config.n_embd;
        let prior = prefix.map_or(0, |p| p.length);
        let base = prior + path.map_or(0, |(_, ids)| ids.len());
        debug_assert!(base + tokens.len() <= self.config.context);
        let mut x = if tokens.is_empty() {
            Vec::new()
        } else {
            self.embed(tokens, base)
        };
        let mut scratch = FeedForwardScratch::default();
        let mut keys = Vec::with_capacity(self.blocks.len());
        let mut values = Vec::with_capacity(self.blocks.len());

        for (layer, block) in self.blocks.iter().enumerate() {
            checkpoint(cancel)?;
            if !tokens.is_empty() {
                self.normalize_attention_into(&x, block, &mut scratch);
                self.qkv_into_checked(block, &mut scratch, cancel)?;
            }
            let (k, v) = split_qkv_into(
                &scratch.hidden,
                tokens.len(),
                width,
                prefix.map_or(&[][..], |p| &p.keys[layer][..prior * width]),
                prefix.map_or(&[][..], |p| &p.values[layer][..prior * width]),
                path.map_or(&[][..], |(_, ids)| ids)
                    .iter()
                    .map(|&id| path.unwrap().0.node(id).layer(layer)),
                &mut scratch.normalized,
            );
            if tokens.is_empty() {
                keys.push(k);
                values.push(v);
                continue;
            }
            // Last layer: retain every new K and V, but only the final
            // query's output can contribute to the next prediction.
            let first = if layer + 1 == self.blocks.len() {
                tokens.len() - 1
            } else {
                0
            };
            let start = first * width;
            let attended = self.attention_checked(
                &scratch.normalized[start..],
                &k,
                &v,
                tokens.len() - first,
                base + first,
                cancel,
            )?;
            self.project_attention_into_checked(&attended, block, &mut scratch, cancel)?;
            for (slot, value) in x[start..].iter_mut().zip(&scratch.normalized) {
                *slot += *value;
            }
            self.feed_forward_checked(&mut x[start..], block, &mut scratch, cancel)?;
            keys.push(k);
            values.push(v);
            if layer + 1 < self.blocks.len() {
                progress(layer + 1, self.blocks.len(), tokens.len());
            }
        }

        if tokens.is_empty() {
            let (cache, ids) = path.expect("only an all-cached append can have no new tokens");
            let last = cache.node(*ids.last().expect("nonempty path"));
            return Ok(Prefix {
                length: base,
                keys: Cow::Owned(keys),
                values: Cow::Owned(values),
                #[cfg(test)]
                terminal: None,
                last_hidden: Arc::clone(&last.hidden),
            });
        }
        scratch.normalized.resize(width, 0.0);
        layer_norm_into(
            &x[x.len() - width..],
            &self.final_weight,
            &self.final_bias,
            width,
            &mut scratch.normalized,
        );
        checkpoint(cancel)?;
        Ok(Prefix {
            length: base + tokens.len(),
            keys: Cow::Owned(keys),
            values: Cow::Owned(values),
            #[cfg(test)]
            terminal: None,
            last_hidden: Arc::new(HiddenState::new(scratch.normalized)),
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::prefix_final_row_tests::model;
    use std::cell::Cell;

    fn same_prefix(a: &Prefix<'_>, b: &Prefix<'_>) {
        let bits = |v: &[f32]| v.iter().map(|x| x.to_bits()).collect::<Vec<_>>();
        assert_eq!(a.length, b.length);
        assert!(a.terminal.is_none() && b.terminal.is_none());
        for (left, right) in [(&a.keys, &b.keys), (&a.values, &b.values)] {
            assert_eq!(left.len(), right.len());
            for (x, y) in left.iter().zip(right.iter()) {
                assert_eq!(bits(x), bits(y));
            }
        }
        assert_eq!(bits(&a.last_hidden.values), bits(&b.last_hidden.values));
    }

    #[test]
    fn foreground_work_between_layers_never_exposes_a_partial_prefix() {
        let model = Arc::new(model(32, 2, 4, true));
        let mut rank = Reranker::new(model.clone());
        let first = "前文";
        let next = "前文和下一段";
        rank.prefill_cancellable(first, &|| false).unwrap();
        let prefix = model.run_prefix(&model.prefix_tokens(first, 0));
        let expected = model.run_prefix(&model.prefix_tokens(next, 0));
        let fresh = expected.length - prefix.length;
        let stop = Cell::new(false);
        let before = rank.stats();
        let cancelled = rank.prefill_with_progress(next, &|| stop.get(), &mut |done, total, n| {
            assert_eq!((total, n), (4, fresh));
            stop.set(done == 2);
        });
        assert!(cancelled.is_err());
        same_prefix(&rank.cached.as_ref().unwrap().1, &prefix);
        assert_eq!(rank.stats().prefills, before.prefills);

        let mut visited = Vec::new();
        rank.prefill_with_progress(next, &|| false, &mut |done, total, n| {
            visited.push((done, total, n));
            if done == 2 {
                let mut temporary = Reranker::new(model.clone());
                temporary.prefill_cancellable("临时", &|| false).unwrap();
            }
        })
        .unwrap();
        assert_eq!(visited, [(1, 4, fresh), (2, 4, fresh), (3, 4, fresh)]);
        same_prefix(&rank.cached.as_ref().unwrap().1, &expected);
        assert_eq!(
            rank.stats().computed_nodes - before.computed_nodes,
            fresh as u64
        );
        rank.prefill_with_progress(next, &|| false, &mut |_, _, _| panic!("cache hit"))
            .unwrap();
    }

    #[test]
    fn only_new_positions_run_and_all_layers_match_recomputation() {
        let tokens: Vec<u32> = std::iter::once(BOS)
            .chain((0..63).map(|i| 3 + i % 5))
            .collect();
        for (width, layers, quantized) in [(8, 1, false), (32, 3, true), (12, 2, false)] {
            let m = model(width, 2, layers, quantized);
            let mut prefix = m.run_prefix(&tokens[..1]);
            for end in [2, 5, 12, 63, 64] {
                let suffix = &tokens[prefix.length..end];
                FORWARD_POSITIONS.with(|v| v.set(0));
                ATTENTION_POSITIONS.with(|v| v.set(0));
                let next = m.extend_prefix_checked(&prefix, suffix, &|| false).unwrap();
                assert_eq!(FORWARD_POSITIONS.with(Cell::get), suffix.len());
                assert_eq!(
                    ATTENTION_POSITIONS.with(Cell::get),
                    (layers - 1) * suffix.len() + 1
                );
                same_prefix(&next, &m.run_prefix(&tokens[..end]));
                prefix = next;
            }
        }
    }

    #[test]
    fn cancelled_append_preserves_the_previous_prediction_and_kv() {
        let m = model(8, 2, 2, true);
        let tokens = [BOS, 3, 4, 6, 7, 5];
        let prefix = m.run_prefix(&tokens[..3]);
        let before = m.log_probability(&prefix.last_hidden, 4);
        let expected = m.run_prefix(&tokens);
        let count = Cell::new(0);
        let once = |stop| {
            count.set(0);
            m.extend_prefix_checked(&prefix, &tokens[3..], &|| {
                count.set(count.get() + 1);
                count.get() == stop
            })
        };
        same_prefix(&once(0).unwrap(), &expected);
        let checkpoints = count.get();
        assert!(checkpoints > 1);
        for stop in 1..=checkpoints {
            assert!(matches!(once(stop), Err(Cancelled)));
            assert_eq!(
                before.to_bits(),
                m.log_probability(&prefix.last_hidden, 4).to_bits()
            );
        }
        same_prefix(&prefix, &m.run_prefix(&tokens[..3]));
        same_prefix(&once(0).unwrap(), &expected);
    }

    #[test]
    fn prefill_preserves_current_candidates_even_with_a_reduced_window() {
        for context in ["我", "我你很好吗我"] {
            let model = crate::tests::cache_test_model();
            let mut rank = Reranker::new(model.clone());
            let candidates = ["你好很", "你好我"];
            let expected = rank.log_probabilities(context, &candidates);
            let before = rank.stats();
            let retained = Arc::downgrade(&rank.resume[0].1);
            let path = rank.history.path(&rank.resume[0].0);
            for _ in 0..3 {
                rank.prefill_cancellable(context, &|| false).unwrap();
                assert_eq!(rank.stats(), before);
                assert_eq!(rank.history.path(&rank.resume[0].0), path);
                assert!(Arc::ptr_eq(&retained.upgrade().unwrap(), &rank.resume[0].1));
            }
            assert_eq!(rank.log_probabilities(context, &candidates), expected);
            assert_eq!(rank.stats().computed_nodes, before.computed_nodes);
        }
    }

    #[test]
    fn prefill_commits_only_after_the_last_checkpoint() {
        let model = crate::tests::cache_test_model();
        let prepare = || {
            let mut rank = Reranker::new(model.clone());
            rank.log_probabilities("我", &["你好很", "你好我"]);
            rank.log_probabilities("我", &["好吗", "很你"]);
            rank
        };
        // Full trie hit, mixed hit/fresh, and unrelated context.
        for (context, retained) in [("我你好", 4), ("我你好很", 4), ("很我你", 0)] {
            let mut rank = prepare();
            let count = Cell::new(0);
            let before = rank.stats();
            let prefix = model.run_prefix(&model.prefix_tokens(context, 0));
            rank.prefill_cancellable(context, &|| {
                count.set(count.get() + 1);
                false
            })
            .unwrap();
            assert!(count.get() > 1);
            same_prefix(&rank.cached.as_ref().unwrap().1, &prefix);
            assert_eq!(
                rank.stats().extended_context_nodes - before.extended_context_nodes,
                retained
            );
            assert_eq!(
                rank.stats().computed_nodes - before.computed_nodes,
                prefix.length as u64 - retained
            );
            assert_eq!(rank.stats().prefills, 1);
            assert!(rank.resume.is_empty());
            assert_eq!(rank.history.len(), 0);
            let expected = rank.log_probabilities(context, &["很好", "很你"]);
            assert_eq!(rank.stats().context_hits, before.context_hits + 1);

            for stop in 1..=count.get() {
                let mut cancelled = prepare();
                let original = cancelled.stats();
                let old = model.run_prefix(&model.prefix_tokens("我", 0));
                let run = Arc::downgrade(&cancelled.resume[1].1);
                let id = cancelled.history.path(&model.encode("你好"))[1];
                let hidden = Arc::downgrade(&cancelled.history.node(id).hidden);
                let n = Cell::new(0);
                let result = cancelled.prefill_cancellable(context, &|| {
                    n.set(n.get() + 1);
                    n.get() == stop
                });
                assert_eq!(result, Err(Cancelled));
                assert_eq!(cancelled.stats(), original);
                same_prefix(&cancelled.cached.as_ref().unwrap().1, &old);
                assert!(Arc::ptr_eq(&run.upgrade().unwrap(), &cancelled.resume[1].1));
                assert!(Arc::ptr_eq(
                    &hidden.upgrade().unwrap(),
                    &cancelled.history.node(id).hidden
                ));
                cancelled.prefill_cancellable(context, &|| false).unwrap();
                same_prefix(&cancelled.cached.as_ref().unwrap().1, &prefix);
                assert_eq!(
                    cancelled.log_probabilities(context, &["很好", "很你"]),
                    expected
                );
            }
        }
    }
}
