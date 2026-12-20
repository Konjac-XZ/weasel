// Lua 5.4 boundary for owned, bounded personal data. No Rime pointers cross it.
use crate::personal::{Row, Store, Transition};
unsafe fn personal_handle(l: *mut State) -> Result<Arc<Store>, String> {
    (api().luaL_testudata)(l, 1, PERSONAL_META.as_ptr())
        .cast::<Option<Arc<Store>>>()
        .as_ref()
        .and_then(Clone::clone)
        .ok_or_else(|| "closed personal store".into())
}
unsafe fn field(l: *mut State, index: i32, name: &std::ffi::CStr) {
    (api().lua_getfield)(l, index, name.as_ptr());
}
unsafe fn number(l: *mut State, index: i32) -> Result<f64, String> {
    let mut valid = 0;
    let value = (api().lua_tonumberx)(l, index, &mut valid);
    if valid == 0 || !value.is_finite() {
        Err("finite number required".into())
    } else {
        Ok(value)
    }
}
unsafe fn word(l: *mut State, index: i32) -> Result<String, String> {
    let s = string(l, index)?;
    if s.chars().count() > 64 {
        Err("word exceeds 64 characters".into())
    } else {
        Ok(s)
    }
}
unsafe fn strings(l: *mut State, index: i32) -> Result<Vec<String>, String> {
    string_list(l, index, 64, word)
}
unsafe fn string_list(
    l: *mut State,
    index: i32,
    max_count: usize,
    read: unsafe fn(*mut State, i32) -> Result<String, String>,
) -> Result<Vec<String>, String> {
    if (api().lua_type)(l, index) != 5 {
        return Err("word table required".into());
    }
    let n = (api().lua_rawlen)(l, index);
    if n > max_count {
        return Err("too many words".into());
    }
    let mut result = Vec::with_capacity(n);
    for i in 1..=n {
        (api().lua_rawgeti)(l, index, i as i64);
        let w = read(l, -1);
        (api().lua_settop)(l, -2);
        result.push(w?);
    }
    Ok(result)
}
unsafe fn guarded(l: *mut State, f: impl FnOnce() -> Result<i32, String>) -> i32 {
    match std::panic::catch_unwind(std::panic::AssertUnwindSafe(f)) {
        Ok(Ok(n)) => n,
        Ok(Err(e)) => failure(l, &e),
        Err(_) => failure(l, "personal operation panicked"),
    }
}
pub(super) unsafe extern "C" fn blacklist_visual_text(l: *mut State) -> i32 {
    guarded(l, || {
        let input = string(l, 1)?;
        push(l, &crate::personal::blacklist_visual_text(&input));
        Ok(1)
    })
}
pub(super) unsafe extern "C" fn history_open(l: *mut State) -> i32 {
    guarded(l, || {
        let path = PathBuf::from(string(l, 1)?);
        let blocked = match (api().lua_type)(l, 2) {
            -1 | 0 => Vec::new(), // omitted or nil preserves the original API
            _ => string_list(l, 2, usize::MAX, string)?,
        };
        let store = Store::open_shared(path, blocked)?;
        let p = (api().lua_newuserdatauv)(l, std::mem::size_of::<Option<Arc<Store>>>(), 0)
            .cast::<Option<Arc<Store>>>();
        p.write(Some(store));
        (api().luaL_newmetatable)(l, PERSONAL_META.as_ptr());
        (api().lua_setmetatable)(l, -2);
        Ok(1)
    })
}
pub(super) unsafe extern "C" fn history_close(l: *mut State) -> i32 {
    guarded(l, || {
        if let Some(h) = (api().luaL_testudata)(l, 1, PERSONAL_META.as_ptr())
            .cast::<Option<Arc<Store>>>()
            .as_mut()
        {
            h.take();
        }
        Ok(0)
    })
}
pub(super) unsafe extern "C" fn history_info(l: *mut State) -> i32 {
    guarded(l, || {
        let h = personal_handle(l)?;
        let (v, s) = h.info();
        (api().lua_pushinteger)(l, v as i64);
        push(l, s);
        Ok(2)
    })
}
pub(super) unsafe extern "C" fn history_record(l: *mut State) -> i32 {
    guarded(l, || {
        let h = personal_handle(l)?;
        let mut a = word(l, 2)?;
        let mut b = word(l, 3)?;
        let words = strings(l, 4)?;
        if (api().lua_type)(l, 5) != 5 || (api().lua_rawlen)(l, 5) != words.len() {
            return Err("record counts mismatch".into());
        }
        let mut transitions = Vec::with_capacity(words.len());
        for (i, w) in words.into_iter().enumerate() {
            if w.is_empty() {
                return Err("empty word".into());
            }
            (api().lua_rawgeti)(l, 5, (i + 1) as i64);
            let n = number(l, -1)?;
            (api().lua_settop)(l, -2);
            if n != 1. && n != 2. {
                return Err("record count must be 1 or 2".into());
            }
            transitions.push(Transition {
                earlier: a,
                previous: b.clone(),
                word: w.clone(),
                times: n as u32,
            });
            a = b;
            b = w;
        }
        h.record(transitions)?;
        (api().lua_pushinteger)(l, 1);
        Ok(1)
    })
}
pub(super) unsafe extern "C" fn history_score(l: *mut State) -> i32 {
    guarded(l, || {
        let h = personal_handle(l)?;
        let a = word(l, 2)?;
        let b = word(l, 3)?;
        if (api().lua_type)(l, 4) != 5 {
            return Err("candidate rows required".into());
        }
        let n = (api().lua_rawlen)(l, 4);
        if n > 64 {
            return Err("too many candidates".into());
        }
        let mut rows = Vec::with_capacity(n);
        for i in 1..=n {
            (api().lua_rawgeti)(l, 4, i as i64);
            let index = (api().lua_gettop)(l);
            if (api().lua_type)(l, index) != 5 {
                return Err("row required".into());
            }
            field(l, index, c"text");
            let text = string(l, -1)?;
            (api().lua_settop)(l, -2);
            field(l, index, c"eligible");
            let eligible = (api().lua_toboolean)(l, -1) != 0;
            (api().lua_settop)(l, -2);
            field(l, index, c"base");
            let base = number(l, -1).unwrap_or(f64::NAN);
            (api().lua_settop)(l, -2);
            field(l, index, c"dictionary");
            let dictionary = (api().lua_toboolean)(l, -1) != 0;
            (api().lua_settop)(l, -2);
            field(l, index, c"words");
            let wi = (api().lua_gettop)(l);
            let words = strings(l, wi)?;
            (api().lua_settop)(l, -2);
            field(l, index, c"weights");
            let wi = (api().lua_gettop)(l);
            if (api().lua_type)(l, wi) != 5 || (api().lua_rawlen)(l, wi) != words.len() {
                return Err("word weights mismatch".into());
            }
            let mut weights = Vec::with_capacity(words.len());
            for j in 1..=words.len() {
                (api().lua_rawgeti)(l, wi, j as i64);
                weights.push(number(l, -1)?);
                (api().lua_settop)(l, -2);
            }
            (api().lua_settop)(l, index - 1);
            rows.push(Row {
                text,
                base,
                dictionary,
                words,
                weights,
                eligible,
            });
        }
        let (scores, version, status) = h.score(&a, &b, &rows);
        (api().lua_createtable)(l, n as i32, 0);
        for (i, s) in scores.into_iter().enumerate() {
            (api().lua_pushnumber)(l, s);
            (api().lua_rawseti)(l, -2, (i + 1) as i64);
        }
        (api().lua_pushinteger)(l, version as i64);
        push(l, status);
        Ok(3)
    })
}
