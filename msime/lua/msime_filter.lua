-- MSIME neural reranking adapter. Inference lives in the native Rust module.
-- Keep original candidate objects: script_translator must still learn selections.
local M = {}
local H = require("msime_history_v3")
local blocked = require("moran_blocked_candidates")
local context_text
local option_names = {"ascii_mode", "msime_disabled", "msime_contextual_disabled", "msime_personal_disabled", "inflexible", "extended_charset",
    "_no_learning", "private", "sensitive", "password",
    "std_s", "std_s2t", "std_s2tw", "std_s2hk", "std_s2jp", "std_s2dzing", "emoji", "chaifen", "pinyinhint"}
local function dependencies(ctx)
    local values = {}
    for i, name in ipairs(option_names) do values[i] = ctx:get_option(name) and "1" or "0" end
    return table.concat(values)
end
-- The diagnostic module is optional. No text or key data crosses its API.
local function load_trace(root)
    local loader = package.loadlib(root .. "/lua/msime_trace_v1.dll", "luaopen_msime_trace_v1")
    if not loader then return end
    local trace = loader()
    if type(trace) ~= "table" then return end
    for _, stage in ipairs({"scan", "cancel", "prefill", "history_score", "history_record",
                            "dual", "async", "fast", "review"}) do
        if type(trace[stage]) ~= "function" then return end
    end
    return trace
end
local function cancel_pending(env)
    local _ <close> = env.msime_trace and env.msime_trace.cancel()
    if env.msime_async and env.msime_native.async_cancel then
        env.msime_native.async_cancel(env.msime_async)
    end
    if env.msime_native and env.msime_native.cancel then
        for _, handle in pairs(env.msime_handles or {}) do env.msime_native.cancel(handle) end
    end
    env.msime_dependency = nil
end
local sensitive = H.sensitive
local function inactive(ctx)
    return ctx:get_option("ascii_mode") or ctx:get_option("msime_disabled")
        or ctx:get_option("inflexible") or sensitive(ctx)
end
local function reset_neural(env)
    cancel_pending(env)
    -- Restrict our view of Rime's history without changing other processors.
    env.msime_context_limit = 0
    if env.msime_native.prefill then
        local _ <close> = env.msime_trace and env.msime_trace.prefill()
        env.msime_native.prefill(env.msime_async, env.msime_handles[1], nil)
    end
end
local function reset_context(env)
    H.clear(env)
    reset_neural(env)
end
function M.prefill(env, ctx)
    if inactive(ctx) then
        -- A personal-only commit has just advanced H.chain. The two
        -- switches are independent, including when no model is available.
        if ctx:get_option("ascii_mode") or ctx:get_option("inflexible") or sensitive(ctx) then
            H.clear(env)
        end
        reset_neural(env)
        return
    end
    cancel_pending(env)
    if not env.msime_prefill then return end
    local text = context_text(ctx, nil, env)
    local _ <close> = env.msime_trace and env.msime_trace.prefill()
    env.msime_native.prefill(env.msime_async, env.msime_handles[1], text)
end
local han = H.han
local function han_code(cp)
    return (cp >= 0x3400 and cp <= 0x9fff) or (cp >= 0x20000 and cp <= 0x323af)
        or (cp >= 0xf900 and cp <= 0xfaff)
end
local function marked(c, env)
    local comment = c.comment or ""
    for _, marker in ipairs(env.protected_markers) do
        if marker ~= "" and comment:find(marker, 1, true) then return true end
    end
    return c.type == "pinned" or c.type == "fixed" or comment == "`F"
end
function M.facts(c, start, finish, env, context)
    local genuine = c:get_genuine()
    local kind = genuine.type
    local comparable = (kind == "sentence" or kind == "phrase" or kind == "user_phrase")
        and c.start == start and c._end == finish and genuine.start == start
        and genuine._end == finish and han(genuine.text) and not marked(c, env)
    -- Explicit opt-in: a usable context can outweigh an ordinary homophone's
    -- dictionary frequency. Marked and unknown sources remain incomparable.
    local contextual = env.msime_contextual_words and context and context ~= ""
    return comparable, kind ~= "sentence" and not contextual, genuine
end
function M.init(env)
    -- Applying a schema rebuilds filters but reuses Rime's Context and
    -- commit_history. Only admit text committed during this activation.
    env.msime_context_limit = 0
    local config = env.engine.schema.config
    env.msime_blocked_fragments = blocked.load(config)
    local ns = env.name_space or "msime"
    env.msime_ns = ns
    env.msime_closed = false
    env.msime_allow_contextual_words = config:get_bool(ns .. "/contextual_words") ~= false
    env.protected_markers = {
        config:get_string("moran/quick_code_indicator") or "⚡️",
        config:get_string("moran/pin/indicator") or "📌",
    }
    env.msime_limit = math.max(2, math.min(64, config:get_int(ns .. "/scan_limit") or 32))
    env.msime_budget = math.max(0, math.min(50, config:get_int(ns .. "/budget_ms") or 10))
    env.msime_cold_limit = math.max(0, math.min(64, config:get_int(ns .. "/fast_cold_context") or 8))
    env.msime_handles = {}
    local root = rime_api.get_user_data_dir()
    env.msime_dual = config:get_bool(ns .. "/dual") == true
    local small = config:get_string(ns .. "/model_8m")
    local v2 = env.msime_dual or small ~= nil
    local dll = config:get_string(ns .. "/native_module")
        or (root .. (v2 and "/lua/msime_native_v3.dll" or "/lua/msime_native.dll"))
    local ok, loader, err = pcall(package.loadlib, dll, "luaopen_msime_native")
    if not ok or not loader then
        log.warning("msime: native module unavailable: " .. tostring(err or loader))
        return
    end
    local loaded, native = pcall(loader)
    if not loaded or type(native) ~= "table" then
        log.warning("msime: native module initialization failed")
        return
    end
    if v2 and native.rerank_version ~= 2 then
        log.warning("msime: rerank-v2 models require the new native module")
        return
    end
    env.msime_native = native
    local trace_ok, trace = pcall(load_trace, root)
    env.msime_trace = trace_ok and trace or nil
    env.msime_continuous = env.msime_dual and native.prefill and config:get_bool(ns .. "/continuous_context") ~= false
    env.msime_prefill = env.msime_dual and native.prefill and config:get_bool(ns .. "/prefill") ~= false
    env.msime_adaptive = config:get_bool(ns .. "/adaptive_review") ~= false
    env.engine.context:set_property("msime_interface_version", tostring(native.interface_version or 1))
    env.msime_v2 = native.interface_version == 2 and native.best_v2 and native.history_open
    env.msime_cancel = cancel_pending
    local models = root .. "/dist/msime/models/"
    env.msime_path = small or (env.msime_dual and models .. "rerank-6x256.safetensors")
        or config:get_string(ns .. "/model_4m") or models .. "sentence-model.safetensors"
    -- Start loading asynchronously before the first context-sensitive word.
    local opened, handle = pcall(native.open, env.msime_path, env.msime_budget, env.msime_cold_limit)
    if opened and handle then env.msime_handles[1] = handle end
    if config:get_bool(ns .. "/async") and native.async_open then
        local path = config:get_string(ns .. "/model_25m")
            or models .. (env.msime_dual and "rerank-8x448.safetensors" or "sentence-model-desktop.safetensors")
        local ok, async_handle = pcall(native.async_open, path, function(winner, ms)
            local _ <close> = env.msime_trace and env.msime_trace.review()
            if env.msime_closed then return false end
            local current = env.engine.context
            local saved = env.msime_dependency
            local seg = current.composition:back()
            if not saved or not seg or (seg.selected_index or 0) ~= 0
                or current.input ~= saved.input or current.caret_pos ~= saved.caret
                or seg.start ~= saved.start or seg._end ~= saved.finish
                or dependencies(current) ~= saved.options
                or current:get_option("msime_disabled") or current:get_option("ascii_mode")
                or context_text(current, seg, env) ~= saved.context then return false end
            if saved.history_version and native.history_info(env.msime_history) ~= saved.history_version then
                return false
            end
            if env.msime_dual and winner and winner == saved.shown then
                -- A replay of the same pool would produce the identical order.
                if env.msime_debug then
                    current:set_property("msime_status","async-unchanged")
                    current:set_property("msime_ms",tostring(ms))
                    current:set_property("msime_review_index",tostring(winner))
                end
                return false
            end
            -- Runs only in Weasel's serialized engine domain. No Lua/Context
            -- pointers or original candidate objects are handed to a worker.
            return current:refresh_non_confirmed_composition()
        end)
        if ok and async_handle then env.msime_async = async_handle end
    end
    env.msime_connections = {}
    if (env.msime_async and native.async_cancel) or native.cancel then
        local ctx = env.engine.context
        local function changed(current, name)
            -- Rime may have already issued a new request on re-enable.
            if name and current:get_option(name) and (name=="ascii_mode" or name=="msime_disabled"
                or name=="inflexible" or name=="_no_learning" or name=="private"
                or name=="sensitive" or name=="password") then
                reset_context(env)
            end
            local saved = env.msime_dependency
            if current.input=="" then
                if env.msime_just_committed then env.msime_just_committed=false else H.clear(env) end
            end
            local options = dependencies(current)
            if env.msime_last_options and options ~= env.msime_last_options then H.clear(env) end
            env.msime_last_options = options
            if saved and (current.input ~= saved.input or current.caret_pos ~= saved.caret
                or options ~= saved.options) then cancel_pending(env) end
        end
        for _, notifier in ipairs({ctx.update_notifier, ctx.option_update_notifier}) do
            env.msime_connections[#env.msime_connections + 1] = notifier:connect(changed)
        end
    end
    local ctx = env.engine.context
    if ctx.property_update_notifier then
        env.msime_connections[#env.msime_connections+1] = ctx.property_update_notifier:connect(function(current,name)
            if name=="client_app" or name=="_weasel_input_boundary" then
                reset_context(env)
            elseif name=="msime_observed_boundary" and current.input=="" then
                -- Older hosts lack the explicit boundary signal. Whitelisted
                -- punctuation may become a real commit. Composition editing
                -- (including backspace) must not discard the preceding run.
                local code = tonumber(current:get_property(name)) or 0
                if code > 0x7e or (code >= 0x30 and code <= 0x39)
                    or (code >= 0x41 and code <= 0x5a) or (code >= 0x61 and code <= 0x7a) then
                    reset_context(env)
                end
            end
        end)
    end
    -- Use Rime's own session history instead of retaining an independent text log.
    -- No surrounding-document access or text persistence is introduced.
    local converted, converter = pcall(function() return Opencc("t2s.json") end)
    if converted then env.msime_t2s = converter end
    if env.msime_v2 then
        local path = config:get_string(ns .. "/personal_path") or (root .. "/msime-data/personal.sqlite3")
        local history, reason = native.history_open(path, env.msime_blocked_fragments)
        if history then env.msime_history = history
        else log.warning("msime: personal store unavailable: " .. tostring(reason)) end
        H.attach(env)
    end
    if ctx.commit_notifier then
        env.msime_connections[#env.msime_connections+1] = ctx.commit_notifier:connect(function(current)
            -- Rime records the committed segments before notifying filters.
            -- Count only post-boundary characters, including on cold starts.
            local ok = pcall(function()
                if env.msime_context_limit then
                    local n = utf8.len(current:get_commit_text())
                    env.msime_context_limit = env.msime_context_limit + n
                end
                M.prefill(env, current)
            end)
            if not ok then reset_context(env) end
        end)
    end
    if env.msime_continuous and ctx.unhandled_key_notifier then
        -- CommitHistory::Push(KeyEvent) adds a literal space before this
        -- callback, without firing commit_notifier. Count only that record.
        env.msime_connections[#env.msime_connections+1] = ctx.unhandled_key_notifier:connect(function(current, key)
            if key.keycode == 32 and key.modifier == 0 and env.msime_context_limit
                and env.msime_context_limit > 0 and not inactive(current) then
                env.msime_context_limit = env.msime_context_limit + 1
            end
        end)
    end
end
function M.fini(env)
    env.msime_closed = true
    if env.msime_instance_id then H.detach(env) end
    for _, connection in ipairs(env.msime_connections or {}) do connection:disconnect() end
    env.msime_connections = {}
    if env.msime_async then pcall(env.msime_native.async_close, env.msime_async); env.msime_async = nil end
    if env.msime_native then
        for _, handle in pairs(env.msime_handles) do pcall(env.msime_native.close, handle) end
    end
    env.msime_handles = {}
    if env.msime_history then pcall(env.msime_native.history_close, env.msime_history); env.msime_history = nil end
end
local punctuation = {}
for _, cp in utf8.codes("，。；：！？、“”‘’《》（）…—·") do punctuation[cp] = true end
local function suffix(s, limit)
    if limit == 0 then return "" end
    if not limit or #s <= limit then return s end
    local offset = utf8.offset(s, -limit)
    return offset and s:sub(offset) or s
end
local function continuous_suffix(text)
    -- Work back from the cursor. A number, Latin letter, line break,
    -- non-text character or control ends this run.
    local first = 1
    for pos, cp in utf8.codes(text) do
        if not (cp==32 or cp==0x3000 or punctuation[cp] or han_code(cp)) then
            first = pos + #utf8.char(cp)
        end
    end
    local run = text:sub(first):gsub("　", " "):gsub(" +", " ")
    return (run:gsub("^ +", ""):gsub(" +$", ""))
end
context_text = function(ctx, active, env)
    if inactive(ctx) then return "" end
    local pieces = {}
    local function append(s)
        if env.msime_continuous or han(s) then
            pieces[#pieces + 1] = s
        else
            pieces = {}
        end
    end
    for _, record in ipairs(ctx.commit_history:to_table()) do append(record.text) end
    if env.msime_context_limit then
        pieces = {suffix(table.concat(pieces), env.msime_context_limit)}
    end
    if active then
        for _, seg in ipairs(ctx.composition:toSegmentation():get_segments()) do
            if seg._end <= active.start then
                local selected = seg:get_selected_candidate()
                if not selected then return nil end
                append(selected:get_genuine().text)
            end
        end
    end
    local fragments = env.msime_blocked_fragments or {}
    local text = blocked.context_after_match(fragments, table.concat(pieces))
    if env.msime_continuous then text = continuous_suffix(text) end
    if env.msime_t2s and text ~= "" then
        text = blocked.context_after_match(fragments, env.msime_t2s:convert(text))
    end
    text = suffix(text, 64)
    if env.msime_continuous then
        -- Punctuation alone must never unlock a protected dictionary leader.
        for _, cp in utf8.codes(text) do
            if not punctuation[cp] and cp~=32 then return text end
        end
        return ""
    end
    return text
end
local function promote(buffer, rows, scores, index)
    if not index or index <= 1 or index > #buffer then return end
    table.insert(buffer,1,table.remove(buffer,index))
    table.insert(rows,1,table.remove(rows,index))
    table.insert(scores,1,table.remove(scores,index))
end
local function finite(n) return type(n)=="number" and n==n and n~=math.huge and n~=-math.huge end
local function decide(buffer, ctx, seg, env, context)
    local rows, scores, comparable, sources, protected = {}, {}, {}, {}, {}
    local personal = env.msime_history and not ctx:get_option("msime_personal_disabled")
    local finish = #ctx.input
    local count=0
    for i,c in ipairs(buffer) do
        comparable[i], protected[i], sources[i] = M.facts(c,seg.start,finish,env,context)
        if comparable[i] then count=count+1 end
    end
    if not comparable[1] or count<2 or (protected[1] and not personal) then
        cancel_pending(env)
        return
    end
    for i,c in ipairs(buffer) do
        rows[i]=H.row(c,comparable[i],env,sources[i],personal)
        rows[i].source_text,rows[i].protected = sources[i].text,protected[i]
        scores[i]=rows[i].base or 0/0
        if comparable[i] and not finite(scores[i]) then
            cancel_pending(env);ctx:set_property("msime_status","missing-evidence");return
        end
    end
    local version
    if personal then
        local a,b=H.context(env)
        -- Include selected words before the active segment, but never learn uncommitted text.
        for _,previous in ipairs(ctx.composition:toSegmentation():get_segments()) do
            if previous._end<=seg.start then
                local c=previous:get_selected_candidate()
                local words=c and H.parts(c)
                if not words then
                    a,b="",""
                else
                    for _, word in ipairs(words) do
                        local normalized = H.normalize(env, word)
                        local fragments = env.msime_blocked_fragments or {}
                        if blocked.contains(fragments, normalized) or blocked.crosses_boundary(fragments, a .. b, normalized) then
                            a,b="",""
                        else
                            a,b=b,normalized
                        end
                    end
                end
            end
        end
        local adjusted,v,status
        do
            local _ <close> = env.msime_trace and env.msime_trace.history_score()
            adjusted,v,status=env.msime_native.history_score(env.msime_history,a,b,rows)
        end
        ctx:set_property("msime_history_status",status or "score-failed")
        if adjusted then
            version=v
            local changed=false
            for i=1,#rows do if comparable[i] and adjusted[i]~=scores[i] then changed=true end end
            scores=adjusted
            if changed then
                local winner=1
                local width=utf8.len(rows[1].text)
                local function comparison(i)
                    -- Word-group interpolation uses word log probabilities;
                    -- comparisons with sentences must use per-character means.
                    return not rows[1].dictionary and rows[i].dictionary
                        and scores[i]/utf8.len(rows[i].text) or scores[i]
                end
                for i=2,math.min(#rows, rows[1].dictionary and 16 or #rows) do
                    if rows[1].dictionary and (not rows[i].dictionary or utf8.len(rows[i].text)~=width or not comparable[i]) then break end
                    if comparable[i] and comparison(i)>comparison(winner) then winner=i end
                end
                promote(buffer,rows,scores,winner)
            end
        end
    end
    local neural = not ctx:get_option("msime_disabled")
    local word_leader=rows[1].dictionary
    if not neural or (word_leader and not env.msime_contextual_words) then
        cancel_pending(env);ctx:set_property("msime_status",neural and "protected-leader" or "personal-only");return
    end
    local texts,answers,trusted,evidence={},{},{},{}
    for i,row in ipairs(rows) do
        texts[i],answers[i],trusted[i] = row.source_text,row.eligible,row.protected
        evidence[i]=row.dictionary and scores[i]/utf8.len(row.text) or scores[i]
    end
    if trusted[1] or not answers[1] then cancel_pending(env);return end
    local alternative = false
    for i=2,#texts do
        if answers[i] and not trusted[i] and (texts[i] ~= texts[1] or evidence[i] > evidence[1]) then
            alternative = true;break
        end
    end
    if not alternative then cancel_pending(env);return end
    local handle=env.msime_handles[1]
    if not handle and not env.msime_async then cancel_pending(env);return end
    local options=dependencies(ctx)
    local policy=options..":"..tostring(version or 0)
    env.msime_dependency={input=ctx.input,caret=ctx.caret_pos,context=context,
        start=seg.start,finish=seg._end,options=options,history_version=version}
    local index,status,elapsed,fast,why,ms,margin,delay
    local native=env.msime_native
    -- A cached nil explicitly restores the original leader, even when
    -- the small model previously promoted another candidate.
    local unified = env.msime_dual and env.msime_async and handle and native.dual_best_v3
    if unified then
        local _ <close> = env.msime_trace and env.msime_trace.dual()
        index,status,elapsed,fast,why,ms,margin,delay=native.dual_best_v3(
            env.msime_async,context,texts,answers,trusted,evidence,policy,handle,ctx.input,env.msime_adaptive)
    elseif env.msime_async then
        local _ <close> = env.msime_trace and env.msime_trace.async()
        index,status,elapsed=native.async_best_v2(env.msime_async,context,texts,answers,trusted,evidence,policy)
    end
    if status and status:find("unavailable",1,true) then
        native.async_close(env.msime_async);env.msime_async=nil
    end
    if handle and (not env.msime_async or (env.msime_dual and status~="async-cached")) then
        if not unified then
            local _ <close> = env.msime_trace and env.msime_trace.fast()
            fast,why,ms=native.best_v2(handle,context,texts,answers,trusted,evidence,policy)
            if status=="async-pending" and why=="timeout" and native.cancel then native.cancel(handle) end
        end
        index=fast
        if not env.msime_async then status,elapsed=why,ms end
        if env.msime_debug then
            ctx:set_property("msime_fast_status",tostring(why or "bypass"))
            ctx:set_property("msime_fast_ms",tostring(ms or 0))
            ctx:set_property("msime_delay_ms",tostring(delay or 0))
            ctx:set_property("msime_margin",tostring(margin or 0))
        end
    end
    if env.msime_debug then
        ctx:set_property("msime_status",tostring(status));ctx:set_property("msime_ms",tostring(elapsed or 0))
    end
    if status=="async-pending" and env.msime_dependency then
        env.msime_dependency.shown=(index and answers[index]) and index or 1
    end
    if index and answers[index] then promote(buffer,rows,scores,index) end
end
function M.func(input, env)
    local ctx=env.engine.context
    local seg=ctx.composition:back()
    env.msime_contextual_words=env.msime_allow_contextual_words and not ctx:get_option("msime_contextual_disabled")
    local enabled=env.msime_v2 and not ctx:get_option("ascii_mode") and not ctx:get_option("inflexible") and not sensitive(ctx)
        and (not ctx:get_option("msime_disabled") or not ctx:get_option("msime_personal_disabled"))
        and seg and seg:has_tag("abc") and ctx.caret_pos==#ctx.input and seg._end==#ctx.input
    if not enabled then cancel_pending(env) end
    env.msime_debug=env.engine.schema.config:get_bool(env.msime_ns.."/debug")
    if env.msime_debug then
        ctx:set_property("msime_status",env.msime_v2 and (enabled and "bypass" or "disabled") or "incompatible-interface")
        ctx:set_property("msime_ms","0")
        ctx:set_property("msime_fast_status","bypass")
        ctx:set_property("msime_fast_ms","0")
        ctx:set_property("msime_review_index","")
        ctx:set_property("msime_delay_ms","0")
        ctx:set_property("msime_margin","0")
    end
    local buffer,flushed={},not enabled
    local context=""
    if enabled then
        local ok,value=pcall(context_text,ctx,seg,env)
        if ok and value then context=value else enabled=false;flushed=true;cancel_pending(env) end
    end
    -- A suspended candidate iterator can outlive this request. Finish the
    -- scan before the first yield, and let Lua close it on error paths.
    local scan <close> = not flushed and env.msime_trace and env.msime_trace.scan()
    local function flush()
        if scan then scan() end
        if #buffer==0 then cancel_pending(env);return end
        local ok,err=pcall(decide,buffer,ctx,seg,env,context)
        if not ok then cancel_pending(env);log.warning("msime: bypassed: "..tostring(err)) end
        for _,c in ipairs(buffer) do yield(c) end
        buffer={};flushed=true
    end
    for c in input:iter() do
        if flushed then yield(c)
        else
            buffer[#buffer+1]=c
            if #buffer==1 and not M.facts(c,seg.start,#ctx.input,env,context) then
                if scan then scan() end
                cancel_pending(env);ctx:set_property("msime_status","protected-leader")
                yield(c);buffer={};flushed=true
            elseif #buffer>=env.msime_limit then flush() end
        end
    end
    if not flushed then flush() end
end
return M
