//! A bounded worker around the vendored reranker and a Lua 5.4 module.
use chinese_ime_lm::{CandidateFacts, Reranker, SentenceModel};
mod pacing;
mod personal;
mod scoring;
mod session;
mod timer;
mod warm;
use session::Session;
use std::{
    collections::HashMap,
    path::PathBuf,
    sync::{Arc, Mutex, OnceLock, Weak},
    time::Instant,
};

#[derive(Clone, Debug, PartialEq, Eq)]
struct Request {
    context: String,
    texts: Vec<String>,
    facts: Vec<(bool, bool)>,
    evidence: Option<Vec<u64>>,
    policy_key: String,
}
struct Reply {
    request: scoring::Plan,
    shortened: bool,
    margin: f64,
    finished: Instant,
    best: Option<usize>,
    milliseconds: f64,
}
type ModelSlot = Arc<Mutex<Weak<SentenceModel>>>;
type Models = Mutex<HashMap<PathBuf, ModelSlot>>;
static MODELS: OnceLock<Models> = OnceLock::new();
// Keep diagnostics independent of the user's directory and input history.
fn worker_name(role: &str, path: &str) -> String {
    match std::path::Path::new(path)
        .file_name()
        .and_then(|name| name.to_str())
    {
        Some("rerank-6x256.safetensors") => format!("{role}-8M-v3"),
        Some("rerank-8x448.safetensors") => format!("{role}-25M-v3"),
        _ => role.to_owned(),
    }
}

fn load_model(path: &str) -> Result<Arc<SentenceModel>, String> {
    let path = std::fs::canonicalize(path).map_err(|e| e.to_string())?;
    // Serialize loads of the same weights across Rime sessions, but never make
    // the fast model wait for the desktop model's file I/O and decoding.
    let slot = MODELS
        .get_or_init(Default::default)
        .lock()
        .map_err(|e| e.to_string())?
        .entry(path.clone())
        .or_default()
        .clone();
    let mut loaded = slot.lock().map_err(|e| e.to_string())?;
    if let Some(model) = loaded.upgrade() {
        return Ok(model);
    }
    let bytes = std::fs::read(&path).map_err(|e| e.to_string())?;
    let model = Arc::new(SentenceModel::load(&bytes).map_err(|e| e.to_string())?);
    *loaded = Arc::downgrade(&model);
    Ok(model)
}
// Resolve the host Lua API at runtime. Loading a second Lua runtime would corrupt
// Rime's lua_State. Current Weasel exports Lua 5.4 from rime.dll.
#[cfg(windows)]
#[allow(non_snake_case)]
mod lua {
    use super::*;
    use std::ffi::{c_char, c_int, c_void};
    // Each loaded DLL owns its Rust userdata. Never share finalizers with
    // older adapters that may remain pinned until WeaselServer exits.
    const SESSION_META: &std::ffi::CStr = c"msime.rerank3.session.v2";
    const ASYNC_META: &std::ffi::CStr = c"msime.rerank3.async";
    const PERSONAL_META: &std::ffi::CStr = c"msime.rerank3.personal.v1";
    type State = c_void;
    type Callback = unsafe extern "C" fn(*mut State) -> c_int;
    #[link(name = "kernel32")]
    extern "system" {
        fn GetModuleHandleA(name: *const c_char) -> *mut c_void;
        fn GetModuleHandleExA(flags: u32, address: *const c_char, module: *mut *mut c_void) -> i32;
        fn GetProcAddress(module: *mut c_void, name: *const c_char) -> *mut c_void;
    }
    macro_rules! api {
        ($($name:ident: $ty:ty),+ $(,)?) => {
            struct Api { $($name: $ty),+ }
            impl Api { unsafe fn load() -> Option<Self> {
                let module = GetModuleHandleA(c"rime.dll".as_ptr());
                if module.is_null() { return None; }
                $(let p = GetProcAddress(module, concat!(stringify!($name), "\0").as_ptr().cast());
                  if p.is_null() { return None; }
                  let $name: $ty = std::mem::transmute(p);)+
                Some(Self { $($name),+ })
            }}
        }
    }
    api! {
        lua_version: unsafe extern "C" fn(*mut State) -> f64,
        lua_gettop: unsafe extern "C" fn(*mut State) -> c_int,
        lua_pushvalue: unsafe extern "C" fn(*mut State, c_int),
        lua_tothread: unsafe extern "C" fn(*mut State, c_int) -> *mut State,
        luaL_ref: unsafe extern "C" fn(*mut State, c_int) -> c_int,
        luaL_unref: unsafe extern "C" fn(*mut State, c_int, c_int),
        lua_pcallk: unsafe extern "C" fn(*mut State, c_int, c_int, c_int, isize, *const c_void) -> c_int,
        lua_tolstring: unsafe extern "C" fn(*mut State, c_int, *mut usize) -> *const c_char,
        lua_tonumberx: unsafe extern "C" fn(*mut State, c_int, *mut c_int) -> f64,
        lua_getfield: unsafe extern "C" fn(*mut State, c_int, *const c_char) -> c_int,
        lua_rawseti: unsafe extern "C" fn(*mut State, c_int, i64),
        lua_tointegerx: unsafe extern "C" fn(*mut State, c_int, *mut c_int) -> i64,
        lua_toboolean: unsafe extern "C" fn(*mut State, c_int) -> c_int,
        lua_type: unsafe extern "C" fn(*mut State, c_int) -> c_int,
        lua_rawlen: unsafe extern "C" fn(*mut State, c_int) -> usize,
        lua_rawgeti: unsafe extern "C" fn(*mut State, c_int, i64) -> c_int,
        lua_settop: unsafe extern "C" fn(*mut State, c_int),
        lua_pushnil: unsafe extern "C" fn(*mut State),
        lua_pushinteger: unsafe extern "C" fn(*mut State, i64),
        lua_pushnumber: unsafe extern "C" fn(*mut State, f64),
        lua_pushlstring: unsafe extern "C" fn(*mut State, *const c_char, usize) -> *const c_char,
        lua_pushcclosure: unsafe extern "C" fn(*mut State, Callback, c_int),
        lua_createtable: unsafe extern "C" fn(*mut State, c_int, c_int),
        lua_setfield: unsafe extern "C" fn(*mut State, c_int, *const c_char),
        lua_newuserdatauv: unsafe extern "C" fn(*mut State, usize, c_int) -> *mut c_void,
        luaL_newmetatable: unsafe extern "C" fn(*mut State, *const c_char) -> c_int,
        lua_setmetatable: unsafe extern "C" fn(*mut State, c_int) -> c_int,
        luaL_testudata: unsafe extern "C" fn(*mut State, c_int, *const c_char) -> *mut c_void,
    }
    static API: OnceLock<Option<Api>> = OnceLock::new();
    mod asynchronous {
        include!("lua_async.rs");
    }
    mod personal_api {
        use super::*;
        include!("lua_personal.rs");
    }
    fn api() -> &'static Api {
        API.get()
            .and_then(Option::as_ref)
            .expect("module initialized")
    }
    unsafe fn string(l: *mut State, index: c_int) -> Result<String, String> {
        if (api().lua_type)(l, index) != 4 {
            return Err("expected string".into());
        }
        let mut len = 0;
        let p = (api().lua_tolstring)(l, index, &mut len);
        if len > 65536 {
            return Err("text exceeds 64 KiB limit".into());
        }
        std::str::from_utf8(std::slice::from_raw_parts(p.cast(), len))
            .map(str::to_owned)
            .map_err(|e| e.to_string())
    }
    unsafe fn push(l: *mut State, text: &str) {
        (api().lua_pushlstring)(l, text.as_ptr().cast(), text.len());
    }
    unsafe fn failure(l: *mut State, error: &str) -> c_int {
        (api().lua_pushnil)(l);
        push(l, error);
        2
    }
    unsafe extern "C" fn open(l: *mut State) -> c_int {
        match std::panic::catch_unwind(|| {
            let path = string(l, 1)?;
            let budget = (api().lua_tointegerx)(l, 2, std::ptr::null_mut()).clamp(0, 50) as u64;
            let limit = (api().lua_tointegerx)(l, 3, std::ptr::null_mut()).clamp(0, 64) as usize;
            Session::open(path, budget).map(|mut session| {
                session.cold_limit = limit;
                session
            })
        }) {
            Ok(Ok(session)) => {
                let p = (api().lua_newuserdatauv)(l, std::mem::size_of::<Option<Session>>(), 0)
                    .cast::<Option<Session>>();
                p.write(Some(session));
                (api().luaL_newmetatable)(l, SESSION_META.as_ptr());
                (api().lua_setmetatable)(l, -2);
                1
            }
            Ok(Err(e)) => failure(l, &e),
            Err(_) => failure(l, "open panic"),
        }
    }
    unsafe fn session(l: *mut State) -> Option<&'static mut Option<Session>> {
        session_at(l, 1)
    }
    unsafe fn session_at(l: *mut State, index: c_int) -> Option<&'static mut Option<Session>> {
        (api().luaL_testudata)(l, index, SESSION_META.as_ptr())
            .cast::<Option<Session>>()
            .as_mut()
    }
    unsafe extern "C" fn close(l: *mut State) -> c_int {
        if let Some(s) = session(l) {
            s.take();
        }
        0
    }
    unsafe extern "C" fn cancel(l: *mut State) -> c_int {
        let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            if let Some(handle) = session(l).and_then(Option::as_mut) {
                handle.cancel();
            }
        }));
        0
    }
    unsafe fn read_evidence(l: *mut State, request: &mut Request) -> Result<(), String> {
        if (api().lua_gettop)(l) < 6 {
            return Ok(());
        }
        if (api().lua_type)(l, 6) != 5 || (api().lua_rawlen)(l, 6) != request.texts.len() {
            return Err("v2 evidence lengths mismatch".into());
        }
        let mut evidence = Vec::with_capacity(request.texts.len());
        for i in 1..=request.texts.len() {
            (api().lua_rawgeti)(l, 6, i as i64);
            let mut valid = 0;
            let n = (api().lua_tonumberx)(l, -1, &mut valid);
            (api().lua_settop)(l, -2);
            if valid == 0 || (request.facts[i - 1].0 && !n.is_finite()) {
                return Err("invalid v2 evidence".into());
            }
            evidence.push(n.to_bits());
        }
        request.evidence = Some(evidence);
        request.policy_key = string(l, 7)?;
        Ok(())
    }
    unsafe fn read_request(l: *mut State) -> Result<scoring::Plan, String> {
        let context = string(l, 2)?;
        for index in 3..=5 {
            if (api().lua_type)(l, index) != 5 {
                return Err("expected candidate tables".into());
            }
        }
        let n = (api().lua_rawlen)(l, 3);
        if n > 64 || (api().lua_rawlen)(l, 4) != n || (api().lua_rawlen)(l, 5) != n {
            return Err("invalid candidate table lengths".into());
        }
        let mut request = Request {
            context,
            texts: Vec::with_capacity(n),
            facts: Vec::with_capacity(n),
            evidence: None,
            policy_key: String::new(),
        };
        for i in 1..=n {
            (api().lua_rawgeti)(l, 3, i as i64);
            let text = string(l, -1);
            (api().lua_settop)(l, -2);
            request.texts.push(text?);
            (api().lua_rawgeti)(l, 4, i as i64);
            let answers = (api().lua_toboolean)(l, -1) != 0;
            (api().lua_settop)(l, -2);
            (api().lua_rawgeti)(l, 5, i as i64);
            let trusted = (api().lua_toboolean)(l, -1) != 0;
            (api().lua_settop)(l, -2);
            request.facts.push((answers, trusted));
        }
        read_evidence(l, &mut request)?;

        Ok(request.prepare())
    }

    unsafe fn push_result(l: *mut State, best: Option<usize>, status: &str, ms: f64) {
        match best {
            Some(i) => (api().lua_pushinteger)(l, i as i64 + 1),
            None => (api().lua_pushnil)(l),
        }
        push(l, status);
        (api().lua_pushnumber)(l, ms);
    }

    unsafe extern "C" fn best(l: *mut State) -> c_int {
        let entered = Instant::now();
        let result =
            std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| -> Result<_, String> {
                let request = read_request(l)?;
                let fast = session(l)
                    .and_then(Option::as_mut)
                    .ok_or("closed session")?;
                Ok(fast.decide_since(request, entered, false))
            }));
        match result {
            Ok(Ok((best, status, ms, _))) => {
                push_result(l, best, &status, ms);
                3
            }
            Ok(Err(e)) => failure(l, &e),
            Err(_) => failure(l, "inference panic"),
        }
    }

    // (async handle, context, texts, eligible, trusted, priors, policy, fast handle, code, adaptive).
    // The original arrays never cross a worker boundary. A single immutable
    // plan is shared by both workers, with independent tokenizer coverage.
    unsafe extern "C" fn dual_best_v3(l: *mut State) -> c_int {
        let entered = Instant::now();
        let result =
            std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| -> Result<_, String> {
                if (api().lua_gettop)(l) != 10 {
                    return Err("dual requires both models and policy".into());
                }
                let request = read_request(l)?;
                if !request.has_choice() {
                    asynchronous::cancel(l);
                    if let Some(fast) = session_at(l, 8).and_then(Option::as_mut) {
                        fast.cancel()
                    }
                    return Ok(None);
                }
                let code = string(l, 9)?;
                let pacing = if (api().lua_toboolean)(l, 10) != 0 {
                    session_at(l, 8)
                        .and_then(Option::as_mut)
                        .map(|fast| (code.as_str(), entered, fast.budget))
                } else {
                    None
                };
                let short = request.small_pool();
                let dispatch = asynchronous::queue(l, request.clone(), pacing)?;
                let quick = if dispatch.status == "async-cached" {
                    (None, "bypass".into(), 0.0, 0.0)
                } else if let Some(fast) = session_at(l, 8).and_then(Option::as_mut) {
                    fast.decide_since(request, entered, dispatch.status == "async-pending")
                } else {
                    (None, "unavailable".into(), 0.0, 0.0)
                };
                let delay = asynchronous::release_gate(l, &dispatch, &quick, short);
                Ok(Some((dispatch, quick, delay)))
            }));
        match result {
            Ok(Ok(Some((d, q, delay)))) => {
                push_result(l, d.index, &d.status, d.ms);
                push_result(l, q.0, &q.1, q.2);
                (api().lua_pushnumber)(l, q.3);
                (api().lua_pushinteger)(l, delay as i64);
                8
            }
            Ok(Ok(None)) => {
                push_result(l, None, "no-choice", 0.0);
                3
            }
            Ok(Err(e)) => failure(l, &e),
            Err(_) => failure(l, "dual inference panic"),
        }
    }

    // (async handle or nil, fast handle or nil, normalized committed text).
    // nil or empty text is an explicit session boundary.
    unsafe extern "C" fn prefill(l: *mut State) -> c_int {
        let result =
            std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| -> Result<(), String> {
                let text = if (api().lua_type)(l, 3) == 4 {
                    let s = string(l, 3)?;
                    if s.chars().count() > 64 {
                        return Err("prefill exceeds 64 characters".into());
                    }
                    (!s.is_empty()).then(|| Arc::<str>::from(s))
                } else {
                    None
                };
                if let Some(fast) = session_at(l, 2).and_then(Option::as_mut) {
                    fast.warm(text.clone());
                }
                asynchronous::warm(l, text);
                Ok(())
            }));
        match result {
            Ok(Ok(())) => {
                (api().lua_pushinteger)(l, 1);
                1
            }
            Ok(Err(e)) => failure(l, &e),
            Err(_) => failure(l, "prefill panic"),
        }
    }

    unsafe extern "C" fn fast_stats(l: *mut State) -> c_int {
        let Some(fast) = session(l).and_then(|value| value.as_ref()) else {
            return failure(l, "closed session");
        };
        let (started, completed, interrupted, joined, shortened) = fast.warm_stats();
        let a = api();
        (a.lua_createtable)(l, 0, 5);
        for (name, value) in [
            (c"prefill_started", started),
            (c"prefill_completed", completed),
            (c"prefill_interrupted", interrupted),
            (c"prefill_joined", joined),
            (c"cold_shortened", shortened),
        ] {
            (a.lua_pushinteger)(l, value as i64);
            (a.lua_setfield)(l, -2, name.as_ptr());
        }
        1
    }

    unsafe extern "C" fn best_v2(l: *mut State) -> c_int {
        if (api().lua_gettop)(l) != 7 {
            return failure(l, "v2 requires scores and policy identity");
        }
        best(l)
    }
    unsafe extern "C" fn async_best_v2(l: *mut State) -> c_int {
        if (api().lua_gettop)(l) != 7 {
            return failure(l, "v2 requires scores and policy identity");
        }
        asynchronous::best(l)
    }
    #[no_mangle]
    pub unsafe extern "C" fn luaopen_msime_native(l: *mut State) -> c_int {
        let Some(a) = API.get_or_init(|| Api::load()).as_ref() else {
            return 0;
        };
        if (a.lua_version)(l) != 504.0 {
            return failure(l, "Lua 5.4 required");
        }
        // Lua can close a state while a timed-out worker is still finishing.
        // Pin our code for the host process lifetime so that FreeLibrary from
        // Lua's package finalizer cannot unload instructions under that worker.
        let mut own_module = std::ptr::null_mut();
        if GetModuleHandleExA(5, luaopen_msime_native as *const c_char, &mut own_module) == 0 {
            return failure(l, "cannot retain worker module");
        }
        (a.luaL_newmetatable)(l, SESSION_META.as_ptr());
        (a.lua_pushcclosure)(l, close, 0);
        (a.lua_setfield)(l, -2, c"__gc".as_ptr());
        (a.lua_settop)(l, -2);
        (a.luaL_newmetatable)(l, PERSONAL_META.as_ptr());
        (a.lua_pushcclosure)(l, personal_api::history_close, 0);
        (a.lua_setfield)(l, -2, c"__gc".as_ptr());
        (a.lua_settop)(l, -2);
        (a.lua_createtable)(l, 0, 16);
        (a.lua_pushinteger)(l, 2);
        (a.lua_setfield)(l, -2, c"interface_version".as_ptr());
        // Old adapters also export interface_version=2 but interpret 6x256
        // as a conventional softmax model. Let Lua refuse that combination.
        (a.lua_pushinteger)(l, 2);
        (a.lua_setfield)(l, -2, c"rerank_version".as_ptr());
        for (name, f) in [
            (c"open", open as Callback),
            (c"dual_best_v3", dual_best_v3),
            (c"prefill", prefill),
            (c"fast_stats", fast_stats),
            (c"best", best),
            (c"best_v2", best_v2),
            (c"async_best_v2", async_best_v2),
            (c"history_open", personal_api::history_open),
            (c"history_close", personal_api::history_close),
            (c"history_info", personal_api::history_info),
            (c"history_record", personal_api::history_record),
            (c"history_score", personal_api::history_score),
            (
                c"blacklist_visual_text",
                personal_api::blacklist_visual_text,
            ),
            (c"close", close),
            (c"cancel", cancel),
            (c"async_open", asynchronous::open),
            (c"async_best", asynchronous::best),
            (c"async_close", asynchronous::close),
            (c"async_cancel", asynchronous::cancel),
            (c"async_stats", asynchronous::stats),
        ] {
            (a.lua_pushcclosure)(l, f, 0);
            (a.lua_setfield)(l, -2, name.as_ptr());
        }
        1
    }
}
