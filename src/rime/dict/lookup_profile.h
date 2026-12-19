// Experimental per-thread, opt-in lookup timing. No live configuration changes.
#ifndef RIME_LOOKUP_PROFILE_H_
#define RIME_LOOKUP_PROFILE_H_
#include <cstddef>
namespace rime {
struct LookupProfile {
  double table_query_ms = 0, result_copy_ms = 0, sort_filter_ms = 0;
  double query_state_copy_ms = 0, query_state_push_ms = 0, query_access_ms = 0;
  size_t table_queries = 0, query_states = 0;
  size_t access_calls = 0, access_hits = 0;
};
extern thread_local LookupProfile* active_lookup_profile;
}
#endif
