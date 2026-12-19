-- Isolated replay schema only. Seed through the same shared Memory API that
-- an English input processor uses. Never load an existing user DB snapshot.
local M = {}

function M.init(env)
  env.memory = Memory(env.engine, env.engine.schema, "english")
end

function M.fini(env)
  env.memory:disconnect()
end

function M.func(key, env)
  if key.keycode ~= 0xffc8 then return 2 end
  local n = 0
  env.memory:start_session()
  for line in io.lines(rime_api.get_user_data_dir() .. "/seed.tsv") do
    local code, text, count = line:match("^([^\t]+)\t([^\t]+)\t(%d+)$")
    local entry = DictEntry()
    entry.text, entry.custom_code = text, code .. " "
    assert(env.memory:update_userdict(entry, tonumber(count), ""))
    n = n + 1
  end
  env.memory:finish_session()
  -- Keep only the translator's delete observer in the cross-version test.
  -- english_api_smoke separately checks concurrent native and Lua observers.
  env.memory:disconnect()
  env.engine.context:set_property("seeded", tostring(n))
  return 1
end

return M
