use super::{tests::cache_test_model, Config, ModelError, SentenceModel, Weights, BOS};
use serde_json::{json, Value};
use std::sync::Arc;

fn metadata() -> Value {
    json!({
        "format":"chinese-ime-lm", "version":"1", "precision":"int8",
        "tied_embeddings":"true",
        "config": {
            "vocab":12288, "n_embd":448, "n_head":8, "n_layer":8, "context":256,
            "context_chars":64, "gelu_tanh":false, "self_normalized":false
        }
    })
}

fn config(mut meta: Value) -> Result<Config, ModelError> {
    meta["config"] = Value::String(meta["config"].to_string());
    let header = serde_json::to_vec(&json!({"__metadata__":meta})).unwrap();
    let mut bytes = (header.len() as u64).to_le_bytes().to_vec();
    bytes.extend(header);
    Config::from_weights(&Weights::parse(&bytes)?)
}

#[test]
fn rerank_options_must_be_complete_and_supported() {
    assert_eq!(config(metadata()).unwrap().context_chars, Some(64));
    for key in ["context_chars", "gelu_tanh", "self_normalized"] {
        let mut meta = metadata();
        meta["config"].as_object_mut().unwrap().remove(key);
        assert!(config(meta).is_err(), "{key}");
    }
    for (key, value) in [
        ("gelu_tanh", json!(true)),
        ("self_normalized", json!(true)),
        ("context_chars", json!(65)),
        ("context", json!(128)),
        ("n_head", json!(4)),
    ] {
        let mut meta = metadata();
        meta["config"][key] = value;
        assert!(config(meta).is_err(), "{key}");
    }
    let mut meta = metadata();
    for key in ["context_chars", "gelu_tanh", "self_normalized"] {
        meta["config"].as_object_mut().unwrap().remove(key);
    }
    assert!(config(meta.clone()).is_err());
    meta["config"]["context"] = json!(128);
    assert_eq!(config(meta).unwrap().context_chars, None);
}

#[test]
fn small_model_requires_both_inference_flags() {
    let mut meta = metadata();
    meta["config"]["n_embd"] = json!(256);
    meta["config"]["n_head"] = json!(4);
    meta["config"]["n_layer"] = json!(6);
    meta["config"]["gelu_tanh"] = json!(true);
    meta["config"]["self_normalized"] = json!(true);
    assert!(config(meta.clone()).unwrap().is_rerank_8m());
    for key in ["gelu_tanh", "self_normalized"] {
        let mut altered = meta.clone();
        altered["config"][key] = json!(false);
        assert!(config(altered.clone()).is_err());
        altered["config"].as_object_mut().unwrap().remove(key);
        assert!(config(altered).is_err());
    }
}

#[test]
fn rejects_incompatible_metadata() {
    for key in ["format", "version", "precision", "tied_embeddings"] {
        let mut meta = metadata();
        meta[key] = json!("unsupported");
        assert!(config(meta).is_err(), "{key}");
    }
}

#[test]
fn windows_reserve_the_candidate_and_cap_committed_characters() {
    let mut model = Arc::try_unwrap(cache_test_model()).unwrap();
    model.config.context = 256;
    model.config.context_chars = Some(64);
    let tail = "你".repeat(64);
    let longer = format!("我{tail}");
    assert_eq!(
        model.prefix_tokens(&longer, 1),
        model.prefix_tokens(&tail, 1)
    );
    assert_eq!(model.prefix_tokens(&longer, 1).len(), 65);
    assert_eq!(model.prefix_tokens(&longer, 200).len(), 56);
    assert_eq!(model.prefix_tokens(&longer, 255), vec![BOS]);
}

#[test]
fn next_character_distribution_respects_committed_window() {
    let mut model = Arc::try_unwrap(cache_test_model()).unwrap();
    let tail = "你好我";
    let longer = format!("很{tail}");
    assert_ne!(
        model.next_log_probabilities(&longer),
        model.next_log_probabilities(tail)
    );
    model.config.context_chars = Some(3);
    assert_eq!(
        model.next_log_probabilities(&longer),
        model.next_log_probabilities(tail)
    );
}

fn load_release(filename: &str) -> SentenceModel {
    let dir = std::path::PathBuf::from(std::env::var_os("MSIME_MODEL_DIR").unwrap());
    let mut path = dir.join(filename);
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
    let bytes = std::fs::read(&path).unwrap_or_else(|err| panic!("{}: {err}", path.display()));
    SentenceModel::load(&bytes).unwrap()
}

#[test]
#[ignore = "set MSIME_MODEL_DIR to the directory containing the original releases"]
fn released_model_files() {
    let old = load_release("sentence-model-desktop.safetensors");
    assert_eq!((old.context_length(), old.context_chars()), (128, 127));
    assert!(!old.self_normalized() && !old.gelu_tanh());
    let new = load_release("rerank-8x448.safetensors");
    assert_eq!((new.context_length(), new.context_chars()), (256, 64));
    assert!(!new.self_normalized() && !new.gelu_tanh());
    let small = load_release("rerank-6x256.safetensors");
    assert_eq!((small.context_length(), small.context_chars()), (256, 64));
    assert!(small.self_normalized() && small.gelu_tanh());
}

#[test]
#[ignore = "set MSIME_MODEL_DIR to the directory containing sentence-model.safetensors"]
fn legacy_small_model() {
    let old = load_release("sentence-model.safetensors");
    assert_eq!((old.context_length(), old.context_chars()), (64, 63));
    assert!(!old.self_normalized() && !old.gelu_tanh());
}
