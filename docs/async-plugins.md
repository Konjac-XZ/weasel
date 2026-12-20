# Asynchronous candidate updates

The asynchronous host interface works with librime **1.17.0**, commit
`33e78140250125871856cdc5b42ddc6a5fcd3cd4`, used by
`get-rime.ps1 -use dev` and CI's prebuilt packages. The source submodule
and the Moran dual-model build use `f0157c12f073d83dda41ffa322fd49491942575a`,
which also fixes duplicate dictionary deletions with multiple observers.
The completion API is implemented in Weasel and has no model dependency.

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
Refreshes are coalesced per session/revision. A batch of completions and
refreshes shares one posted wakeup. The queue clears its signalled flag when
it takes the batch, so a worker posting during a callback signals the next
batch. If the busy server cannot arm its timer, it reposts the signal. A
failed repost leaves the next producer free to wake the queue. An unknown,
destroyed, unfocused or superseded session cannot repaint another client's
candidate window.

The candidate window belongs to the TSF client. Updated clients advertise a
message-only window in `session.notification_window`. The server posts a
session-scoped wakeup; the client verifies focus and session identity, requests
a TSF edit session, and **then** pulls current state with
`WEASEL_IPC_REFRESH_CONTEXT`. That read does not consume commits. It updates
inline preedit under the granted edit cookie and updates both the candidate
window and TSF UI-element data. Windows messages contain no pointers or
candidate snapshots and work between 32-bit and 64-bit processes.
Pending normal edits take precedence. The client copies each ordinary key
reply before giving control back to TSF. The next pipe transaction can
therefore reuse the buffer safely. If a write grant for the same context
overtakes an earlier grant, the client consumes the replies in input order
through the granted key. Each commit is applied at most once. Dropping a
pending request cancels its unconsumed reply.

A refresh that arrives before the first key establishes composing state is
retained. Completing or cancelling the last ordinary edit posts one resume
message, with no timer polling while a normal edit is outstanding. TSF may
deny a refresh lock or release the request before granting it. The client
retries those failures after 10, 20 and 40 ms, then waits for a new
notification. Candidate refresh does not require a local TSF composition:
non-inline hosts may terminate its empty text while Rime remains composing.
While holding a granted edit cookie, normal and async response handlers apply
composition start/end, committed text, inline preedit and positioning directly.
They do not enqueue child edits whose stale snapshots could run after a newer
async candidate refresh.
Focus loss, explicit composition clearing, session replacement and deactivation
invalidate outstanding replies, pending pulls and retry messages. A one-shot
timer on the TSF notification window handles delayed server reconnection. The
client checks that the edit context remains current across reentrant host
callbacks, even if focus returns to the same context pointer or the server
reuses a numeric session ID. The notification window and its window class are
destroyed and unregistered on deactivation. Candidate callbacks hold a
reference to the service only while it is active. Releasing the last service
object leaves one module reference per process. This keeps the exception
filter and candidate window procedure valid for the host application's
lifetime. Relaunch the application to load an updated TSF DLL.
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

Unchanged key presses and releases preserve the ticket, including modifier
keys. If a key re-runs a plugin (as with `chord_composer` on release), the first
capture advances the generation before returning its new ticket. Otherwise
Weasel invalidates old work when input, caret, selection, menu position,
options or committed text change. Key dispatch and completion application
are serialized, so no expired result can apply during the key response.

Frontend selection, highlighting and paging follow the same rule as keys.
Highlighting the current item and trying to go back from the first page
preserve the outstanding ticket. Commit, clear and option commands invalidate
old work before calling librime. An option change may re-run translation before
emitting its notification. Plugins must also compare their own option
dependencies before applying results. Schema changes, focus loss, session
removal and maintenance invalidate tickets. Closing a session does not
immediately release its client ID for reuse.

The transient Context property `_weasel_input_boundary` signals `focus` on
focus loss, implicit session switches, TSF document changes, confirmed
selection moves outside an active composition and an external selection
change after a commit. It signals
`edit` for unhandled navigation, editing commands and printable passthrough
including numeric keypad input. Ordinary spaces can continue a text run.
Listen for each property update, even when the value repeats, to cancel
obsolete work and reset plugin-local context. Weasel leaves librime's commit
history intact. A new filter instance must also establish its own history
boundary because applying a schema can reuse the existing Context. With
the scheme menu open, Weasel invalidates the ticket
immediately and delivers the focus boundary when the input scheme returns.

The TSF client reports a document change within the same thread using
`WEASEL_IPC_FOCUS_OUT` with `wParam = kDocumentChanged`. This resets the
ticket and plugin context while preserving keyboard focus and the existing
composition. Repeated focus on the same document sends no extra request.
When idle after a commit, the sink uses
[`InWriteSession`](https://learn.microsoft.com/en-us/windows/win32/api/msctf/nf-msctf-itfcontext-inwritesession)
in [`OnEndEdit`](https://learn.microsoft.com/en-us/windows/win32/api/msctf/nf-msctf-itftexteditsink-onendedit)
to ignore the IME's own selection changes. An external selection change
invalidates the committed context once, without reading document text.
Late layout messages cannot claim focus. Applications retaining a previous
TSF DLL need to reopen to report this additional boundary. An edit that
produces no observable key, focus, document or selection change remains outside this
mechanism.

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
finalization. The queue holds at most 256 completions awaiting application.
When full, it can move up to 256 expired results to a separate bounded batch
for disposal at the next dispatch or shutdown. This frees capacity after an
input change without running plugin callbacks on workers or under a notification
lock. A saturated queue or a failed initial wakeup returns `False`.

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
`fallback:a` to `async:a` without another key. It also checks modifier keys,
key-up, rapid input, chord-release retranslation, document and in-menu edits,
frontend option retranslation, cross-session global option synchronization,
accepted-then-stale results, focus loss with the scheme menu open, late layout
messages from live and closed clients, session destruction, late posts,
maintenance/reinitialization, coalescing, feedback suppression and disposal.
The queue tests cover saturation, concurrent workers during draining and
shutdown, failed wakeups, and exactly-once disposal. A private message-mode
pipe exercises the production receive buffer with delayed and reordered
key replies, including bodyless and truncated messages.
All Rime configuration/dictionaries/logs are placed in the test build directory;
no installed input method or personal Rime data is used.

The second test, `tsf-edits`, links the real TSF edit-session, document,
text and key-event handlers to a fake COM host and an in-memory IPC peer.
It drives the message-only window, delayed and synchronous grants,
cancellation, repeated key tests, focus reentry, same-thread document changes,
partial notification subscriptions, caret exits from active compositions
and bounded retries. `tsf-candidate-list` exercises string ownership and
synchronous reentry while the host starts, updates or ends an integrated UI.
`tsf-compartment` checks disabled and empty contexts and COM value handling.

Build the matching `WeaselTSF` project and configure CMake with
`-DWEASEL_TEST_TSF_MODULE=ON` to include `tsf-lifetime`. The test loads the
local DLL directly without registration. It creates and releases 256 TSF
instances, including 128 partial activations and 64 reentrant stops, and
checks that only the process-level module reference survives. These headless
tests do not verify an installed application's own COM scheduling, UIPI
restrictions, UI-less candidate integration or on-screen positioning.

To compare queue overhead across builds, run the optional benchmark on the
same machine and architecture.

```powershell
cmake --build build/TestAsyncUI --config Release --target AsyncQueueBenchmark
build/TestAsyncUI/Release/AsyncQueueBenchmark.exe
```

It reports the wakeup count and median and 95th-percentile microseconds per
burst, including delivery of all Windows thread messages. It excludes plugin
inference, IPC, application scheduling and rendering.
