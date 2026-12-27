"""Exercise the optional Lua bridge in an isolated Lua 5.4 state and ring."""
import argparse
import ctypes as ct
import mmap
from pathlib import Path
import struct
import subprocess
import tempfile
import uuid

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("core", type=Path, help="v3 rime.dll")
    args = parser.parse_args()
    # Isolate the ring from both a running observer and other automated tests.
    name = "WeaselTiming.Lua." + uuid.uuid4().hex
    parent = ROOT / "target"
    parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=parent) as tmp:
        tmp = Path(tmp)
        header = (ROOT.parent / "include/WeaselTrace.h").read_text(encoding="utf8")
        assert "WeaselTiming.Test.v1" in header
        (tmp / "WeaselTrace.h").write_text(
            header.replace("WeaselTiming.Test.v1", name), encoding="utf8")
        module = tmp / "msime_trace_v1.dll"
        subprocess.run(["g++", "-std=c++17", "-O2", "-static", "-shared",
                        "-DWEASEL_TRACE_TEST", "-I", str(tmp),
                        str(ROOT / "trace/WeaselLuaTrace.cpp"), "-o", str(module)], check=True)
        core = ct.CDLL(str(args.core.resolve()))
        ptr, text, num = ct.c_void_p, ct.c_char_p, ct.c_int

        def fn(label, result, *arguments):
            f = getattr(core, label)
            f.restype, f.argtypes = result, arguments
            return f

        state = fn("luaL_newstate", ptr)()
        assert state
        fn("luaL_openlibs", None, ptr)(state)
        try:
            script = f"""
                assert(loadfile([[{ROOT.as_posix()}/lua/msime_filter.lua]]))
                assert(loadfile([[{ROOT.as_posix()}/lua/msime_history_v3.lua]]))
                t = assert(package.loadlib([[{module.as_posix()}]], "luaopen_msime_trace_v1"))()
                for _,stage in pairs(t) do
                    local scope <close> = stage()
                    assert(scope)
                end
                do local scan <close> = t.scan(); scan(); scan() end
                assert(not pcall(function() local timer <close> = t.fast(); error("fixture") end))
                collectgarbage()
            """
            with mmap.mmap(-1, 32 + 88 * 16384, tagname="Local\\" + name) as ring:
                clock = ct.windll.kernel32.GetTickCount64
                clock.restype = ct.c_uint64
                struct.pack_into("<Q", ring, 24, clock())
                run = fn("lua_pcallk", num, ptr, num, num, num, ptr, ptr)
                load = fn("luaL_loadstring", num, ptr, text)
                if load(state, script.encode("utf8")) or run(state, 0, 0, 0, None, None):
                    raise RuntimeError(fn("lua_tolstring", text, ptr, num, ptr)(state, -1, None))
                assert struct.unpack_from("<q", ring)[0] == 11
                for i in range(1, 12):
                    start, end = struct.unpack_from("<qq", ring, 32 + i * 88 + 24)
                    assert 0 < start <= end
                # Stale observer must disable future guards even when loaded.
                struct.pack_into("<Q", ring, 24, clock() - 5000)
                assert load(state, b"local scope <close> = t.scan(); assert(scope == nil)") == 0
                assert run(state, 0, 0, 0, None, None) == 0
                assert struct.unpack_from("<q", ring)[0] == 11
        finally:
            fn("lua_close", None, ptr)(state)
        print("MSIME Lua trace: 9 stages, manual/exception cleanup and stale observer passed")


if __name__ == "__main__":
    main()
