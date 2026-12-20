//! Public-text stress case, measuring cancellation -> worker return, including scheduling.
use chinese_ime_lm::{CandidateFacts, Reranker, SentenceModel};
use std::{
    sync::{
        atomic::{AtomicBool, Ordering},
        mpsc, Arc,
    },
    time::{Duration, Instant},
};

fn main() {
    let path = std::env::args().nth(1).expect("model path");
    let model = Arc::new(SentenceModel::load(&std::fs::read(path).unwrap()).unwrap());
    for cancel in [false, true] {
        let mut samples = Vec::new();
        for _ in 0..20 {
            let flag = Arc::new(AtomicBool::new(false));
            let worker_flag = flag.clone();
            let model = model.clone();
            let (tx, rx) = mpsc::sync_channel(1);
            let worker = std::thread::spawn(move || {
                let first = std::cell::Cell::new(true);
                let mut rank = Reranker::new(model);
                let texts = [
                    "我明天下午准备去公园散步然后回家吃饭",
                    "我们今天上午需要到公司开会讨论项目",
                    "他们今天晚上打算去医院检查身体情况",
                    "这个周末大家可以去学校参加体育活动",
                    "如果明天天气很好就一起去商场购买东西",
                ];
                rank.best_where_cancellable(
                    "今天工作结束以后我想安排一下明天的活动",
                    &texts,
                    |_| CandidateFacts {
                        answers_key: true,
                        trusted_dictionary_hit: false,
                    },
                    &|| {
                        if first.replace(false) {
                            tx.send(()).unwrap();
                        }
                        cancel && worker_flag.load(Ordering::Acquire)
                    },
                )
            });
            rx.recv_timeout(Duration::from_secs(10)).unwrap();
            std::thread::sleep(Duration::from_millis(2));
            let start = Instant::now();
            flag.store(true, Ordering::Release);
            let result = worker.join().unwrap();
            samples.push(start.elapsed().as_secs_f64() * 1000.0);
            assert_eq!(result.is_err(), cancel);
        }
        samples.sort_by(f64::total_cmp);
        println!(
            "{{\"cancel\":{cancel},\"samples\":20,\"p50_ms\":{},\"p95_ms\":{},\"max_ms\":{}}}",
            samples[9], samples[18], samples[19]
        );
    }
}
