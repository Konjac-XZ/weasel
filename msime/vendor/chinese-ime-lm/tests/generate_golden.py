# /// script
# requires-python = ">=3.11"
# dependencies = ["numpy==2.5.5", "safetensors==0.8.0", "scipy==1.18.1"]
# ///
"""Regenerate golden.jsonl with uv run tests/generate_golden.py.

MSIME_MODEL_DIR must contain the two model-v1 and two rerank-v2-safetensors
release files from https://github.com/metasequoiaime/chinese-ime-lm/releases.
This intentionally uses independent, single-sequence FP64 attention with no
KV cache. See docs/format.md and neural/choice/model.py::lm_step upstream.
"""
import hashlib
import json
import os
from pathlib import Path

os.environ["OPENBLAS_NUM_THREADS"] = "1"
import numpy as np
from safetensors import safe_open
from scipy.special import erf, log_softmax, softmax

# Synthetic examples only. Adjacent pools also exercise prefix continuation,
# demotion, context reset, duplicate scores, mixed lengths and unknown tokens.
CASES = [
    ("", ["方案", "反感", "翻案"]),
    ("中国的", ["首度", "首都", "手都"]),
    ("中国的", ["首都机场", "首度记者", "首都机厂", "首都"]),
    ("中国的", ["首都机厂", "首都机场", "首都机场"]),
    ("天气预报说，明天", ["会下雨", "会下于", "回夏雨"]),
    ("天气预报说明天", ["会下雨", "会下于", "回夏雨"]),
    ("今天开会。\n", ["明天再说", "明天在说", "明天再"]),
    ("", ["我", "握", "窝"]),
    ("🧩", ["北京", "背景", "背影"]),
    ("沿着河岸慢慢走过一座木桥，" * 5 + "到达", ["目的地", "木笛的", "墓地的"]),
]
FILES = {
    "sentence-model.safetensors": "86ac529510cb3b4968a5e6ade83ec8080f5b34a0a681e75c362accbbd387d1c1",
    "sentence-model-desktop.safetensors": "0a6ecba69bf1d39c7eb49549c716477dd6c03fdf05757773e1f50435262fb469",
    "rerank-6x256.safetensors": "6582643f0aa6f28d07717d752b20adf09f92ae240c6813bc48e35c016df64dfe",
    "rerank-8x448.safetensors": "94f76e88f8a3fca46c8b1e704f189ce32fedd24d1ea281508733ee3cab986b84",
}


def read(path):
    if hashlib.sha256(path.read_bytes()).hexdigest() != FILES[path.name]:
        raise ValueError(f"Unexpected model version: {path}")
    with safe_open(path, framework="numpy") as f:
        cfg = json.loads(f.metadata()["config"])
        ids = {char: i for i, char in enumerate(json.loads(f.metadata()["vocab"]))}
        w = {k: f.get_tensor(k).astype(np.float64) for k in f.keys()}
    for k in list(w):
        if k.endswith(".scale"):
            w[k[:-6]] *= w.pop(k)[:, None]
    return cfg, ids, w


def reference(model, context, word):
    cfg, ids, w = model
    seq = [2] + [ids.get(ch, 1) for ch in context + word]
    n = len(seq) - 1
    x = w["tok.weight"][seq[:-1]] + w["pos.weight"][:n]
    heads, width = cfg["n_head"], cfg["n_embd"]
    causal = np.triu(np.full((n, n), -np.inf), 1)

    def norm(x, key):
        z = (x - x.mean(1, keepdims=True)) / np.sqrt(x.var(1, keepdims=True) + 1e-5)
        return z * w[key + ".weight"] + w[key + ".bias"]

    def linear(x, key):
        return x @ w[key + ".weight"].T + w[key + ".bias"]

    for i in range(cfg["n_layer"]):
        p = f"blocks.{i}."
        qkv = linear(norm(x, p + "ln1"), p + "qkv")
        q, k, v = [t.reshape(n, heads, -1).transpose(1, 0, 2) for t in np.split(qkv, 3, 1)]
        att = softmax(q @ k.transpose(0, 2, 1) / np.sqrt(width // heads) + causal, axis=-1)
        x += linear((att @ v).transpose(1, 0, 2).reshape(n, width), p + "proj")
        y = linear(norm(x, p + "ln2"), p + "fc")
        if cfg.get("gelu_tanh"):
            g = np.tanh(np.sqrt(2 / np.pi) * (y + 0.044715 * y**3))
        else:
            g = erf(y / np.sqrt(2))
        x += linear(0.5 * y * (1 + g), p + "out")
    logits = norm(x[-len(word):], "ln_f") @ w["tok.weight"].T
    # The 8M model omits log Z even for the first character.
    if not cfg.get("self_normalized"):
        logits = log_softmax(logits, axis=-1)
    return float(logits[np.arange(len(word)), seq[-len(word):]].mean())


def generate():
    for name in FILES:
        model = read(Path(os.environ["MSIME_MODEL_DIR"]) / name)
        cfg = model[0]
        for context, candidates in CASES:
            room = min(cfg.get("context_chars", cfg["context"] - 1),
                       cfg["context"] - max(map(len, candidates)) - 1)
            scores = [reference(model, context[-room:], word) for word in candidates]
            yield dict(model=name, context=context, candidates=candidates,
                       scores=[round(v, 6) for v in scores], pick=int(np.argmax(scores)))
        del model


if __name__ == "__main__":
    lines = [json.dumps(row, ensure_ascii=False) for row in generate()]
    Path(__file__).with_name("golden.jsonl").write_text("\n".join(lines) + "\n", encoding="utf8", newline="\n")
