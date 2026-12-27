-- Personal word boundaries come from real Rime candidates, never character splitting.
local blocked = require("moran_blocked_candidates")
local H = {}
local instances, next_id = {}, 0
function H.sensitive(ctx)
    return ctx:get_option("_no_learning") or ctx:get_option("private")
        or ctx:get_option("sensitive") or ctx:get_option("password")
end
local function now() return rime_api.get_time_ms and rime_api.get_time_ms() or os.time() * 1000 end
function H.han(text)
    if not text or text == "" then return false end
    for _, cp in utf8.codes(text) do
        if not ((cp >= 0x3400 and cp <= 0x9fff) or (cp >= 0x20000 and cp <= 0x323af)
            or (cp >= 0xf900 and cp <= 0xfaff)) then return false end
    end
    return true
end
function H.clear(env) env.msime_chain = {a="", b="", at=0} end
function H.context(env)
    local c = env.msime_chain
    if not c or now() - c.at > 10000 then H.clear(env); c = env.msime_chain end
    if env.msime_debug then env.engine.context:set_property("msime_chain_depth",c.b~="" and (c.a~="" and "2" or "1") or "0") end
    return c.a, c.b
end
function H.normalize(env, text)
    return env.msime_t2s and env.msime_t2s:convert(text) or text
end
function H.parts(candidate, genuine)
    local g = genuine or candidate:get_genuine()
    if not H.han(g.text) then return nil end
    if g.type == "sentence" then
        local ok, sentence = pcall(function() return g:to_sentence() end)
        if not ok or not sentence then return nil end
        local words, weights = {}, {}
        for _, entry in ipairs(sentence.entrys) do
            if not H.han(entry.text) then return nil end
            words[#words+1], weights[#weights+1] = entry.text, entry.weight
        end
        if #words == 0 or table.concat(words) ~= g.text then return nil end
        return words, weights, false, sentence
    elseif g.type == "phrase" or g.type == "user_phrase" then
        local ok, phrase = pcall(function() return g:to_phrase() end)
        if ok and phrase then return {g.text}, {phrase.weight}, true, phrase end
    end
end
function H.row(c, eligible, env, genuine, personal)
    local g = genuine or c:get_genuine()
    if not eligible then
        return {text=g.text, words={}, weights={}, eligible=false, dictionary=false}
    end
    local words, weights, dictionary, p = H.parts(c, g)
    local base
    if words then
        for _,v in ipairs(weights) do
            if type(v)~="number" or v~=v or v==math.huge or v==-math.huge then return {text=g.text,words={},weights={},eligible=eligible,dictionary=dictionary} end
        end
        local n = utf8.len(g.text)
        base = p.weight / n
        -- Same-length words are normalized at their original word probability scale.
        if dictionary then base = p.weight end
        if personal then
            for i,w in ipairs(words) do words[i] = H.normalize(env,w) end
        end
    end
    return {text=H.normalize(env,g.text), base=base, words=words or {}, weights=weights or {},
        dictionary=dictionary or false, eligible=eligible}
end
local function on_commit(env, ctx)
    if env.msime_committing then return end
    env.msime_committing = true
    local ok, err = pcall(function()
        if ctx:get_option("msime_personal_disabled") or ctx:get_option("ascii_mode") or H.sensitive(ctx) then
            H.clear(env)
            return
        end
        -- Downstream simplifiers can render an otherwise Chinese genuine phrase
        -- as emoji or mixed text. Only the actual committed text defines a run.
        local committed = ctx:get_commit_text()
        if not H.han(committed) or blocked.contains(env.msime_blocked_fragments, committed) then H.clear(env); return end
        local words, counts, rendered = {}, {}, {}
        for _, seg in ipairs(ctx.composition:toSegmentation():get_segments()) do
            local c = seg:get_selected_candidate()
            if not c or not H.han(c.text) then H.clear(env); return end
            local parts, _, dictionary = H.parts(c)
            if not parts then H.clear(env); return end
            rendered[#rendered+1] = c.text
            for _,w in ipairs(parts) do
                words[#words+1], counts[#counts+1] = H.normalize(env,w), dictionary and 2 or 1
            end
        end
        if #words == 0 or #words > 64 or table.concat(rendered) ~= ctx:get_commit_text() then H.clear(env); return end
        local normalized = table.concat(words)
        local fragments = env.msime_blocked_fragments
        if blocked.contains(fragments, normalized) then H.clear(env); return end
        local a,b = H.context(env)
        if blocked.crosses_boundary(fragments, a .. b, normalized) then a,b = "","" end
        local accepted, status
        do
            local _ <close> = env.msime_trace and env.msime_trace.history_record()
            accepted, status = env.msime_native.history_record(env.msime_history, a,b,words,counts)
        end
        if not accepted then ctx:set_property("msime_history_status",status or "record-failed"); H.clear(env); return end
        for _,w in ipairs(words) do a,b=b,w end
        env.msime_chain = {a=a,b=b,at=now()}
        env.msime_just_committed=true
        -- An actual commit, not a display refresh, invalidates a pending model request.
        if env.msime_cancel then env.msime_cancel(env) end
    end)
    env.msime_committing = false
    if not ok then H.clear(env); log.warning("msime: personal commit bypassed: " .. tostring(err)) end
end
function H.attach(env)
    H.clear(env)
    env.msime_blocked_fragments = env.msime_blocked_fragments or blocked.load(env.engine.schema.config)
    next_id = next_id + 1
    env.msime_instance_id = tostring(next_id)
    instances[env.msime_instance_id] = env
    local ctx=env.engine.context
    ctx:set_property("msime_instance",env.msime_instance_id)
    if env.msime_history and ctx.commit_notifier then
        env.msime_connections[#env.msime_connections+1] = ctx.commit_notifier:connect(function(c) on_commit(env,c) end)
    end
end
function H.detach(env) instances[env.msime_instance_id] = nil end
H.processor = {}
function H.processor.func(key, env)
    -- The keydown can commit and empty the composition. Its release must
    -- not turn a valid selection into a second, literal digit or space.
    if key:release() then return 2 end
    local ctx=env.engine.context
    local instance=instances[ctx:get_property("msime_instance")]
    if instance then
        local code=key.keycode
        if code >= 0xffe1 and code <= 0xffee then return 2 end
        -- With no composition, these printable keys pass directly to the client.
        -- Keep letters: they may begin the next Chinese spelling. During a
        -- composition, digits and space still select/commit Chinese candidates.
        local idle_literal = ctx.input == "" and code >= 0x20 and code <= 0x7e
            and not ((code >= 0x61 and code <= 0x7a) or (code >= 0x41 and code <= 0x5a))
        local idle_tab = ctx.input == "" and (code == 0xff09 or code == 0xfe20)
        if code==0xff1b or code==0xff08 or code==0xffff or code==0xff0d or code==0xff8d
            or (code>=0xff50 and code<=0xff58) or (ctx.input=="" and code>=0xffaa and code<=0xffb9)
            or idle_literal or idle_tab or (key:ctrl() or key:alt() or key:super()) then H.clear(instance);ctx:set_property("msime_observed_boundary",tostring(code)) end
    end
    return 2 -- Observe only. Preserve Moran's key handling and capitalization.
end
return H
