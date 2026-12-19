# Asynchronous candidate updates

Weasel uses librime **1.17.0**, commit
`33e78140250125871856cdc5b42ddc6a5fcd3cd4`. This is the newest stable upstream
release verified for this change. The source submodule, `get-rime.ps1 -use dev`
and CI's prebuilt packages use that release. Later master commits were reviewed;
they do not provide a general engine-thread completion API. No private librime
patch or model runtime is required.

## ReservedProperty compatibility

The standard frontend refresh request is a librime notification:

```text
message_type  = property
message_value = _refresh_ui=1
session_id   = the live Rime session ID
```

The key must match exactly and the value must be nonempty. As in Squirrel's
accepted protocol, a bare value or URL query payload, such as
`_refresh_ui=reason=prediction&value=1`, requests the same refresh. The payload
is opaque to Weasel. It is not a candidate list, an input revision, a request
to retranslate, or permission to mutate Context from a worker.

When already executing in serialized engine access, a plugin can use:

```cpp
ctx->set_property("_refresh_ui", "1");
```

For a notification without touching a Context, librime's C++
`Service::instance().Notify(session_id, "property", "_refresh_ui=1")` follows
the same frontend path. The plugin must keep its worker lifetime within the
librime service lifetime. `set_property`, C API `set_property`, session lookup,
Composition, Menu and Translation are **not** thread-safe worker entry points.
Repeated identical property values also notify in librime 1.17.0.

Notifications only enqueue work. The server message thread drains that work
under the same API mutex as normal pipe requests. It uses try-lock and a retry
timer: it must not block on a worker that may be waiting for Windows messages.
Refreshes are coalesced per session/revision. An unknown, destroyed, unfocused
or superseded session cannot repaint another client's candidate window.

The candidate window belongs to the TSF client. Updated clients advertise a
message-only window in `session.notification_window`. The server posts a
session-scoped wakeup; the client verifies focus and session identity, requests
a TSF edit session, and **then** pulls current state with
`WEASEL_IPC_REFRESH_CONTEXT`. That read does not consume commits. It updates
inline preedit under the granted edit cookie and updates both the candidate
window and TSF UI-element data. Windows messages contain no pointers or
candidate snapshots and work between 32-bit and 64-bit processes.
Pending normal edit sessions take precedence: the async pull is deferred until
their pipe responses have been consumed, preserving commits and key ordering.
This also preserves a notification arriving before the first key establishes
composing state. Candidate refresh does not require a local TSF composition:
non-inline hosts may terminate its empty text while Rime remains composing.
While holding a granted edit cookie, normal and async response handlers apply
composition start/end, committed text, inline preedit and positioning directly.
They do not enqueue child edits whose stale snapshots could run after a newer
async candidate refresh.
Both normal and async edit requests own context-scoped pending guards. A host
can cancel a request by releasing it; this also clears its pending count.
Late requests from an old context cannot decrement or execute against a new
context's state. The notification window and its per-instance window class are
destroyed/unregistered on deactivation, allowing safe DLL unload/reload.
The client permits only this fixed, pointer-free notification through its
window's UIPI filter, allowing an ordinary server to notify an elevated host.
Both filter setup and notification-send failures are logged.

Old TSF DLLs do not advertise this capability and must be upgraded with the
server. This change does not add asynchronous commit delivery. Completion
callbacks must only change the current candidates/composition display.

### Rolling upgrade and IPC compatibility

Applications can retain the previous TSF DLL after an installer replaces the
on-disk files. The unversioned Boost `UIStyle` archive therefore keeps the
0.17.4 field order. `vertical_right_to_left` is carried in the separate
`style_ext.vertical_right_to_left` line, enabled by the `style_ext` action.
The newer fullscreen vertical-text layout (5) is also downgraded to vertical
text (2) in the legacy archive; `style_ext.layout_type` restores it for updated
clients. Old clients only accept layout enums 0..4 and can crash on value 5.
Legacy clients ignore unknown actions, so ordinary input keeps working while
old and new clients coexist. The archived fixture in `test/TestAsyncUI/fixtures`
was generated using the original 0.17.4 header and checks both the wire layout
and the production parser.

Archive construction and extraction are both checked. Malformed, truncated or
unterminated responses return failure without partially replacing live style,
candidate, commit, configuration or status state. Rejected archives produce
debug diagnostics instead of a blocking dialog inside the host application.
This is defensive handling; it does not replace the compatible wire format.

## Safe completion handoff

`_refresh_ui` alone supplies display invalidation, not safe application of
background results. Weasel additionally exposes the optional `weasel_async`
librime custom module using the existing `RimeModule::get_api` mechanism.
Its C ABI is declared in [`WeaselAsyncApi.h`](../include/WeaselAsyncApi.h).
This small frontend extension is **not** an upstream ReservedProperty or a
standard librime API. Plugins should discover it and provide a synchronous
fallback when it is absent. Other frontends can implement the same extension,
or an eventual core API can replace this handoff without changing the worker's
model code.

In a synchronous Translator/Filter callback:

```cpp
auto rime = rime_get_api();
auto module = rime->find_module("weasel_async");
auto async = module && RIME_PROVIDED(module, get_api)
                 ? reinterpret_cast<WeaselAsyncApi*>(module->get_api())
                 : nullptr;
if (!RIME_PROVIDED(async, post)) {
  // Use the synchronous path on frontends without this optional capability.
  return;
}
RimeSessionId session = async->current_session();
uint64_t ticket = async->capture(session);
// Copy input, caret, relevant options and model context into an immutable job.
// Start or signal your own worker. Neither job nor worker contains a raw
// Context, Engine, Translation, Menu or candidate pointer.
```

After computation, the worker calls:

```cpp
if (!async->post(session, ticket, ApplyResult, DisposeResult, result)) {
  DisposeResult(result);  // Ownership did not transfer.
}
```

`ApplyResult(RimeSessionId, void*)` runs on the server message thread, inside
Weasel's serialized engine access domain, after another live-session check.
The normal IPC path still uses serialized pipe workers; the API does not
promise one permanent OS thread for every librime call. A completion may safely
lock a weak reference to the plugin's per-session state, check its own request
sequence, input/caret and dependencies, publish a completed cache entry, and
call `Context::RefreshNonConfirmedComposition()` to re-run the normal
Translator/Filter pipeline. The plugin obtains its Context through its own
live component state during this callback, not from a pointer captured by the
worker. Return `True` to request a candidate refresh. Returning `False` skips
the refresh. No fake keypress, polling inference timer or private menu mutation
is needed.

The ticket is invalidated before a new key-down, candidate selection,
highlight/page change, commit, clear, focus loss, or a frontend option change,
and by schema notifications. Frontend option writes enter the affected
session's engine scope and advance its ticket **before** calling librime:
`OnOptionUpdate` re-runs translation before emitting the option notification,
so invalidating at that notification would cancel the newly created job.
Core-internal option changes have no general frontend pre-mutation hook;
plugins must compare their captured option dependencies before applying a result.
An unchanged key-up preserves the ticket. If a release re-runs a plugin (as
with `chord_composer`), the first capture advances the generation before
returning its new ticket; a release that changes input/caret without capturing
advances afterward. Session removal and maintenance cancel tickets.
Generations never reset, so a reused librime session address cannot revive an
old ticket. An older result already in the completion queue is checked again
at dispatch and disposed without application. Capturing a ticket is only
allowed inside the current session's synchronous engine callback. Workers
cannot acquire a fresh ticket to make an old job appear current.

For every accepted `post`, `DisposeResult(void*)` runs exactly once, including
cancellation and maintenance, before plugin modules are unloaded. When `post`
returns `False`, the caller retains ownership. Callbacks must not throw, pump
messages, wait for workers, perform long inference, or commit text. Keep both
callbacks and their code loaded until pending results have been disposed.
Join workers in the plugin finalizer; workers must stop using librime after
finalization. The queue is bounded at 256 accepted completions; a full queue or
failed wakeup returns `False`.

Refresh notifications generated synchronously while applying, displaying or
reading an async refresh are suppressed to prevent feedback loops. Independent
worker notifications that arrive during a drain are retained for a later
drain. The bridge does not schedule inference, manage thread pools, debounce
jobs or choose between multiple results from the same input generation.
Pipe response transmission runs after releasing the engine lock. A client
that stops reading a response therefore cannot prevent engine finalization.
Worker-owned channel storage and a shared stopping flag keep detached response
workers from accessing the destroyed server object.
Per-plugin cancellation, cache ownership, request ordering and model-context
validity remain plugin responsibilities. If the plugin has additional mutable
dependencies, it must validate those before applying its result.

## Core and upstream boundaries

No librime core change is necessary for this Weasel implementation. Generic
session-aware completion dispatch would ultimately fit librime better: the
current core has no cross-frontend C API to post a completion to the caller's
serialized engine access domain or request retranslation there. A core version
would need lifetime/revision validation and defined callback disposal semantics.
Merely adding a frontend `_refresh_ui` handler cannot supply those semantics.

The dependency update, ReservedProperty plus TSF wakeup/pull path, and optional
completion module are separable upstream changes. The module should be
reviewed as a frontend capability proposal; it is not silently presented as a
new Rime-wide protocol. The design follows these upstream references:

- [Squirrel discussion #1124](https://github.com/rime/squirrel/issues/1124).
- [Accepted Squirrel ReservedProperty implementation #1143](https://github.com/rime/squirrel/pull/1143).
- [Weasel #1930](https://github.com/rime/weasel/pull/1930) was reviewed for its
  per-input generation/cancellation approach. Its HTTP model integration and
  apply-on-next-space behavior are not used here.
- [librime 1.17.0](https://github.com/rime/librime/releases/tag/1.17.0).

The AI-predict and chinese-ime-lm repositories are reference projects only;
neither is a Weasel runtime or test dependency. C++ plugin authors must match
their librime binary's compiler, runtime, private headers and dependency ABI;
the frontend extension itself only uses the versioned C module interface.

## Build and verification

Build Weasel normally, with the pinned prebuilt librime or the source submodule.
Server and TSF resources now include the Windows SDK's `winres.h`; neither uses
MFC resource definitions. This permits the ATL build without an extra MFC SDK.

After a Release x64 build, run the isolated model-free integration test:

```powershell
cmake -S test/TestAsyncUI -B build/TestAsyncUI -A x64 -DBOOST_ROOT="X:/path/to/boost"
cmake --build build/TestAsyncUI --config Release
ctest --test-dir build/TestAsyncUI -C Release --output-on-failure
```

For Win32 use `-A Win32 -DWEASEL_PLATFORM=Win32` and a different build directory.
The test uses production `RimeWithWeaselHandler`, librime, a minimal Translator,
real background posting, Windows message dispatch and the production response
parser. It re-runs translation and checks the first candidate changes from
`fallback:a` to `async:a` without another key. It also checks key-up, rapid
input, chord-release retranslation, frontend option retranslation, cross-session
global option synchronization, accepted-then-stale results, focus loss, session
destruction, late posts,
maintenance/reinitialization, coalescing, feedback suppression and disposal.
The same test binary exercises cancellation and context isolation of the
pending-edit guard used by TSF's normal and asynchronous edit requests.
All Rime configuration/dictionaries/logs are placed in the test build directory;
no installed input method or personal Rime data is used.

This is a headless frontend integration test. Its notification window simulates
the TSF wakeup recipient. Compiling the TSF DLL does not verify a real host's
COM edit-session scheduling, UIPI restrictions, UI-less candidate integration,
or on-screen positioning. Those require a separate installed-host smoke test.
