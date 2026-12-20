//! Bounded-wait quick-model inference: one running job, one replaceable latest job and one reply.
#[cfg(test)]
use super::Request;
use super::{load_model, scoring::Plan, timer, warm::Prefetch, Reply, Reranker};
pub(super) type QuickResult = (Option<usize>, String, f64, f64);
use std::{
    sync::{
        atomic::{AtomicU64, Ordering},
        Arc, Condvar, Mutex,
    },
    thread::JoinHandle,
    time::{Duration, Instant},
};

struct Job {
    sequence: u64,
    request: Plan,
    cold_limit: usize,
    deadline: Instant,
}
// Only the provisional answer may use a short suffix. A committed context
// which has already been prepared is always consumed in full.
fn fast_context(text: &str, prepared: bool, limit: usize) -> &str {
    if limit == 0 || text.len() <= limit || prepared {
        return text;
    }
    text.char_indices()
        .rev()
        .nth(limit - 1)
        .map_or(text, |(i, _)| &text[i..])
}
#[derive(Default)]
struct State {
    stop: bool,
    prefetch: Prefetch,
    prepared: Option<Arc<str>>,
    job: Option<Job>,
    reply: Option<(u64, Reply)>,
    error: Option<String>,
    shortened: u64,
    #[cfg(test)]
    started: u64,
    #[cfg(test)]
    cancelled: u64,
}
impl State {
    fn prepared_for(&self, context: &str) -> bool {
        self.prepared.as_deref() == Some(context)
    }
}
#[derive(Default)]
struct Shared {
    state: Mutex<State>,
    ready: Condvar,
    latest: AtomicU64,
    reply_ready: timer::ReplySignal,
}

fn score_job(reranker: &mut Reranker, shared: &Shared, job: Job, prepared: bool) {
    let start = Instant::now();
    let full = job.request.raw.context.as_str();
    let context = fast_context(full, prepared, job.cold_limit);
    let shortened = full.len() != context.len();
    let best = crate::scoring::decide_with_context(reranker, &job.request, context, &|| {
        shared.latest.load(Ordering::Acquire) != job.sequence
    });
    let Ok((best, margin)) = best else {
        #[cfg(test)]
        {
            shared.state.lock().unwrap().cancelled += 1;
        }
        return;
    };
    let mut state = shared.state.lock().unwrap();
    if state.stop {
        return;
    }
    if shared.latest.load(Ordering::Acquire) != job.sequence {
        return;
    }
    state.shortened += u64::from(shortened);
    state.reply = Some((
        job.sequence,
        Reply {
            request: job.request,
            shortened,
            best,
            margin,
            finished: Instant::now(),
            milliseconds: start.elapsed().as_secs_f64() * 1000.0,
        },
    ));
    shared.reply_ready.notify();
}

// A long prefill can otherwise occupy the worker for the entire foreground
// budget. Yield to at most one provisional request, preserving every layer.
struct InFlightPrefill<'a> {
    warm: &'a crate::warm::PrefixWork,
    initial: u64,
    started: Instant,
    served: bool,
}

impl InFlightPrefill<'_> {
    fn take_urgent(
        &mut self,
        shared: &Shared,
        done: usize,
        layers: usize,
        fresh: usize,
    ) -> Option<Job> {
        if self.served || shared.latest.load(Ordering::Acquire) == self.initial {
            return None;
        }
        let mut state = shared.state.lock().unwrap();
        if self.warm.cancelled() || state.stop {
            return None;
        }
        let job = state.job.as_ref()?;
        let limit = job.cold_limit;
        if limit == 0 || job.request.raw.context != self.warm.text.as_ref() {
            return None;
        }
        // Ignore the cheaper last layer. Computing even the short prefix
        // from scratch must involve fewer positions across all layers.
        let left = layers - done - 1;
        if left * fresh <= layers * (limit + 1) {
            return None;
        }
        // Estimate work from measured layers on this CPU, leaving at least
        // a third of the remaining deadline for the candidates themselves.
        let now = Instant::now();
        let budget = job.deadline.checked_duration_since(now)?;
        let per_layer = now.duration_since(self.started) / done as u32;
        if budget.is_zero() || per_layer * left as u32 <= budget * 2 / 3 {
            return None;
        }
        self.served = true;
        #[cfg(test)]
        {
            state.started = job.sequence;
        }
        state.job.take()
    }
}

fn run(path: String, shared: &Shared) {
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let model = load_model(&path)?;
        let mut reranker = Reranker::new(model.clone());
        loop {
            let (job, prepared) = {
                let mut state = shared.state.lock().unwrap();
                while !state.stop && state.job.is_none() && !state.prefetch.pending() {
                    state = shared.ready.wait(state).unwrap();
                }
                if state.stop {
                    return Ok::<(), String>(());
                }
                if std::mem::take(&mut state.prefetch.reset) {
                    state.prepared = None;
                    drop(state);
                    reranker = Reranker::new(model.clone());
                    continue;
                }
                // A provisional short-context pass can meet its deadline
                // before a queued full prefill. Keep that prefill for later
                // keys. Full-context fallback needs the entire prefix anyway.
                let provisional = state.job.as_ref().is_some_and(|job| job.cold_limit != 0);
                if !provisional && state.prefetch.pending() {
                    let warm = state.prefetch.take().expect("prefix is ready");
                    let initial = shared.latest.load(Ordering::Acquire);
                    drop(state);
                    let mut active = InFlightPrefill {
                        warm: &warm,
                        initial,
                        started: Instant::now(),
                        served: false,
                    };
                    let result = reranker.prefill_with_progress(
                        &warm.text,
                        &|| warm.cancelled(),
                        &mut |done, layers, fresh| {
                            if let Some(job) = active.take_urgent(shared, done, layers, fresh) {
                                let mut quick = Reranker::for_single_decision(model.clone());
                                score_job(&mut quick, shared, job, false);
                            }
                        },
                    );
                    let mut state = shared.state.lock().unwrap();
                    state.prepared =
                        (result.is_ok() && !warm.cancelled()).then(|| warm.text.clone());
                    state.prefetch.finish(result.is_ok());
                    continue;
                }
                let job = state.job.take().expect("job is ready");
                #[cfg(test)]
                {
                    state.started = job.sequence;
                }
                let prepared = state.prepared_for(&job.request.raw.context);
                if !prepared {
                    state.prepared = None;
                }
                (job, prepared)
            };
            score_job(&mut reranker, shared, job, prepared);
        }
    }));
    let error = match result {
        Ok(Ok(())) => None,
        Ok(Err(error)) => Some(error),
        Err(_) => Some("model worker panicked".into()),
    };
    if let Some(error) = error {
        shared.state.lock().unwrap_or_else(|e| e.into_inner()).error = Some(error);
        shared.reply_ready.notify();
    }
}

pub(super) struct Session {
    shared: Arc<Shared>,
    worker: Option<JoinHandle<()>>,
    pending: Option<(u64, Plan)>,
    cached: Option<Reply>,
    pub(super) budget: Duration,
    pub(super) cold_limit: usize,
}
impl Session {
    pub(super) fn open(path: String, budget_ms: u64) -> Result<Self, String> {
        let shared = Arc::new(Shared {
            reply_ready: timer::ReplySignal::new(),
            ..Default::default()
        });
        let state = shared.clone();
        let worker = std::thread::Builder::new()
            .name(crate::worker_name("rime-msime", &path))
            .spawn(move || run(path, &state))
            .map_err(|e| e.to_string())?;
        Ok(Self {
            shared,
            worker: Some(worker),
            pending: None,
            cached: None,
            budget: Duration::from_millis(budget_ms.min(50)),
            cold_limit: 0,
        })
    }

    // Called only on the engine thread. Neither Lua nor engine objects cross to the worker.
    pub(super) fn cancel(&mut self) {
        if self.pending.take().is_some() {
            let mut state = self.shared.state.lock().unwrap();
            self.shared.latest.fetch_add(1, Ordering::Release);
            state.job = None;
            state.reply = None;
        }
    }

    pub(super) fn warm(&mut self, text: Option<Arc<str>>) {
        self.cancel();
        self.cached = None;
        let mut state = self.shared.state.lock().unwrap();
        if let Some(text) = text {
            state.prefetch.schedule(text)
        } else {
            state.prefetch.clear()
        }
        self.shared.ready.notify_one();
    }

    pub(super) fn warm_stats(&self) -> (u64, u64, u64, u64, u64) {
        let state = self.shared.state.lock().unwrap();
        let p = &state.prefetch;
        (
            p.started,
            p.completed,
            p.interrupted,
            p.joined,
            state.shortened,
        )
    }

    fn collect(&mut self) -> Option<String> {
        let mut state = self.shared.state.lock().unwrap();
        if let Some((sequence, reply)) = state.reply.take() {
            if self
                .pending
                .as_ref()
                .is_some_and(|(id, request)| *id == sequence && *request == reply.request)
            {
                self.cached = Some(reply);
                self.pending = None;
            }
        }
        state.error.clone()
    }

    #[cfg(test)]
    fn decide(&mut self, request: Request) -> (Option<usize>, String, f64) {
        let (best, status, ms, _) = self.decide_since(request.prepare(), Instant::now(), false);
        (best, status, ms)
    }

    pub(super) fn decide_since(
        &mut self,
        request: Plan,
        entered: Instant,
        strict: bool,
    ) -> QuickResult {
        let deadline = entered + self.budget;
        let expired = || (None, "timeout".to_string(), 0.0, 0.0);
        if let Some(error) = self.collect() {
            return (None, format!("unavailable: {error}"), 0.0, 0.0);
        }
        if let Some(reply) = &self.cached {
            if reply.request == request {
                // Reconsider a short answer only at the start of a new call.
                // A prefill finishing during the wait must not swallow the
                // provisional reply that this call is waiting for.
                let ready = || {
                    self.shared
                        .state
                        .lock()
                        .unwrap()
                        .prepared_for(&request.raw.context)
                };
                if !reply.shortened || (strict && !ready()) {
                    let result = (
                        reply.best,
                        "cached".into(),
                        reply.milliseconds,
                        reply.margin,
                    );
                    self.cancel();
                    return result;
                }
                self.cached = None;
            }
        }
        if strict && Instant::now() >= deadline {
            self.cancel();
            return expired();
        }
        if self
            .pending
            .as_ref()
            .is_some_and(|(_, old)| *old == request)
        {
            return (None, "busy".into(), 0.0, 0.0);
        }
        {
            let mut state = self.shared.state.lock().unwrap();
            let sequence = self
                .shared
                .latest
                .fetch_add(1, Ordering::Release)
                .wrapping_add(1);
            state.prefetch.foreground(&request.raw.context);
            state.job = Some(Job {
                sequence,
                request: request.clone(),
                cold_limit: if strict { self.cold_limit } else { 0 },
                deadline,
            });
            state.reply = None;
            self.pending = Some((sequence, request.clone()));
        }
        self.shared.ready.notify_one();
        // The clock starts before the FFI parser, other worker and queue.
        // A late reply may be reused by the next query, never this one.
        loop {
            if let Some(error) = self.collect() {
                return (None, format!("unavailable: {error}"), 0.0, 0.0);
            }
            if let Some(reply) = &self.cached {
                if reply.request == request {
                    if reply.finished > deadline {
                        return expired();
                    }
                    return (
                        reply.best,
                        "scored".into(),
                        reply.milliseconds,
                        reply.margin,
                    );
                }
            }
            if Instant::now() >= deadline {
                if strict {
                    self.cancel()
                }
                return expired();
            }
            self.shared
                .reply_ready
                .wait(&self.shared.state, deadline, |state| {
                    state.reply.is_none() && state.error.is_none()
                });
        }
    }
}
impl Drop for Session {
    fn drop(&mut self) {
        {
            let mut state = self.shared.state.lock().unwrap_or_else(|e| e.into_inner());
            state.stop = true;
            state.prefetch.clear();
            state.job = None;
            state.reply = None;
            self.shared.latest.fetch_add(1, Ordering::Release);
        }
        self.shared.ready.notify_one();
        if let Some(worker) = self.worker.take() {
            let _ = worker.join();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn short_suffix_only_for_unprepared_provisional_answers() {
        let text = "上下文，𠀀末";
        assert_eq!(fast_context(text, false, 2), "𠀀末");
        assert_eq!(fast_context(text, false, 3), "，𠀀末");
        assert_eq!(fast_context(text, true, 2), text);
        assert_eq!(fast_context(text, false, 0), text);
        assert_eq!(fast_context(text, false, 64), text);
    }

    fn request(context: &str) -> Request {
        Request {
            context: context.into(),
            texts: vec!["天气预抱".into(), "天气预报".into()],
            facts: vec![(true, false); 2],
            evidence: None,
            policy_key: String::new(),
        }
    }
    fn manual() -> Session {
        Session {
            shared: Arc::new(Shared::default()),
            worker: None,
            pending: None,
            cached: None,
            budget: Duration::ZERO,
            cold_limit: 0,
        }
    }
    fn complete(session: &mut Session, sequence: u64, request: Request, best: usize) {
        let mut state = session.shared.state.lock().unwrap();
        state.job = None;
        state.reply = Some((
            sequence,
            Reply {
                request: request.prepare(),
                shortened: false,
                margin: 0.0,
                finished: Instant::now(),
                best: Some(best),
                milliseconds: 1.0,
            },
        ));
    }

    #[test]
    fn slow_prefill_only_yields_once_for_a_matching_provisional_job() {
        let shared = Shared::default();
        let text = "上文".repeat(32);
        let mut prefetch = Prefetch::default();
        prefetch.schedule(text.as_str().into());
        let work = prefetch.take().unwrap();
        let now = Instant::now();
        let mut active = InFlightPrefill {
            warm: &work,
            initial: 0,
            started: now - Duration::from_secs(2),
            served: false,
        };
        let enqueue = |context: &str, cold_limit, deadline| {
            let sequence = shared.latest.fetch_add(1, Ordering::Release) + 1;
            shared.state.lock().unwrap().job = Some(Job {
                sequence,
                request: request(context).prepare(),
                cold_limit,
                deadline,
            });
        };
        // Deliberately generous simulated timings. No sleeps or timed waits.
        let future = now + Duration::from_secs(6);
        enqueue("另一段", 8, future);
        assert!(active.take_urgent(&shared, 1, 6, 65).is_none());
        enqueue(&text, 0, future);
        assert!(active.take_urgent(&shared, 1, 6, 65).is_none());
        enqueue(&text, 8, now);
        assert!(active.take_urgent(&shared, 1, 6, 65).is_none());
        enqueue(&text, 8, future);
        assert!(active.take_urgent(&shared, 1, 6, 2).is_none());
        assert!(active.take_urgent(&shared, 5, 6, 65).is_none());
        assert_eq!(active.take_urgent(&shared, 1, 6, 65).unwrap().sequence, 4);
        enqueue(&text, 8, future);
        assert!(active.take_urgent(&shared, 2, 6, 65).is_none());
        active.served = false;
        prefetch.clear();
        assert!(active.take_urgent(&shared, 1, 6, 65).is_none());
        assert_eq!(
            shared.state.lock().unwrap().job.as_ref().unwrap().sequence,
            5
        );
    }

    #[test]
    fn parser_and_slow_queue_charge_the_deadline_before_enqueue() {
        let mut s = manual();
        s.budget = Duration::from_millis(8);
        let past = Instant::now() - Duration::from_millis(15);
        let reply = s.decide_since(request("我").prepare(), past, true);
        assert_eq!(reply.1, "timeout");
        assert!(s.pending.is_none() && s.shared.state.lock().unwrap().job.is_none());
    }
    #[test]
    fn only_matching_prefill_supersedes_a_cached_suffix_on_replay() {
        let mut session = manual();
        let text = "这是超过八个字的完整上文";
        let plan = request(text).prepare();
        session.cold_limit = 8;
        session.cached = Some(Reply {
            request: plan.clone(),
            shortened: true,
            margin: 0.5,
            finished: Instant::now(),
            best: Some(1),
            milliseconds: 1.0,
        });
        // Zero budget permits cache hits but never starts another strict job.
        let replay = |s: &mut Session| s.decide_since(plan.clone(), Instant::now(), true).1;
        assert_eq!(replay(&mut session), "cached");
        session.shared.state.lock().unwrap().prepared = Some("其他上文".into());
        assert_eq!(replay(&mut session), "cached");
        session.shared.state.lock().unwrap().prepared = Some(text.into());
        assert_eq!(replay(&mut session), "timeout");
        assert!(session.cached.is_none() && session.pending.is_none());
    }
    #[test]
    fn changed_request_replaces_queue_same_request_does_not_restart() {
        let mut session = manual();
        assert_eq!(session.decide(request("旧")).1, "timeout");
        let old = session.pending.as_ref().unwrap().0;
        assert_eq!(session.decide(request("旧")).1, "busy");
        assert_eq!(session.shared.latest.load(Ordering::Acquire), old);
        for context in ["中", "新", "最新"] {
            assert_eq!(session.decide(request(context)).1, "timeout");
            assert_eq!(
                session
                    .shared
                    .state
                    .lock()
                    .unwrap()
                    .job
                    .as_ref()
                    .unwrap()
                    .request
                    .raw,
                request(context)
            );
        }
        assert_eq!(session.pending.as_ref().unwrap().0, old + 3);
    }
    #[test]
    fn stale_reply_neither_promotes_nor_clears_latest_pending() {
        let mut session = manual();
        session.decide(request("旧"));
        let old = session.pending.as_ref().unwrap().0;
        session.decide(request("新"));
        let new = session.pending.as_ref().unwrap().0;
        complete(&mut session, old, request("旧"), 0);
        let result = session.decide(request("新"));
        assert_eq!(result.0, None);
        assert_eq!(result.1, "busy");
        assert_eq!(session.pending.as_ref().unwrap().0, new);
        complete(&mut session, new, request("新"), 1);
        assert_eq!(session.decide(request("新")).0, Some(1));
    }
    #[test]
    fn cache_hit_cancels_other_pending_work_and_preserves_cache() {
        let mut session = manual();
        session.decide(request("已完成"));
        let sequence = session.pending.as_ref().unwrap().0;
        complete(&mut session, sequence, request("已完成"), 1);
        assert_eq!(session.decide(request("已完成")).0, Some(1));
        session.decide(request("过时"));
        let active = session.pending.as_ref().unwrap().0;
        assert_eq!(session.decide(request("已完成")).1, "cached");
        assert!(session.pending.is_none());
        assert!(session.shared.state.lock().unwrap().job.is_none());
        assert_ne!(session.shared.latest.load(Ordering::Acquire), active);
        session.cancel();
        session.cancel();
        assert_eq!(session.decide(request("已完成")).0, Some(1));
    }
    #[test]
    fn explicit_cancel_rejects_late_reply() {
        let mut session = manual();
        session.decide(request("旧"));
        let sequence = session.pending.as_ref().unwrap().0;
        session.cancel();
        complete(&mut session, sequence, request("旧"), 0);
        assert!(session.collect().is_none());
        assert!(session.cached.is_none());
        assert_eq!(session.decide(request("旧")).1, "timeout");
    }
    #[test]
    fn missing_model_fails_open_and_closes() {
        let mut session = Session::open("missing-model.safetensors".into(), 50).unwrap();
        let deadline = Instant::now() + Duration::from_secs(2);
        loop {
            let result = session.decide(request("今天看了"));
            if result.1.starts_with("unavailable") {
                assert!(result.0.is_none());
                break;
            }
            assert!(Instant::now() < deadline);
            std::thread::sleep(Duration::from_millis(1));
        }
    }
    fn heavy() -> Request {
        Request {
            context: "今天工作结束以后我想安排一下明天的活动".into(),
            texts: [
                "我明天下午准备去公园散步然后回家吃饭",
                "我们今天上午需要到公司开会讨论项目",
                "他们今天晚上打算去医院检查身体情况",
                "这个周末大家可以去学校参加体育活动",
                "如果明天天气很好就一起去商场购买东西",
                "明天下午去朋友家里一起讨论学习计划",
                "现在我们应该认真准备下一次重要考试",
                "昨天晚上我们一起去饭店参加同学聚会",
                "今天中午需要去银行办理相关业务手续",
            ]
            .map(String::from)
            .into(),
            facts: vec![(true, false); 9],
            evidence: None,
            policy_key: String::new(),
        }
    }
    fn model(name: &str) -> String {
        std::path::PathBuf::from(std::env::var_os("MSIME_MODEL_DIR").expect("set MSIME_MODEL_DIR"))
            .join(name)
            .to_string_lossy()
            .into()
    }
    fn wait_for(shared: &Shared, predicate: impl Fn(&State) -> bool) {
        let deadline = Instant::now() + Duration::from_secs(5);
        while !predicate(&shared.state.lock().unwrap()) {
            assert!(Instant::now() < deadline, "worker did not make progress");
            std::thread::sleep(Duration::from_millis(1));
        }
    }
    #[test]
    #[ignore = "requires MSIME_MODEL_DIR with rerank-v2 8M weights"]
    fn real_8m_first_key_beats_prefill_then_uses_full_context() {
        // Place both requests in the queue before launching the worker. This
        // reproduces a first key during model loading without timing a race.
        let mut session = manual();
        let text = "这是首键到来前刚刚提交的一段较长的文字";
        let fast = request(text).prepare();
        session.warm(Some(text.into()));
        let shared = session.shared.clone();
        {
            let mut state = shared.state.lock().unwrap();
            state.prefetch.foreground(text);
            state.job = Some(Job {
                sequence: 1,
                request: fast.clone(),
                cold_limit: 8,
                deadline: Instant::now() + Duration::from_secs(5),
            });
            shared.latest.store(1, Ordering::Release);
        }
        session.pending = Some((1, fast));
        let path = model("rerank-6x256.safetensors");
        session.worker = Some(std::thread::spawn(move || run(path, &shared)));
        wait_for(&session.shared, |s| s.prefetch.completed == 1);
        assert!(session.collect().is_none());
        assert!(session.cached.as_ref().unwrap().shortened);
        let second = request(text).prepare();
        session.budget = Duration::from_secs(2);
        session.cold_limit = 8;
        let result = session.decide_since(second.clone(), Instant::now(), true);
        assert_eq!(result.1, "scored");
        assert!(!session.cached.as_ref().unwrap().shortened);
        assert_eq!(
            session.decide_since(second, Instant::now(), true).1,
            "cached"
        );
        assert_eq!(session.warm_stats(), (1, 1, 0, 1, 1));
    }
    #[test]
    #[ignore = "requires local 4M weights"]
    fn real_4m_replaces_running_job_and_scores_latest() {
        let mut session = Session::open(model("sentence-model.safetensors"), 0).unwrap();
        session.decide(heavy());
        wait_for(&session.shared, |s| s.started > 0);
        std::thread::sleep(Duration::from_millis(1));
        assert_ne!(session.decide(request("今天看了")).1, "busy");
        wait_for(&session.shared, |s| s.reply.is_some());
        let result = session.decide(request("今天看了"));
        assert_eq!(result.0, Some(1), "{}", result.1);
        assert_eq!(session.shared.state.lock().unwrap().cancelled, 1);
    }
    #[test]
    #[ignore = "requires local 4M weights"]
    fn real_4m_explicit_cancel_then_reuse() {
        let mut session = Session::open(model("sentence-model.safetensors"), 0).unwrap();
        session.decide(heavy());
        wait_for(&session.shared, |s| s.started > 0);
        std::thread::sleep(Duration::from_millis(1));
        session.cancel();
        wait_for(&session.shared, |s| s.cancelled == 1);
        assert!(session.shared.state.lock().unwrap().reply.is_none());
        session.decide(request("今天看了"));
        wait_for(&session.shared, |s| s.reply.is_some());
        assert_eq!(session.decide(request("今天看了")).0, Some(1));
    }
    #[test]
    #[ignore = "requires local 4M weights"]
    fn real_4m_close_interrupts_running_job_and_joins_worker() {
        let mut session = Session::open(model("sentence-model.safetensors"), 0).unwrap();
        session.decide(heavy());
        wait_for(&session.shared, |s| s.started > 0);
        std::thread::sleep(Duration::from_millis(1));
        let shared = session.shared.clone();
        drop(session);
        let state = shared.state.lock().unwrap();
        assert!(state.stop);
        assert_eq!(state.cancelled, 1);
        assert!(state.reply.is_none());
        assert!(state.job.is_none());
    }

    #[test]
    fn wake_and_fallback_handle_an_already_published_reply() {
        for signal in [timer::ReplySignal::new(), timer::ReplySignal::default()] {
            let state = Mutex::new(true);
            signal.notify();
            let deadline = Instant::now() + Duration::from_secs(1);
            signal.wait(&state, deadline, |ready| !*ready);
            assert!(Instant::now() < deadline);
        }
    }

    #[test]
    fn no_reply_expires_and_wakeup_can_be_reused() {
        let mut session = manual();
        session.shared = Arc::new(Shared {
            reply_ready: timer::ReplySignal::new(),
            ..Default::default()
        });
        session.budget = Duration::from_millis(8);
        let start = Instant::now();
        assert_eq!(session.decide(request("超时")).1, "timeout");
        assert!(start.elapsed() >= session.budget);
        session.cancel();
        let shared = session.shared.clone();
        let worker = std::thread::spawn(move || {
            let mut state = shared.state.lock().unwrap();
            while state.job.is_none() {
                state = shared.ready.wait(state).unwrap();
            }
            let job = state.job.take().unwrap();
            state.reply = Some((
                job.sequence,
                Reply {
                    request: job.request,
                    shortened: false,
                    best: Some(1),
                    margin: 0.0,
                    finished: Instant::now(),
                    milliseconds: 0.0,
                },
            ));
            shared.reply_ready.notify();
        });
        session.budget = Duration::from_secs(1);
        let start = Instant::now();
        assert_eq!(session.decide(request("新请求")).1, "scored");
        assert!(start.elapsed() < session.budget);
        worker.join().unwrap();
    }

    #[test]
    #[ignore = "requires MSIME_MODEL_DIR with rerank-v2 8M weights"]
    fn real_8m_concurrent_loads_share_weights_and_session_scores() {
        let path = model("rerank-6x256.safetensors");
        let barrier = Arc::new(std::sync::Barrier::new(2));
        let loaders = [0, 1].map(|_| {
            let path = path.clone();
            let barrier = barrier.clone();
            std::thread::spawn(move || {
                barrier.wait();
                load_model(&path).unwrap()
            })
        });
        let [first, second] = loaders.map(|t| t.join().unwrap());
        assert!(Arc::ptr_eq(&first, &second));
        let mut session = Session::open(path, 8).unwrap();
        let mut result = session.decide(request("今天看了"));
        if result.1 == "timeout" {
            wait_for(&session.shared, |s| s.reply.is_some());
            result = session.decide(request("今天看了"));
        }
        assert_eq!(result.0, Some(1), "{}", result.1);
        assert_eq!(session.decide(request("今天看了")).1, "cached");
    }
}
