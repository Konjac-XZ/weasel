use super::*;
use crate::{pacing::Pace, scoring::Plan, timer::ReplySignal, warm::Prefetch};
use std::sync::{
    atomic::{AtomicU64, Ordering},
    MutexGuard,
};
use std::time::Duration;
const REGISTRY: i32 = -1001000;
type Apply = unsafe extern "C" fn(usize, *mut c_void) -> i32;
type Dispose = unsafe extern "C" fn(*mut c_void);
type Current = unsafe extern "C" fn() -> usize;
type Capture = unsafe extern "C" fn(usize) -> u64;
type Post = unsafe extern "C" fn(usize, u64, Apply, Dispose, *mut c_void) -> i32;
#[derive(Clone, Copy)]
struct Bridge {
    current: Current,
    capture: Capture,
    post: Post,
}
#[repr(C)]
struct RawBridge {
    size: i32,
    current: Option<Current>,
    capture: Option<Capture>,
    post: Option<Post>,
}
#[repr(C)]
struct Module {
    size: i32,
    name: *const c_char,
    initialize: *const c_void,
    finalize: *const c_void,
    get_api: Option<unsafe extern "C" fn() -> *const RawBridge>,
}
// Rime structures advertise bytes after the initial i32. Read only that
// field until the whole prefix is known to be present in this host.
unsafe fn has_fields<T>(p: *const T) -> bool {
    !p.is_null() && p.cast::<i32>().read() >= (std::mem::size_of::<T>() - 4) as i32
}
unsafe fn checked_bridge(p: *const RawBridge) -> Option<Bridge> {
    if !has_fields(p) {
        return None;
    }
    Some(Bridge {
        current: (*p).current?,
        capture: (*p).capture?,
        post: (*p).post?,
    })
}
unsafe fn discover() -> Option<Bridge> {
    let module = GetModuleHandleA(c"rime.dll".as_ptr());
    if module.is_null() {
        return None;
    }
    let symbol = GetProcAddress(module, c"rime_get_api".as_ptr());
    if symbol.is_null() {
        return None;
    }
    let get: unsafe extern "C" fn() -> *const c_void = std::mem::transmute(symbol);
    // The published RimeApi C ABI has 49 function slots before find_module.
    #[repr(C)]
    struct Prefix {
        size: i32,
        preceding: [usize; 49],
        find_module: Option<unsafe extern "C" fn(*const c_char) -> *const Module>,
    }
    let rime = get().cast::<Prefix>();
    if !has_fields(rime) {
        return None;
    }
    let found = ((*rime).find_module?)(c"weasel_async".as_ptr());
    if !has_fields(found) {
        return None;
    }
    checked_bridge(((*found).get_api?)())
}
struct Job {
    request: Plan,
    sequence: u64,
    session: usize,
    ticket: u64,
}
#[derive(Clone, Copy, Default)]
struct Stats {
    submitted: u64,
    coalesced: u64,
    cancelled: u64,
    completed: u64,
    cache_hits: u64,
    context_hits: u64,
    extended_context_nodes: u64,
    reused_nodes: u64,
    computed_nodes: u64,
    history_hits: u64,
    skipped_normalizers: u64,
    deferred: u64,
    saved_runs: u64,
    started: u64,
}
impl Stats {
    fn add_work(&mut self, old: chinese_ime_lm::ReuseStats, new: chinese_ime_lm::ReuseStats) {
        self.context_hits += new.context_hits - old.context_hits;
        self.history_hits += new.history_hits - old.history_hits;
        self.skipped_normalizers += new.skipped_normalizers - old.skipped_normalizers;
        self.extended_context_nodes += new.extended_context_nodes - old.extended_context_nodes;
        self.reused_nodes += new.reused_nodes - old.reused_nodes;
        self.computed_nodes += new.computed_nodes - old.computed_nodes;
    }
}

struct Answer {
    job: Arc<Job>,
    best: Option<usize>,
    milliseconds: f64,
}

#[derive(Default)]
struct Pending {
    stop: bool,
    prefetch: Prefetch,
    pace: Pace,
    not_before: Option<Instant>,
    latest: u64,
    // A single allocation follows the request from queue to host disposal.
    job: Option<Arc<Job>>,
    submitted: Option<Arc<Job>>,
    cached: Option<Answer>,
    stats: Stats,
    error: Option<String>,
    #[cfg(test)]
    started: u64,
    #[cfg(test)]
    interrupted: u64,
}

impl Pending {
    fn retire(&mut self, sequence: u64) {
        // A rejected post or a host-discarded ticket never reaches apply().
        // Never clear the replacement request on a late disposal.
        if self.latest == sequence && self.submitted.take().is_some() {
            if self.job.take().is_some() && self.not_before.is_some() {
                self.stats.saved_runs += 1;
            }
            self.not_before = None;
            self.stats.cancelled += 1;
        }
    }

    fn invalidate(&mut self, generation: &AtomicU64) {
        self.retire(self.latest);
        self.latest += 1;
        generation.store(self.latest, Ordering::Release);
    }

    #[cfg(test)]
    fn submit(
        &mut self,
        request: Request,
        session: usize,
        ticket: u64,
        generation: &AtomicU64,
    ) -> bool {
        self.enqueue(request.prepare(), session, ticket, generation)
    }
    fn enqueue(
        &mut self,
        request: Plan,
        session: usize,
        ticket: u64,
        generation: &AtomicU64,
    ) -> bool {
        if self
            .submitted
            .as_ref()
            .is_some_and(|j| j.session == session && j.ticket == ticket && j.request == request)
        {
            self.stats.coalesced += 1;
            return false;
        }
        self.invalidate(generation);
        self.prefetch.foreground(&request.raw.context);
        self.not_before = None;
        let job = Arc::new(Job {
            request,
            session,
            ticket,
            sequence: self.latest,
        });
        self.submitted = Some(job.clone());
        self.job = Some(job);
        self.stats.submitted += 1;
        true
    }

    fn accept(&mut self, answer: Answer) -> bool {
        if self.stop || self.latest != answer.job.sequence || self.submitted.is_none() {
            return false;
        }
        self.submitted = None;
        self.cached = Some(answer);
        self.stats.completed += 1;
        true
    }
}
// The hot cancellation check reads an atomic, never the engine or a contended mutex.
type Shared = (Mutex<Pending>, ReplySignal, AtomicU64);

fn new_shared() -> Arc<Shared> {
    Arc::new((
        Mutex::new(Pending::default()),
        ReplySignal::new(),
        AtomicU64::new(0),
    ))
}

fn wait_for_work<'a>(
    shared: &'a Shared,
    mut state: MutexGuard<'a, Pending>,
) -> MutexGuard<'a, Pending> {
    loop {
        if state.stop || state.prefetch.pending() {
            return state;
        }
        if state.job.is_none() {
            state = shared.1.wait_idle(state);
            continue;
        }
        let Some(deadline) = state.not_before.filter(|t| *t > Instant::now()) else {
            return state;
        };
        let sequence = state.latest;
        drop(state);
        // Auto-reset events retain notifications during the unlock/wait gap.
        // The condition-variable fallback checks the same gate under lock.
        shared.1.wait(&shared.0, deadline, |s| {
            !s.stop
                && !s.prefetch.pending()
                && s.latest == sequence
                && s.job.is_some()
                && s.not_before == Some(deadline)
        });
        state = shared.0.lock().unwrap();
    }
}
// Only serialized engine callbacks access this registry. No worker receives a
// Lua pointer/ref, Context, Engine, Translation, Menu, or candidate pointer.
#[derive(Clone, Copy)]
struct CallbackRef {
    main: usize,
    reference: i32,
}
static CALLBACKS: OnceLock<Mutex<HashMap<u64, CallbackRef>>> = OnceLock::new();
static NEXT: AtomicU64 = AtomicU64::new(1);
fn callbacks() -> &'static Mutex<HashMap<u64, CallbackRef>> {
    CALLBACKS.get_or_init(Default::default)
}
struct Handle {
    id: u64,
    shared: Arc<Shared>,
    worker: Option<std::thread::JoinHandle<()>>,
    bridge: Bridge,
}
impl Drop for Handle {
    fn drop(&mut self) {
        // Remove the callback before joining: even accepted queued results can
        // only dispose, never enter a closing Lua state.
        let callback = callbacks().lock().unwrap().remove(&self.id);
        if let Some(callback) = callback {
            unsafe {
                (api().luaL_unref)(callback.main as *mut State, REGISTRY, callback.reference);
            }
        }
        {
            let mut state = self.shared.0.lock().unwrap_or_else(|e| e.into_inner());
            state.stop = true;
            state.prefetch.clear();
            let sequence = state.latest;
            state.retire(sequence);
            self.shared.2.store(u64::MAX, Ordering::Release);
        }
        self.shared.1.notify();
        if let Some(worker) = self.worker.take() {
            let _ = worker.join();
        }
    }
}
struct Completion {
    id: u64,
    sequence: u64,
    session: usize,
    state: Weak<Shared>,
    answer: Option<Answer>,
}
unsafe extern "C" fn dispose(payload: *mut c_void) {
    if !payload.is_null() {
        let completion = Box::from_raw(payload.cast::<Completion>());
        if let Some(shared) = completion.state.upgrade() {
            let mut state = shared.0.lock().unwrap_or_else(|e| e.into_inner());
            state.retire(completion.sequence);
        }
    }
}
unsafe extern "C" fn apply(session: usize, payload: *mut c_void) -> i32 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let Some(completion) = payload.cast::<Completion>().as_mut() else {
            return 0;
        };
        if completion.session != session {
            return 0;
        }
        let Some(shared) = completion.state.upgrade() else {
            return 0;
        };
        let callback = callbacks().lock().unwrap().get(&completion.id).copied();
        let Some(callback) = callback else {
            return 0;
        };
        let (winner, milliseconds) = {
            let mut state = shared.0.lock().unwrap();
            let Some(answer) = completion.answer.take() else {
                return 0;
            };
            let review = (answer.best.unwrap_or(0) + 1, answer.milliseconds);
            if !state.accept(answer) {
                return 0;
            }
            review
        };
        let l = callback.main as *mut State;
        let top = (api().lua_gettop)(l);
        (api().lua_rawgeti)(l, REGISTRY, callback.reference as i64);
        // Notify Lua after committing the cache. The dual filter can leave
        // the menu untouched when the first pass already picked this index.
        (api().lua_pushinteger)(l, winner as i64);
        (api().lua_pushnumber)(l, milliseconds);
        let rc = (api().lua_pcallk)(l, 2, 1, 0, 0, std::ptr::null());
        let changed = rc == 0 && (api().lua_toboolean)(l, -1) != 0;
        (api().lua_settop)(l, top);
        i32::from(changed)
    }))
    .unwrap_or(0)
}
fn run(id: u64, path: String, shared: Arc<Shared>, bridge: Bridge) {
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let model = load_model(&path)?;
        let mut reranker = Reranker::new(model.clone());
        loop {
            let job = {
                let mut state = wait_for_work(&shared, shared.0.lock().unwrap());
                if state.stop {
                    return Ok::<(), String>(());
                }
                if std::mem::take(&mut state.prefetch.reset) {
                    drop(state);
                    reranker = Reranker::new(model.clone());
                    continue;
                }
                if let Some(warm) = state.prefetch.take() {
                    drop(state);
                    let before = reranker.stats();
                    let result = reranker.prefill_cancellable(&warm.text, &|| warm.cancelled());
                    let mut state = shared.0.lock().unwrap();
                    state.stats.add_work(before, reranker.stats());
                    state.prefetch.finish(result.is_ok());
                    continue;
                }
                state.not_before = None;
                state.stats.started += 1;
                let job = state.job.take().unwrap();
                #[cfg(test)]
                {
                    state.started = job.sequence;
                }
                job
            };
            let start = Instant::now();
            let before = reranker.stats();
            let best = crate::scoring::decide(&mut reranker, &job.request, &|| {
                shared.2.load(Ordering::Acquire) != job.sequence
            });
            let milliseconds = start.elapsed().as_secs_f64() * 1000.0;
            let best = {
                let mut state = shared.0.lock().unwrap();
                #[cfg(test)]
                if best.is_err() {
                    state.interrupted += 1;
                }
                state.stats.add_work(before, reranker.stats());
                if state.stop {
                    return Ok(());
                }
                if state.latest != job.sequence {
                    continue;
                }
                let Ok((best, _)) = best else {
                    state.retire(job.sequence);
                    continue;
                };
                best
            };
            let completion = Box::new(Completion {
                id,
                sequence: job.sequence,
                session: job.session,
                state: Arc::downgrade(&shared),
                answer: Some(Answer {
                    job: job.clone(),
                    best,
                    milliseconds,
                }),
            });
            let raw = Box::into_raw(completion).cast();
            // post() is the ONLY host operation invoked from the worker.
            if unsafe { (bridge.post)(job.session, job.ticket, apply, dispose, raw) } == 0 {
                unsafe {
                    dispose(raw);
                }
            }
        }
    }));
    let error = match result {
        Ok(Ok(())) => None,
        Ok(Err(e)) => Some(e),
        Err(_) => Some("async model worker panicked".into()),
    };
    if let Some(error) = error {
        let mut state = shared.0.lock().unwrap_or_else(|e| e.into_inner());
        state.invalidate(&shared.2);
        state.error = Some(error);
    }
}
unsafe fn handle(l: *mut State) -> Option<&'static mut Option<Handle>> {
    (api().luaL_testudata)(l, 1, ASYNC_META.as_ptr())
        .cast::<Option<Handle>>()
        .as_mut()
}
pub(super) unsafe extern "C" fn close(l: *mut State) -> i32 {
    if let Some(handle) = handle(l) {
        handle.take();
    }
    0
}
pub(super) unsafe extern "C" fn cancel(l: *mut State) -> i32 {
    let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        if let Some(handle) = handle(l).and_then(Option::as_mut) {
            let mut state = handle.shared.0.lock().unwrap();
            state.invalidate(&handle.shared.2);
            handle.shared.1.notify();
        }
    }));
    0
}
pub(super) unsafe extern "C" fn stats(l: *mut State) -> i32 {
    let Some(handle) = handle(l).and_then(Option::as_mut) else {
        return failure(l, "closed async session");
    };
    let (s, warm) = {
        let state = handle.shared.0.lock().unwrap_or_else(|e| e.into_inner());
        let p = &state.prefetch;
        (
            state.stats,
            (p.started, p.completed, p.interrupted, p.joined),
        )
    };
    let a = api();
    (a.lua_createtable)(l, 0, 18);
    for (field, value) in [
        (c"submitted", s.submitted),
        (c"coalesced", s.coalesced),
        (c"cancelled", s.cancelled),
        (c"completed", s.completed),
        (c"cache_hits", s.cache_hits),
        (c"context_hits", s.context_hits),
        (c"extended_context_nodes", s.extended_context_nodes),
        (c"reused_nodes", s.reused_nodes),
        (c"computed_nodes", s.computed_nodes),
        (c"history_hits", s.history_hits),
        (c"skipped_normalizers", s.skipped_normalizers),
        (c"deferred", s.deferred),
        (c"saved_runs", s.saved_runs),
        (c"started", s.started),
        (c"prefill_started", warm.0),
        (c"prefill_completed", warm.1),
        (c"prefill_interrupted", warm.2),
        (c"prefill_joined", warm.3),
    ] {
        (a.lua_pushinteger)(l, value as i64);
        (a.lua_setfield)(l, -2, field.as_ptr());
    }
    1
}
pub(super) unsafe extern "C" fn open(l: *mut State) -> i32 {
    let outcome = std::panic::catch_unwind(std::panic::AssertUnwindSafe(
        || -> Result<Handle, String> {
            let bridge = discover().ok_or("weasel_async unavailable")?;
            let path = string(l, 1)?;
            if (api().lua_type)(l, 2) != 6 {
                return Err("completion callback required".into());
            }
            (api().lua_rawgeti)(l, REGISTRY, 1);
            let main = (api().lua_tothread)(l, -1);
            (api().lua_settop)(l, -2);
            if main.is_null() {
                return Err("main Lua state unavailable".into());
            }
            let id = NEXT.fetch_add(1, Ordering::Relaxed);
            let shared = new_shared();
            let state = shared.clone();
            let worker = std::thread::Builder::new()
                .name(crate::worker_name("rime-msime-async", &path))
                .spawn(move || run(id, path, state, bridge))
                .map_err(|e| e.to_string())?;
            (api().lua_pushvalue)(l, 2);
            let reference = (api().luaL_ref)(l, REGISTRY);
            callbacks().lock().unwrap().insert(
                id,
                CallbackRef {
                    main: main as usize,
                    reference,
                },
            );
            Ok(Handle {
                id,
                shared,
                worker: Some(worker),
                bridge,
            })
        },
    ));
    match outcome {
        Ok(Ok(handle)) => {
            let p = (api().lua_newuserdatauv)(l, std::mem::size_of::<Option<Handle>>(), 0)
                .cast::<Option<Handle>>();
            p.write(Some(handle));
            (api().luaL_newmetatable)(l, ASYNC_META.as_ptr());
            (api().lua_pushcclosure)(l, close, 0);
            (api().lua_setfield)(l, -2, c"__gc".as_ptr());
            (api().lua_setmetatable)(l, -2);
            1
        }
        Ok(Err(e)) => failure(l, &e),
        Err(_) => failure(l, "async open panic"),
    }
}
pub(super) unsafe fn warm(l: *mut State, text: Option<Arc<str>>) {
    if let Some(h) = handle(l).and_then(Option::as_mut) {
        let mut state = h.shared.0.lock().unwrap();
        state.invalidate(&h.shared.2);
        state.cached = None;
        state.pace.clear();
        if let Some(text) = text {
            state.prefetch.schedule(text)
        } else {
            state.prefetch.clear()
        }
        h.shared.1.notify();
    }
}

pub(super) struct Dispatch {
    pub index: Option<usize>,
    pub status: String,
    pub ms: f64,
    gate: Option<(u64, Instant)>,
}
impl Dispatch {
    fn status(status: impl Into<String>) -> Self {
        Self {
            index: None,
            status: status.into(),
            ms: 0.0,
            gate: None,
        }
    }
}

pub(super) unsafe fn queue(
    l: *mut State,
    request: Plan,
    pacing: Option<(&str, Instant, Duration)>,
) -> Result<Dispatch, String> {
    let handle = handle(l)
        .and_then(Option::as_mut)
        .ok_or("closed async session")?;
    let mut state = handle.shared.0.lock().unwrap();
    if let Some(error) = &state.error {
        return Ok(Dispatch::status(format!("unavailable: {error}")));
    }
    if let Some(reply) = &state.cached {
        if reply.job.request == request {
            let result = Dispatch {
                index: reply.best,
                status: "async-cached".into(),
                ms: reply.milliseconds,
                gate: None,
            };
            state.stats.cache_hits += 1;
            if state.submitted.is_some() {
                state.invalidate(&handle.shared.2);
                handle.shared.1.notify();
            }
            return Ok(result);
        }
    }
    drop(state);
    let session = (handle.bridge.current)();
    let ticket = if session != 0 {
        (handle.bridge.capture)(session)
    } else {
        0
    };
    let mut state = handle.shared.0.lock().unwrap();
    if let Some(error) = &state.error {
        return Ok(Dispatch::status(format!("unavailable: {error}")));
    }
    if ticket == 0 {
        state.invalidate(&handle.shared.2);
        handle.shared.1.notify();
        return Ok(Dispatch::status(if session == 0 {
            "no-active-session"
        } else {
            "no-ticket"
        }));
    }
    let mut result = Dispatch::status("async-pending");
    if state.enqueue(request.clone(), session, ticket, &handle.shared.2) {
        if let Some((code, entered, budget)) = pacing {
            if state.pace.rapid(entered, code, &request.raw.context) {
                // The synchronous pass can shorten or extend this bounded grace period.
                state.not_before = Some(entered + budget.min(Duration::from_millis(10)));
                result.gate = Some((state.latest, entered));
            }
        }
        handle.shared.1.notify();
    }
    Ok(result)
}

pub(super) unsafe fn release_gate(
    l: *mut State,
    dispatch: &Dispatch,
    quick: &session::QuickResult,
    short: bool,
) -> u64 {
    let Some((seq, entered)) = dispatch.gate else {
        return 0;
    };
    let Some(h) = handle(l).and_then(Option::as_mut) else {
        return 0;
    };
    let mut state = h.shared.0.lock().unwrap();
    if state.latest != seq || state.job.is_none() {
        return 0;
    }
    let delay = state.pace.review_delay(quick, short);
    let deadline = entered + delay;
    state.not_before = (deadline > Instant::now()).then_some(deadline);
    if state.not_before.is_some() {
        state.stats.deferred += 1;
    }
    h.shared.1.notify();
    delay.as_millis() as u64
}

pub(super) unsafe extern "C" fn best(l: *mut State) -> i32 {
    let outcome = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        queue(l, read_request(l)?, None)
    }));
    match outcome {
        Ok(Ok(d)) => {
            push_result(l, d.index, &d.status, d.ms);
            3
        }
        Ok(Err(e)) => failure(l, &e),
        Err(_) => failure(l, "async inference panic"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::Duration;
    static POSTED: AtomicU64 = AtomicU64::new(0);
    #[test]
    fn absent_short_or_incomplete_bridges_are_optional() {
        let short: i32 = 0;
        let mut raw = RawBridge {
            size: (std::mem::size_of::<RawBridge>() - 4) as i32,
            current: Some(current),
            capture: Some(capture),
            post: None,
        };
        unsafe {
            assert!(checked_bridge(std::ptr::null()).is_none());
            assert!(checked_bridge(std::ptr::addr_of!(short).cast()).is_none());
            assert!(checked_bridge(&raw).is_none());
            raw.post = Some(post);
            assert!(checked_bridge(&raw).is_some());
            raw.current = None;
            assert!(checked_bridge(&raw).is_none());
        }
    }
    unsafe extern "C" fn current() -> usize {
        1
    }
    unsafe extern "C" fn capture(_: usize) -> u64 {
        1
    }
    unsafe extern "C" fn post(
        _: usize,
        _: u64,
        _: Apply,
        dispose: Dispose,
        payload: *mut c_void,
    ) -> i32 {
        POSTED.store((*payload.cast::<Completion>()).sequence, Ordering::Release);
        dispose(payload);
        1
    }
    fn sample() -> Request {
        Request {
            context: "我明天想去".into(),
            texts: vec!["背景".into(), "北京".into()],
            facts: vec![(true, false); 2],
            evidence: None,
            policy_key: String::new(),
        }
    }

    #[test]
    fn gate_survives_a_stale_notification_and_expires_without_another_key() {
        for signal in [ReplySignal::new(), ReplySignal::default()] {
            let shared = (Mutex::new(Pending::default()), signal, AtomicU64::new(0));
            let mut state = shared.0.lock().unwrap();
            state.submit(sample(), 1, 1, &shared.2);
            let deadline = Instant::now() + Duration::from_millis(5);
            state.not_before = Some(deadline);
            shared.1.notify();
            let state = wait_for_work(&shared, state);
            assert!(Instant::now() >= deadline);
            assert_eq!(state.job.as_ref().unwrap().ticket, 1);
        }
    }

    #[test]
    fn gate_is_interrupted_by_review_release_new_ticket_prefill_and_shutdown() {
        use std::sync::mpsc;
        for action in ["release", "replace", "prefill", "shutdown"] {
            for signal in [ReplySignal::new(), ReplySignal::default()] {
                let shared = Arc::new((Mutex::new(Pending::default()), signal, AtomicU64::new(0)));
                let owner = shared.clone();
                let (started, ready) = mpsc::sync_channel(0);
                let (done, result) = mpsc::channel();
                let worker = std::thread::spawn(move || {
                    let mut state = owner.0.lock().unwrap();
                    state.submit(sample(), 1, 1, &owner.2);
                    state.not_before = Some(Instant::now() + Duration::from_secs(10));
                    // The publisher cannot acquire the mutex until the worker
                    // has captured its first deadline and unlocked to wait.
                    started.send(()).unwrap();
                    let state = wait_for_work(&owner, state);
                    done.send((
                        state.job.as_ref().map(|j| j.ticket),
                        state.prefetch.pending(),
                        state.stop,
                    ))
                    .unwrap();
                });
                ready.recv().unwrap();
                let mut state = shared.0.lock().unwrap();
                let expected = match action {
                    "release" => {
                        state.not_before = None;
                        (Some(1), false, false)
                    }
                    "replace" => {
                        state.submit(sample(), 1, 2, &shared.2);
                        (Some(2), false, false)
                    }
                    "prefill" => {
                        state.invalidate(&shared.2);
                        state.prefetch.schedule("新上文".into());
                        (None, true, false)
                    }
                    "shutdown" => {
                        state.stop = true;
                        state.invalidate(&shared.2);
                        (None, false, true)
                    }
                    _ => unreachable!(),
                };
                shared.1.notify();
                drop(state);
                assert_eq!(
                    result.recv_timeout(Duration::from_secs(2)).unwrap(),
                    expected
                );
                worker.join().unwrap();
            }
        }
    }

    #[test]
    fn coalesce_running_request_but_replace_on_ticket_session_or_policy_change() {
        let generation = AtomicU64::new(0);
        let mut pending = Pending::default();
        assert!(pending.submit(sample(), 1, 1, &generation));
        let started = pending.job.take().unwrap();
        assert!(!pending.submit(sample(), 1, 1, &generation));
        assert!(pending.job.is_none());
        assert!(pending.submit(sample(), 1, 2, &generation));
        assert!(pending.submit(sample(), 2, 2, &generation));
        let mut changed = sample();
        changed.policy_key = "new history".into();
        assert!(pending.submit(changed, 2, 2, &generation));
        assert!(!pending.accept(Answer {
            job: started,
            best: Some(1),
            milliseconds: 0.
        }));
        assert_eq!(pending.job.as_ref().unwrap().sequence, 4);
        assert_eq!(pending.stats.coalesced, 1);
        assert_eq!(pending.stats.cancelled, 3);
    }

    #[test]
    fn discarded_post_can_retry_and_old_disposal_cannot_clear_newer_work() {
        let shared = new_shared();
        let payload = |seq| {
            Box::into_raw(Box::new(Completion {
                id: 0,
                sequence: seq,
                session: 1,
                state: Arc::downgrade(&shared),
                answer: None,
            }))
            .cast()
        };
        shared.0.lock().unwrap().submit(sample(), 1, 1, &shared.2);
        unsafe {
            dispose(payload(1));
        }
        assert!(shared.0.lock().unwrap().submit(sample(), 1, 1, &shared.2));
        shared.0.lock().unwrap().submit(sample(), 1, 2, &shared.2);
        unsafe {
            dispose(payload(2));
        }
        let mut pending = shared.0.lock().unwrap();
        assert!(!pending.submit(sample(), 1, 2, &shared.2));
        let job = pending.job.take().unwrap();
        assert!(pending.accept(Answer {
            job,
            best: Some(1),
            milliseconds: 0.
        }));
        assert_eq!(pending.stats.completed, 1);
        assert_eq!(pending.stats.cancelled, 2);
    }

    #[test]
    fn close_invalidates_accepted_results_and_joins_worker() {
        let shared = new_shared();
        let owner = shared.clone();
        let worker = std::thread::spawn(move || {
            let mut state = owner.0.lock().unwrap();
            while !state.stop {
                state = owner.1.wait_idle(state);
            }
        });
        let handle = Handle {
            id: 0,
            shared: shared.clone(),
            worker: Some(worker),
            bridge: Bridge {
                current,
                capture,
                post,
            },
        };
        shared.0.lock().unwrap().submit(sample(), 1, 1, &shared.2);
        let job = shared.0.lock().unwrap().job.take().unwrap();
        drop(handle);
        let mut state = shared.0.lock().unwrap();
        assert!(state.stop && state.submitted.is_none());
        assert!(!state.accept(Answer {
            job,
            best: None,
            milliseconds: 0.
        }));
    }

    #[test]
    fn worker_load_error_releases_inflight_job() {
        let shared = new_shared();
        shared.0.lock().unwrap().submit(sample(), 1, 1, &shared.2);
        run(
            0,
            String::new(),
            shared.clone(),
            Bridge {
                current,
                capture,
                post,
            },
        );
        let pending = shared.0.lock().unwrap();
        assert!(pending.error.is_some());
        assert!(pending.job.is_none() && pending.submitted.is_none());
    }
    #[test]
    #[ignore = "requires the local 25M weights"]
    fn real_worker_abandons_running_job_and_posts_only_latest() {
        let path =
            PathBuf::from(std::env::var_os("MSIME_TEST_MODEL").expect("set MSIME_TEST_MODEL"));
        let old = Request {
            context: "今天工作结束以后我想安排一下明天的活动".into(),
            texts: [
                "我明天下午准备去公园散步然后回家吃饭",
                "我们今天上午需要到公司开会讨论项目",
                "他们今天晚上打算去医院检查身体情况",
                "这个周末大家可以去学校参加体育活动",
                "如果明天天气很好就一起去商场购买东西",
            ]
            .map(String::from)
            .into(),
            facts: vec![(true, false); 5],
            evidence: None,
            policy_key: String::new(),
        };
        let shared = new_shared();
        shared.0.lock().unwrap().submit(old, 1, 1, &shared.2);
        let state = shared.clone();
        let worker = std::thread::spawn(move || {
            run(
                0,
                path.to_string_lossy().into(),
                state,
                Bridge {
                    current,
                    capture,
                    post,
                },
            )
        });
        let deadline = Instant::now() + Duration::from_secs(10);
        while shared.0.lock().unwrap().started != 1 {
            assert!(Instant::now() < deadline, "worker did not start");
            std::thread::sleep(Duration::from_millis(1));
        }
        std::thread::sleep(Duration::from_millis(2));
        {
            let mut state = shared.0.lock().unwrap();
            state.submit(sample(), 1, 2, &shared.2);
        }
        shared.1.notify();
        while POSTED.load(Ordering::Acquire) != 2 && Instant::now() < deadline {
            std::thread::sleep(Duration::from_millis(1));
        }
        let cancelled = shared.0.lock().unwrap().interrupted;
        {
            shared.0.lock().unwrap().stop = true;
            shared.2.store(u64::MAX, Ordering::Release);
        }
        shared.1.notify();
        worker.join().unwrap();
        assert_eq!(POSTED.load(Ordering::Acquire), 2);
        assert_eq!(
            cancelled, 1,
            "old job finished instead of being interrupted"
        );
    }
}
