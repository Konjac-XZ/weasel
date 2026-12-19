// Feed the same operations to two builds in separate processes. Measure only
// input through first-page retrieval, excluding serialization and deep paging.
#include <rime_api.h>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using Clock = std::chrono::steady_clock;
RimeApi* api = rime_get_api();
RimeSessionId session;

void check(bool ok, const char* message) {
  if (!ok)
    throw std::runtime_error(message);
}

// Hex-encode arbitrary UTF-8 fields so tabs and newlines round-trip in TSV.
void field(const char* text) {
  static constexpr char digits[] = "0123456789abcdef";
  std::cout.put('\t');
  if (text) {
    for (; *text; ++text) {
      unsigned char c = *text;
      std::cout.put(digits[c >> 4]);
      std::cout.put(digits[c & 15]);
    }
  }
}

void property(const char* name) {
  std::string buffer(128 * 1024, '\0');
  api->get_property(session, name, buffer.data(), buffer.size());
  check(buffer.back() == '\0', "diagnostic property truncated");
  field(buffer.c_str());
}

void snapshot(Clock::time_point start, int limit) {
  RIME_STRUCT(RimeContext, ctx);
  check(api->get_context(session, &ctx), "get_context failed");
  auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      Clock::now() - start);
  std::cout << elapsed.count();
  field(api->get_input(session));
  field(ctx.composition.preedit);
  field(ctx.commit_text_preview);
  api->free_context(&ctx);
  RimeCandidateListIterator it{};
  if (api->candidate_list_begin(session, &it)) {
    while (limit-- > 0 && api->candidate_list_next(&it)) {
      field(it.candidate.text);
      field(it.candidate.comment);
    }
    api->candidate_list_end(&it);
  }
  std::cout << '\n';
}

void replay() {
  std::string op, input;
  int limit;
  while (std::cin >> op >> limit >> input) {
    api->clear_composition(session);
    if (op == "type") {
      for (char c : input) {
        auto start = Clock::now();
        api->process_key(session, c, 0);
        snapshot(start, limit);
      }
      continue;
    }
    if (op == "seed") {
      api->process_key(session, 0xffc8, 0);
      char count[32] = {};
      check(api->get_property(session, "seeded", count, sizeof(count)) &&
                input == count,
            "missing seed records");
      continue;
    }
    if (op == "details") {
      std::string reference;
      check(bool(std::cin >> reference), "missing reference");
      api->set_property(session, "sentence_candidate_details", "");
      api->set_property(session, "sentence_reference_details", "");
      api->set_property(session, "sentence_diagnostic_reference", reference.c_str());
    }
    auto start = Clock::now();
    check(api->set_input(session, input.c_str()), "set_input failed");
    snapshot(start, limit);
    if (op == "learn") {
      check(api->process_key(session, ' ', 0), "Space failed");
      RIME_STRUCT(RimeCommit, commit);
      check(api->get_commit(session, &commit), "missing commit");
      std::cout << '0';
      field(commit.text);
      std::cout << '\n';
      api->free_commit(&commit);
    } else if (op == "delete") {
      check(api->delete_candidate(session, 0), "delete failed");
    } else if (op == "details") {
      std::cout << '0';
      property("sentence_candidate_details");
      property("sentence_reference_details");
      std::cout << '\n';
    } else if (op == "metrics") {
      std::cout << '0';
      property("sentence_search_metrics");
      std::cout << '\n';
    } else {
      check(op == "query", "unknown operation");
    }
  }
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 4)
    return 2;
  std::ios::sync_with_stdio(false);
  // Leave cin tied to cout. A paired benchmark waits for this reply before
  // sending the matching operation to the other build.
  RIME_STRUCT(RimeTraits, traits);
  traits.user_data_dir = traits.log_dir = argv[1];
  traits.shared_data_dir = argv[2];
  traits.min_log_level = 2;
  traits.app_name = "rime.candidate-replay";
  api->setup(&traits);
  api->initialize(&traits);
  int result = 0;
  try {
    session = api->create_session();
    check(session && api->select_schema(session, argv[3]), "schema unavailable");
    api->set_option(session, "msime_disabled", True);
    replay();
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    result = 1;
  }
  if (session)
    api->destroy_session(session);
  api->finalize();
  return result;
}
