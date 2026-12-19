#pragma once

#include <stdint.h>
#include <rime_api.h>

// Optional frontend API, obtained through
// find_module("weasel_async")->get_api(). Capture a ticket during a synchronous
// engine callback, before starting work. Only post() may be called by a worker.
// Never pass a Context/Engine pointer. Callbacks run in Weasel's serialized
// engine access domain. They must not throw, block, pump messages, commit text,
// or hand a live Context to workers.
typedef Bool (*WeaselAsyncApply)(RimeSessionId session_id, void* result);
typedef void (*WeaselAsyncDispose)(void* result);

typedef struct weasel_async_api_t {
  int data_size;
  // Nonzero only during a synchronous callback for a live session. Use this
  // instead of deriving a RimeSessionId from a Context or Engine address.
  RimeSessionId (*current_session)(void);
  uint64_t (*capture)(RimeSessionId session_id);
  // On True, ownership transfers to Weasel: dispose is called exactly once,
  // including cancellation. On False, ownership stays with the caller.
  // apply returns True if the current candidate/context display changed.
  Bool (*post)(RimeSessionId session_id,
               uint64_t ticket,
               WeaselAsyncApply apply,
               WeaselAsyncDispose dispose,
               void* result);
} WeaselAsyncApi;
