//! Ranking can omit a common additive constant. Absolute log probabilities
//! cannot, nor can candidate means with different denominators.
use super::{checkpoint, Cancelled, Reranker, SentenceModel, Tensor};

/// A tied leader or an invalid pool must preserve the original ordering. The
/// margin is between the two highest fused scores, even if neither is first.
fn fused(scores: &[f32], priors: &[f64]) -> (Option<usize>, f64) {
    if scores.len() < 2 || scores.len() != priors.len() {
        return (None, 0.0);
    }
    let mut winner = 0;
    let mut best = f64::NEG_INFINITY;
    let mut second = f64::NEG_INFINITY;
    for (i, (&score, &prior)) in scores.iter().zip(priors).enumerate() {
        let combined = 0.5 * prior + 0.5 * f64::from(score);
        if !combined.is_finite() {
            return (None, 0.0);
        }
        if combined > best {
            second = best;
            best = combined;
            winner = i;
        } else {
            second = second.max(combined);
        }
    }
    ((winner != 0).then_some(winner), best - second)
}

/// The hidden state predicting the first *different* character is still
/// shared by every candidate. Thus ["北京", "背景"] omits one partition
/// function and ["北京", "北境"] omits two. Count Unicode scalars, not bytes.
fn shared_predictions(candidates: &[&str], capacity: usize) -> usize {
    let Some((&first, rest)) = candidates.split_first() else {
        return 0;
    };
    let length = first.chars().take(capacity).count();
    if length == 0 || length == capacity || rest.is_empty() {
        return 0;
    }
    let mut common = length - 1;
    for next in rest {
        if next.chars().take(capacity).count() != length {
            return 0;
        }
        common = first
            .chars()
            .zip(next.chars())
            .take(common)
            .take_while(|(left, right)| left == right)
            .count();
    }
    common + 1
}

// Check once when creating a reranker. Scanning 12,288 immutable scales on
// every key would be particularly expensive for cached one-character pools.
pub(super) fn eligible(model: &SentenceModel) -> bool {
    if model.self_normalized()
        || model.config.context_chars.is_none()
        || model.config.n_embd > 448
        || model.config.vocab > 12288
        || model.config.context > 256
    {
        return false;
    }
    let Tensor::Quantized { scales, .. } = &model.token.inner else {
        return false;
    };
    model.final_weight.iter().all(|x| x.abs() <= 2.5)
        && model.final_bias.iter().all(|x| x.abs() <= 0.5)
        && scales.iter().all(|s| s.abs() <= 1.0 / 128.0)
}

/// With the bounds above, the normalized hidden vector has L2 norm below
/// 3.1 sqrt(d) and each token row at most sqrt(d). Hence |logit| < 1400,
/// |log Z| < 1420, and both paths sum terms smaller in magnitude than 3000.
/// A term undergoes at most n-1 additions (including carried prefix sums),
/// one subtraction and one division. The standard f32 rounding envelope for
/// the difference of two fused margins is 2 * 3000 * gamma(n+1), where
/// gamma(k) = k*u/(1-k*u), u = EPSILON/2. Leave room for f64 fusion as well.
/// Recompute close decisions with the absolute scoring path before publishing.
pub(super) fn needs_exact(scores: &[f32], priors: &[f64], length: usize) -> bool {
    let (_, margin) = fused(scores, priors);
    margin <= 4096.0 * f64::from(f32::EPSILON) * (length as f64 + 3.0)
}

impl Reranker {
    /// Fuse per-character model scores with the host's per-character priors.
    /// The input slice is already filtered. The returned zero-based index is
    /// relative to that slice, or None to keep its leader. The second value is
    /// the winning margin, zero on ties or invalid input. For well-separated
    /// v2 desktop candidates it can differ from the absolute margin by f32
    /// roundoff. Absolute score APIs always include every required log Z.
    pub fn rank_with_margin_cancellable(
        &mut self,
        context: &str,
        candidates: &[&str],
        priors: &[f64],
        cancel: &dyn Fn() -> bool,
    ) -> Result<(Option<usize>, f64), Cancelled> {
        checkpoint(cancel)?;
        if candidates.len() < 2
            || priors.len() != candidates.len()
            || candidates.iter().any(|s| s.is_empty())
            || !priors.iter().all(|p| p.is_finite())
        {
            return Ok((None, 0.0));
        }
        // Keep f64 fusion error below 1e-10 even for outlying host priors.
        // Unbounded finite priors are still valid for the absolute path.
        let skip = if self.supports_relative_rank && priors.iter().all(|p| p.abs() <= 65536.0) {
            shared_predictions(candidates, self.model.config.context)
        } else {
            0
        };
        let mut scores = std::mem::take(&mut self.scores_scratch);
        let result = self.score_indices_mode(
            context,
            candidates,
            0..candidates.len(),
            &mut scores,
            cancel,
            (skip, priors),
        );
        let choice = result.map(|_| fused(&scores, priors));
        self.scores_scratch = scores;
        choice
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{tests::cache_test_model, FORWARD_POSITIONS, VOCABULARY_PROJECTIONS};
    use std::{cell::Cell, env, fs, path::PathBuf, sync::Arc};

    // The tiny model has exactly representable quantized token embeddings.
    // Give it desktop scoring semantics without shipping any real weights.
    fn desktop() -> Arc<SentenceModel> {
        let mut m = cache_test_model();
        let model = Arc::get_mut(&mut m).unwrap();
        let Tensor::Float(ref values) = model.token.inner else {
            unreachable!();
        };
        model.token.inner = Tensor::Quantized {
            values: values.iter().map(|x| (x * 128.0) as i8).collect(),
            scales: vec![1.0 / 128.0; model.config.vocab],
        };
        model.config.context_chars = Some(model.config.context - 1);
        m
    }

    fn projections() -> usize {
        VOCABULARY_PROJECTIONS.with(Cell::get)
    }

    #[test]
    fn rank_stable_ties_validation_and_unicode_lengths() {
        assert_eq!(shared_predictions(&["你", "𠀀"], 8), 1);
        assert_eq!(shared_predictions(&["𠀀你", "𠀀好"], 8), 2);
        assert_eq!(shared_predictions(&["你好", "你好"], 8), 2);
        assert_eq!(shared_predictions(&["你好", "𠀀"], 8), 0);
        assert_eq!(shared_predictions(&["你好", "你吗"], 2), 0);
        assert_eq!(shared_predictions(&["", ""], 8), 0);
        assert_eq!(fused(&[-3., -1., -2.], &[0., 0., 1.]), (Some(1), 0.0));
        assert_eq!(fused(&[-3., -1., -2.], &[0., 0., 0.]), (Some(1), 0.5));
        assert_eq!(fused(&[-1., -2.], &[0., 1.]), (None, 0.0));
        let mut rank = Reranker::new(desktop());
        for invalid in [&[0.0][..], &[0.0, f64::NAN], &[f64::INFINITY, 0.0]] {
            assert_eq!(
                rank.rank_with_margin_cancellable("", &["你", "我"], invalid, &|| false),
                Ok((None, 0.0))
            );
        }
        assert_eq!(
            rank.rank_with_margin_cancellable("我", &["", "你"], &[0., 0.], &|| false),
            Ok((None, 0.0))
        );
        assert_eq!(rank.stats(), crate::ReuseStats::default());
    }

    #[test]
    fn unknown_scoring_ranges_use_the_full_path() {
        assert!(!eligible(&cache_test_model()));
        let mut model = desktop();
        assert!(eligible(&model));
        let mut rank = Reranker::new(model.clone());
        let _ = rank
            .rank_with_margin_cancellable("", &["你", "我"], &[0., -1e20], &|| false)
            .unwrap();
        assert_eq!(rank.stats().skipped_normalizers, 0);
        drop(rank);
        let model = Arc::get_mut(&mut model).unwrap();
        model.final_weight[0] = f32::NAN;
        assert!(!eligible(model));
        model.final_weight[0] = 1.;
        model.final_bias[0] = -0.6;
        assert!(!eligible(model));
        model.final_bias[0] = 0.;
        let Tensor::Quantized { scales, .. } = &mut model.token.inner else {
            unreachable!()
        };
        scales[0] = 0.1;
        assert!(!eligible(model));
    }

    #[test]
    fn only_nonshared_rows_are_projected_and_absolute_requests_remain_exact() {
        let model = desktop();
        for (texts, skipped, projected) in [
            (["你", "吗", "好"], 1, 0),
            (["你好我", "你好你", "你好很"], 3, 0),
            (["你好我", "你吗很", "你好你"], 2, 2),
            (["你好", "你吗", "我很"], 1, 2),
            (["你好", "你", "我很"], 0, 3),
        ] {
            let prior = [-30., 0., -10.];
            let mut rank = Reranker::new(model.clone());
            let mut reference = Reranker::new(model.clone());
            let expected = reference.log_probabilities("我", &texts);
            let before = projections();
            let decision = rank
                .rank_with_margin_cancellable("我", &texts, &prior, &|| false)
                .unwrap();
            assert_eq!(decision.0, Some(1));
            assert!((decision.1 - fused(&expected, &prior).1).abs() < 1e-5);
            assert_eq!(rank.stats().skipped_normalizers, skipped, "{texts:?}");
            assert_eq!(projections() - before, projected, "{texts:?}");
            let before = FORWARD_POSITIONS.with(Cell::get);
            assert_eq!(rank.log_probabilities("我", &texts), expected);
            assert_eq!(
                FORWARD_POSITIONS.with(Cell::get),
                before,
                "must reuse KV even across scoring modes"
            );
        }
    }

    #[test]
    fn tiny_margins_use_exact_normalization_and_do_not_repeat_forward() {
        let model = desktop();
        let texts = ["你好你", "你好很"];
        let before = FORWARD_POSITIONS.with(Cell::get);
        let scores = Reranker::new(model.clone()).log_probabilities("吗", &texts);
        let count = FORWARD_POSITIONS.with(Cell::get) - before;
        for delta in [0., -1e-10, 1e-10] {
            let priors = [0., f64::from(scores[0]) - f64::from(scores[1]) + delta];
            let mut rank = Reranker::new(model.clone());
            let before = (projections(), FORWARD_POSITIONS.with(Cell::get));
            let decision = rank
                .rank_with_margin_cancellable("吗", &texts, &priors, &|| false)
                .unwrap();
            assert_eq!(decision, fused(&scores, &priors));
            assert_eq!(rank.stats().skipped_normalizers, 0);
            assert_eq!(projections() - before.0, 3);
            assert_eq!(FORWARD_POSITIONS.with(Cell::get) - before.1, count);
        }
    }

    #[test]
    fn cancellation_during_exact_fallback_keeps_the_previous_complete_decision() {
        let model = desktop();
        let input = ["你好", "你吗"];
        let next = ["我很你", "我很你"];
        let make_rank = || {
            let mut rank = Reranker::new(model.clone());
            rank.log_probabilities("我", &input);
            rank
        };
        let calls = Cell::new(0);
        make_rank()
            .rank_with_margin_cancellable("很", &next, &[0., 0.], &|| {
                calls.set(calls.get() + 1);
                false
            })
            .unwrap();
        for stop in 1..=calls.get() {
            let mut rank = make_rank();
            let before = rank.stats();
            let checked = Cell::new(0);
            assert_eq!(
                rank.rank_with_margin_cancellable("很", &next, &[0., 0.], &|| {
                    checked.set(checked.get() + 1);
                    checked.get() == stop
                }),
                Err(Cancelled),
                "stop={stop}"
            );
            assert_eq!(rank.stats(), before);
            let forward = FORWARD_POSITIONS.with(Cell::get);
            rank.log_probabilities("我", &input);
            assert_eq!(FORWARD_POSITIONS.with(Cell::get), forward, "stop={stop}");
        }
    }

    #[test]
    fn changing_shared_depth_across_decisions_never_reuses_a_partial_probability() {
        let model = desktop();
        let mut rank = Reranker::new(model.clone());
        let mut reference = Reranker::new(model);
        let prior = [-100., 0., -50.];
        let cases = [
            ["你好我很", "你好我吗", "你好我你"],
            ["你很我吗", "你好我很", "很好我吗"],
            ["你好我很", "你好我吗", "你好我你"],
            ["你", "你吗", "你好我吗"],
            ["你很好", "你很我", "你好吗"],
            ["你", "好", "很"],
        ];
        for texts in cases.iter().chain(cases.iter().rev()) {
            let expected = reference.log_probabilities("我", texts);
            let actual = rank
                .rank_with_margin_cancellable("我", texts, &prior, &|| false)
                .unwrap();
            let want = fused(&expected, &prior);
            assert_eq!(actual.0, want.0);
            assert!(
                (actual.1 - want.1).abs() < 1e-5,
                "{texts:?} {actual:?} {want:?}"
            );
        }
        for texts in &cases {
            assert_eq!(
                rank.log_probabilities("我", texts),
                reference.log_probabilities("我", texts)
            );
        }
    }

    #[test]
    fn every_shared_depth_matches_reference_on_both_sides_of_a_tie() {
        // Exercise all possible split points in the tiny position window.
        // Keep both scorers hot across grows, shrinks, and changed priors: a
        // stale offset can otherwise be invisible on a cold decision.
        let model = desktop();
        let mut rank = Reranker::new(model.clone());
        let mut absolute = Reranker::new(model);
        for length in (1..8).chain((1..7).rev()) {
            let first = "你".repeat(length);
            for split in 0..length {
                let second = "你".repeat(split) + &"我".repeat(length - split);
                let texts = [first.as_str(), second.as_str()];
                for delta in [0.4, -0.4, 0.0, 1e-9, -1e-9] {
                    let scores = absolute.log_probabilities("你吗", &texts);
                    let priors = [0., f64::from(scores[0]) - f64::from(scores[1]) + delta];
                    let expected = fused(&scores, &priors);
                    let actual = rank
                        .rank_with_margin_cancellable("你吗", &texts, &priors, &|| false)
                        .unwrap();
                    assert_eq!(actual.0, expected.0, "{texts:?} delta={delta}");
                    if delta.abs() < 1e-6 {
                        assert_eq!(actual.1.to_bits(), expected.1.to_bits());
                    } else {
                        assert!((actual.1 - expected.1).abs() < 1e-5, "{texts:?}");
                    }
                }
            }
        }
    }

    #[test]
    #[ignore = "set MSIME_MODEL_DIR to the two released v2 models"]
    fn real_models_optimized_rank_matches_absolute_and_golden_picks() {
        #[derive(serde::Deserialize)]
        struct Case {
            model: String,
            context: String,
            candidates: Vec<String>,
            pick: usize,
        }
        let models = PathBuf::from(env::var_os("MSIME_MODEL_DIR").unwrap());
        for name in ["rerank-6x256.safetensors", "rerank-8x448.safetensors"] {
            let model =
                Arc::new(SentenceModel::load(&fs::read(models.join(name)).unwrap()).unwrap());
            let mut rank = Reranker::new(model.clone());
            let mut reference = Reranker::new(model.clone());
            let mut seen = 0;
            for line in include_str!("../tests/golden.jsonl").lines() {
                let case: Case = serde_json::from_str(line).unwrap();
                if case.model != name {
                    continue;
                }
                seen += 1;
                let texts: Vec<_> = case.candidates.iter().map(String::as_str).collect();
                let expected = reference.log_probabilities(&case.context, &texts);
                let priors = vec![0.; texts.len()];
                let actual = rank
                    .rank_with_margin_cancellable(&case.context, &texts, &priors, &|| false)
                    .unwrap();
                assert_eq!(actual.0, fused(&expected, &priors).0);
                assert_eq!(actual.0.unwrap_or(0), case.pick);
                assert!((actual.1 - fused(&expected, &priors).1).abs() < 1e-5);
                // Force the first two candidates to straddle a tie while
                // keeping other alternatives one point behind. A cached
                // relative run must not leak into the exact comparison.
                let mut priors: Vec<_> = expected.iter().map(|&s| -f64::from(s) - 2.).collect();
                priors[0] = -f64::from(expected[0]);
                for delta in [0., -1e-10, 1e-10] {
                    priors[1] = -f64::from(expected[1]) + delta;
                    let actual = rank
                        .rank_with_margin_cancellable(&case.context, &texts, &priors, &|| false)
                        .unwrap();
                    assert_eq!(actual, fused(&expected, &priors));
                }
                assert_eq!(rank.log_probabilities(&case.context, &texts), expected);
            }
            assert_eq!(seen, 10);
            let saved = rank.stats().skipped_normalizers;
            assert_eq!(saved == 0, model.self_normalized());
            println!("{name}: {seen} reference pools, skipped {saved} vocabulary projections");
        }
    }
}
