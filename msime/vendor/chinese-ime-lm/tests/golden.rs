//! In this crate, set MSIME_MODEL_DIR to the directory containing the
//! original release files, then run:
//! cargo test --release --test golden -- --ignored --nocapture
//! To check just one release add e.g. v2_8m before the double dash.
//!
//! These synthetic pools have no personal data. The independent FP64
//! reference in generate_golden.py models the *safetensors* weights.
//! Official dynamic uint8 ORT files have a different activation quantizer.
use chinese_ime_lm::{Reranker, SentenceModel};
use serde::Deserialize;
use std::{path::PathBuf, sync::Arc};

#[derive(Deserialize)]
struct Case {
    model: String,
    context: String,
    candidates: Vec<String>,
    scores: Vec<f32>,
    pick: usize,
}

fn verify(filename: &str) {
    let dir = PathBuf::from(std::env::var_os("MSIME_MODEL_DIR").expect("set MSIME_MODEL_DIR"));
    let mut path = dir.join(filename);
    // Accept the original local aliases used by format_tests as well.
    if !path.exists() {
        match filename {
            "sentence-model-desktop.safetensors" => path = dir.join("old.safetensors"),
            "sentence-model.safetensors" => {
                if let Some(legacy) = std::env::var_os("MSIME_LEGACY_4M") {
                    path = legacy.into();
                }
            }
            _ => {}
        }
    }
    let data = std::fs::read(&path).unwrap_or_else(|err| panic!("{}: {err}", path.display()));
    let model = Arc::new(SentenceModel::load(&data).unwrap());
    let small = filename == "rerank-6x256.safetensors";
    assert_eq!(model.self_normalized(), small);
    assert_eq!(model.gelu_tanh(), small);
    if filename.starts_with("rerank-") {
        assert_eq!(model.context_chars(), 64);
    }
    let mut rank = Reranker::new(model.clone());
    let mut pools = 0;
    let mut worst = 0.0_f32;
    let mut worst_delta = 0.0_f32;
    for line in include_str!("golden.jsonl").lines() {
        let case: Case = serde_json::from_str(line).unwrap();
        if case.model != filename {
            continue;
        }
        pools += 1;
        let words: Vec<_> = case.candidates.iter().map(String::as_str).collect();
        let cold = model.score(&case.context, &words);
        let warm = rank
            .log_probabilities_cancellable(&case.context, &words, &|| false)
            .unwrap();
        let repeat = rank.log_probabilities(&case.context, &words);
        for (mode, actual) in [("cold", cold), ("warm", warm), ("repeat", repeat)] {
            assert_eq!(actual.len(), case.scores.len());
            let mut pick = 0;
            for (i, (&value, &expected)) in actual.iter().zip(&case.scores).enumerate() {
                let err = (value - expected).abs();
                let delta = ((value - actual[0]) - (expected - case.scores[0])).abs();
                // The legacy scalar f32 reduction covers up to 12,288
                // exponentials. Its log Z can differ by ~1.1e-4 from f64.
                assert!(err <= 0.0002 && delta <= 0.0002,
                    "{filename} pool {pools} {mode} index {i}: {value} vs {expected}, delta error {delta}");
                worst = worst.max(err);
                worst_delta = worst_delta.max(delta);
                if value > actual[pick] {
                    pick = i;
                }
            }
            assert_eq!(pick, case.pick, "{filename} pool {pools} {mode}");
        }
    }
    assert_eq!(pools, 10);
    println!(
        "{filename}: {pools} pools, max score error {worst:.8}, max margin error {worst_delta:.8}"
    );
}

#[test]
#[ignore = "requires model-v1 weights"]
fn v1_4m() {
    verify("sentence-model.safetensors")
}

#[test]
#[ignore = "requires model-v1 weights"]
fn v1_25m() {
    verify("sentence-model-desktop.safetensors")
}

#[test]
#[ignore = "requires rerank-v2-safetensors weights"]
fn v2_8m() {
    verify("rerank-6x256.safetensors")
}

#[test]
#[ignore = "requires rerank-v2-safetensors weights"]
fn v2_25m() {
    verify("rerank-8x448.safetensors")
}
