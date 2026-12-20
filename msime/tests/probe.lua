-- Benchmark-only wrapper. The real filter module remains unmodified.
local M=require("production")
local init=M.init
function M.init(env)
  init(env)
  local ctx=env.engine.context
  local n=env.msime_native
  env.seed_connection=ctx.property_update_notifier:connect(function(current,key)
    if key=="preheat" then
      M.prefill(env,current)
      return
    elseif key=="sample" then
      local large=n.async_stats(env.msime_async)
      local small=n.fast_stats(env.msime_handles[1])
      current:set_property("prefilled",large.prefill_completed..","..small.prefill_completed)
      local fields={}
      for k,v in pairs(large) do fields[#fields+1]=k.."="..v end
      for k,v in pairs(small) do fields[#fields+1]="fast_"..k.."="..v end
      current:set_property("totals",table.concat(fields,","))
      current:set_property("store_version",tostring(n.history_info(env.msime_history)))
      local meta=getmetatable(env.msime_history)
      current:set_property("store_gc",type(meta and meta.__gc))
      current:set_property("limit",tostring(env.msime_context_limit))
      return
    end
    if key~="seed" then return end
    env.msime_context_limit=nil -- Independent test case with its own history.
    local history=current.commit_history
    history:clear()
    local s=current:get_property(key):match("^[0-9]+:(.*)$")
    for part in s:gmatch("[^|]+") do history:push("phrase",part) end
  end)
  if not n then return end
  -- Do not install per-session hooks on shared tables twice.
  local copy={}
  for k,v in pairs(n) do copy[k]=v end
  env.msime_native=copy
  local dual=env.engine.schema.config:get_bool("msime/dual")
  if n.dual_best_v3 and dual then
    ctx:set_property("unified","yes")
    copy.history_record=function(handle,a,b,...)
      ctx:set_property("record_previous",b)
      return n.history_record(handle,a,b,...)
    end
    copy.prefill=function(a,b,text)
      ctx:set_property("warmed_text",text or "")
      return n.prefill(a,b,text)
    end
    copy.dual_best_v3=function(handle,context,texts,...)
      local i,status,ms,j,why,quick,margin,delay=n.dual_best_v3(handle,context,texts,...)
      local both=why and why~="bypass"
      if both and ctx:get_property("force_second")=="yes"
          and texts[1]=="台湾" and texts[2]=="太晚" then
        j,why=2,"scored"
      end
      local function record(tag,index,reason,time)
        ctx:set_property(tag.."_index",tostring(index or 1))
        ctx:set_property(tag.."_status",tostring(reason))
        ctx:set_property(tag.."_ms",tostring(time))
        ctx:set_property(tag.."_pick",texts[index or 1] or "")
      end
      record("large",i,status,ms)
      if both then
        ctx:set_property("same_pool","yes")
        record("small",j,why,quick)
      end
      ctx:set_property("calls",(ctx:get_property("calls") or "")..(both and "LS" or "L"))
      ctx:set_property("original",texts[1] or "")
      ctx:set_property("observed",context)
      ctx:set_property("backend","dual_best_v3")
      ctx:set_property("pick",texts[i or j or 1] or "")
      local out={}
      for k,v in pairs(n.async_stats(handle)) do out[#out+1]=k.."="..tostring(v) end
      ctx:set_property("stats",table.concat(out,","))
      return i,status,ms,j,why,quick,margin,delay
    end
  end
  local pool, prior
  for _,name in ipairs({"async_best_v2","best_v2"}) do
    local f=n[name]
    if f then copy[name]=function(handle,context,texts,...)
      local idx,status,ms=f(handle,context,texts,...)
      if dual then
        local primary=name=="async_best_v2"
        local tag=primary and "large" or "small"
        -- Outside measured replays, provoke a visible early mistake. The
        -- real large model must explicitly restore the original first item.
        if not primary and ctx:get_property("force_second")=="yes"
          and texts[1]=="台湾" and texts[2]=="太晚" then
          idx,status=2,"scored"
        end
        local order=ctx:get_property("calls") or ""
        local candidates=table.concat(texts,"\0")
        if primary then
          pool,prior=candidates,context
          ctx:set_property("original",texts[1] or "")
        elseif order=="L" then
          ctx:set_property("same_pool",(pool==candidates and prior==context) and "yes" or "no")
        end
        ctx:set_property("calls",order..(primary and "L" or "S"))
        ctx:set_property(tag.."_index",tostring(idx or 1))
        ctx:set_property(tag.."_status",tostring(status))
        ctx:set_property(tag.."_ms",tostring(ms))
        ctx:set_property(tag.."_pick",texts[idx or 1] or "")
      end
      ctx:set_property("observed",context)
      ctx:set_property("backend",name)
      ctx:set_property("pick",texts[idx or 1] or "")
      if name=="async_best_v2" and n.async_stats then
        local stats=n.async_stats(handle)
        if type(stats)=="table" then
          local out={}
          for k,v in pairs(stats) do out[#out+1]=k.."="..tostring(v) end
          ctx:set_property("stats",table.concat(out,","))
        end
      end
      return idx,status,ms
    end end
  end
end
local fini=M.fini
function M.fini(env)
  if env.seed_connection then env.seed_connection:disconnect() end
  fini(env)
end
return M
