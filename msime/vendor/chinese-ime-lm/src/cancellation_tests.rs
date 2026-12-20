use super::*;
use std::cell::Cell;

fn facts(_: usize) -> CandidateFacts {
    CandidateFacts {
        answers_key: true,
        trusted_dictionary_hit: false,
    }
}

#[test]
fn cancellation_at_every_checkpoint_leaves_reusable_complete_state() {
    let model = super::tests::cache_test_model();
    let current = ["你好我很", "你好你吗", "你很"];
    let next = ["你好我", "你吗很", "你好你很"];
    for warm in [false, true] {
        for context in ["我", "很"] {
            let prepare = || {
                let mut rank = Reranker::new(model.clone());
                if warm {
                    rank.log_probabilities("我", &["你好", "你吗"]);
                }
                rank
            };
            let mut trace = prepare();
            let count = Cell::new(0);
            trace
                .best_where_cancellable(context, &current, facts, &|| {
                    count.set(count.get() + 1);
                    false
                })
                .unwrap();
            let expected = trace.log_probabilities(context, &next);
            for stop in 1..=count.get() {
                let mut rank = prepare();
                let before = rank.stats();
                let cached = rank.cached.as_ref().map(|(tokens, _)| tokens.clone());
                let runs: Vec<_> = rank.resume.iter().map(|(_, run)| Arc::clone(run)).collect();
                let calls = Cell::new(0);
                let result = rank.best_where_cancellable(context, &current, facts, &|| {
                    calls.set(calls.get() + 1);
                    calls.get() == stop
                });
                assert_eq!(
                    result,
                    Err(Cancelled),
                    "warm={warm}, context={context}, stop={stop}"
                );
                assert_eq!(rank.stats(), before);
                assert_eq!(
                    rank.cached.as_ref().map(|(tokens, _)| tokens.clone()),
                    cached
                );
                assert_eq!(rank.resume.len(), runs.len());
                assert!(rank
                    .resume
                    .iter()
                    .zip(&runs)
                    .all(|((_, left), right)| Arc::ptr_eq(left, right)));
                let actual = rank.log_probabilities(context, &next);
                for (a, b) in actual.iter().zip(&expected) {
                    assert!(
                        (a - b).abs() < 1e-5,
                        "partial cache leaked at checkpoint {stop}: {actual:?} != {expected:?}"
                    );
                }
                assert_eq!(
                    rank.best_where(context, &next, facts),
                    trace.best_where(context, &next, facts)
                );
                // A changed prefix after cancellation must also drop all old-prefix tails.
                let changed = rank.log_probabilities("你很", &next);
                let fresh = Reranker::new(model.clone()).log_probabilities("你很", &next);
                for (a, b) in changed.iter().zip(fresh) {
                    assert!((a - b).abs() < 1e-5);
                }
            }
        }
    }
}

#[test]
fn cancelled_normalization_never_initializes_once_lock() {
    let model = super::tests::cache_test_model();
    let prefix = model.run_prefix(&[BOS]);
    let calls = Cell::new(0);
    let result = model.log_probability_checked(&prefix.last_hidden, 3, &|| {
        calls.set(calls.get() + 1);
        calls.get() >= 4
    });
    assert_eq!(result, Err(Cancelled));
    assert!(prefix.last_hidden.log_normalizer.get().is_none());
    assert!(model.log_probability(&prefix.last_hidden, 3).is_finite());
}

#[test]
fn interrupting_first_new_candidate_keeps_previous_complete_runs() {
    let model = super::tests::cache_test_model();
    let mut rank = Reranker::new(model);
    rank.log_probabilities("我", &["你好", "你吗"]);
    let retained: Vec<_> = rank
        .resume
        .iter()
        .map(|(_, run)| Arc::downgrade(run))
        .collect();
    let calls = Cell::new(0);
    assert_eq!(
        rank.best_where_cancellable("我", &["你好很", "你吗很"], facts, &|| {
            calls.set(calls.get() + 1);
            calls.get() == 3
        }),
        Err(Cancelled)
    );
    assert_eq!(rank.resume.len(), 2);
    assert!(retained.iter().all(|run| run.upgrade().is_some()));
}
