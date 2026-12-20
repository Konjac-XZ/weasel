//! Identical, public-text workloads for generic/native/optimized builds. No user input is read.
use chinese_ime_lm::{Reranker, SentenceModel};
use std::{sync::Arc, time::Instant};

fn report(name: &str, mut times: Vec<f64>, scores: &[f32], bits: &[Vec<u32>]) {
    let raw = times.clone();
    times.sort_by(f64::total_cmp);
    let percentile =
        |p: f64| times[((times.len() as f64 * p).ceil() as usize - 1).min(times.len() - 1)];
    println!("{{\"case\":\"{name}\",\"samples\":{},\"p50_ms\":{},\"p95_ms\":{},\"max_ms\":{},\"scores\":{:?},\"score_bits\":{:?},\"samples_ms\":{:?}}}",times.len(),percentile(0.5),percentile(0.95),times.last().unwrap(),scores,bits,raw);
}

fn main() {
    let path = std::env::args().nth(1).expect("model path");
    let model = Arc::new(SentenceModel::load(&std::fs::read(path).unwrap()).unwrap());
    let short = ["背景", "北京", "背影"];
    let sentences = [
        "我明天下午准备去公园散步然后回家吃饭",
        "我明天下午准备去公园散步然后回家做饭",
        "我明天下午准备去公园散步然后回家看书",
        "我明天下午准备去公园散步然后回家休息",
        "我明天下午准备去公园散步然后回家睡觉",
        "我们今天上午需要到公司开会讨论项目",
        "他们今天晚上打算去医院检查身体情况",
        "这个周末大家可以去学校参加体育活动",
        "如果明天天气很好就一起去商场购买东西",
    ];
    let scenarios = [
        ("context_words", "我明天想去", short.to_vec()),
        ("shared_prefix_5", "", sentences[..5].to_vec()),
        (
            "context_changed_5",
            "今天工作结束以后我想安排一下明天的活动",
            sentences[..5].to_vec(),
        ),
        (
            "diverse_9",
            "今天工作结束以后我想安排一下明天的活动",
            sentences.to_vec(),
        ),
    ];
    for (name, context, texts) in scenarios {
        assert!(texts
            .iter()
            .flat_map(|t| t.chars())
            .all(|c| model.token(c).is_some()));
        let mut times = Vec::new();
        let mut scores = Vec::new();
        let mut bits = Vec::new();
        for run in 0..41 {
            let mut rank = Reranker::new(model.clone());
            let start = Instant::now();
            scores = rank.log_probabilities(context, &texts);
            if run == 0 {
                bits.push(scores.iter().map(|v| v.to_bits()).collect());
            }
            if run > 0 {
                times.push(start.elapsed().as_secs_f64() * 1000.0);
            }
        }
        report(name, times, &scores, &bits);
    }
    let mut times = Vec::new();
    let mut scores = Vec::new();
    let mut bits = Vec::new();
    for run in 0..31 {
        let mut rank = Reranker::new(model.clone());
        for length in 2..=20 {
            let texts: Vec<String> = sentences[..5]
                .iter()
                .map(|t| t.chars().take(length).collect())
                .collect();
            let refs: Vec<&str> = texts.iter().map(String::as_str).collect();
            let start = Instant::now();
            scores = rank.log_probabilities("今天", &refs);
            if run == 0 {
                bits.push(scores.iter().map(|v| v.to_bits()).collect());
            }
            if run > 0 {
                times.push(start.elapsed().as_secs_f64() * 1000.0);
            }
        }
    }
    report("incremental_5", times, &scores, &bits);
}
