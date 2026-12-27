# Optional MSIME timing bridge

Build from the repository root on x64 Windows with MSYS2 UCRT64 GCC.

~~~powershell
New-Item -ItemType Directory -Force msime/target/trace/lua | Out-Null
g++ -std=c++17 -O2 -static -shared -Iinclude msime/trace/WeaselLuaTrace.cpp -o msime/target/trace/lua/msime_trace_v1.dll
if ($LASTEXITCODE) { throw "Lua trace build failed" }
Copy-Item msime/lua/msime_filter.lua msime/target/trace/lua/msime_filter_v3.lua
Copy-Item msime/lua/msime_history_v3.lua msime/target/trace/lua/
uv run --offline --no-project python msime/tests/check_trace.py path/to/rime.dll
~~~

The three staged files go in an isolated v3 test profile's `lua` directory. Keep the existing Rust module and models. The default MSIME release omits the optional DLL. Lua 5.4 guards are inactive when the DLL is absent or the observer heartbeat expires.

The bridge exports nine fixed stages. Correlate by PID, TID and the enclosing host interval, since the DLL has its own thread-local context. `msime.scan` ends before yielding candidates. `msime.dual` covers the native call including submission and any synchronous wait. `msime.review` covers the later Lua callback. Times do not measure the background worker's inference or database write duration. `msime.history_record` measures the caller's submission time. No text, key codes or scores enter the bridge.

The test compiles a separate DLL with a unique mapping name and runs its Lua guards in a new Lua state created by the specified core. It checks all nine stages, explicit and automatic completion, error cleanup and an expired observer.
