// C API + real Lua/English dictionary smoke, executable on both x64 and Win32.
// Arguments: isolated prepared user directory, shared data directory, log directory.
#include <rime_api.h>
#include <iostream>
#include <stdexcept>
#include <string>
static RimeApi* api;
static RimeSessionId session;
static int checks = 0;
static void check(bool ok, const char* what) {
  if (!ok) throw std::runtime_error(what);
  ++checks;
}
static std::string property(const char* name) {
  char buffer[65536] = {};
  api->get_property(session, name, buffer, sizeof(buffer));
  return buffer;
}
static std::string probe(const char* command = "") {
  api->set_property(session, "english_test_command", command);
  api->process_key(session, 0xFFC8, 0);
  return property("english_test_records");
}
static std::string first(const char* input) {
  api->clear_composition(session);
  check(api->set_input(session, input), "set_input");
  RIME_STRUCT(RimeContext, ctx);
  check(api->get_context(session, &ctx), "get_context");
  std::string text = ctx.menu.num_candidates ? ctx.menu.candidates[0].text : "";
  api->free_context(&ctx);
  return text;
}
static std::string commit() {
  RIME_STRUCT(RimeCommit, c);
  if (!api->get_commit(session, &c)) return "";
  std::string text = c.text;
  api->free_commit(&c);
  return text;
}
int main(int argc, char** argv) {
  if (argc != 4) return 2;
  api = rime_get_api();
  RIME_STRUCT(RimeTraits, traits);
  traits.user_data_dir = argv[1]; traits.shared_data_dir = argv[2];
  traits.log_dir = argv[3]; traits.min_log_level = 2;
  traits.app_name = "rime.english-native-smoke";
  api->setup(&traits); api->initialize(&traits);
  int result = 0;
  try {
    session = api->create_session(); check(session != 0, "create session");
    check(api->select_schema(session, "moran"), "select Moran");
    api->set_option(session, "msime_disabled", true);
    probe("seed|computer|computer|1");
    probe("seed|computerization|computerization|30");
    check(first("computer") == "computerization", "frequent long word beats exact short word");
    check(first("Computer") == "Computerization", "case display");
    api->process_key(session, ' ', 0);
    check(commit() == "Computerization", "normal Space selection");
    check(probe().find("computerization\t31\t") != std::string::npos, "native learning once");
    check(first("QzxvNativeWord") == "QzxvNativeWord", "unknown raw fallback");
    api->process_key(session, ' ', 0);
    check(commit() == "QzxvNativeWord", "raw Space commit");
    check(first("qzxvnative") == "QzxvNativeWord", "immediate lowercase recall without probe");
    check(probe().find("QzxvNativeWord\t1\t") != std::string::npos, "raw learned exactly once");
    check(first("QzxvNativeReturn") == "QzxvNativeReturn", "Return fixture");
    api->process_key(session, 0xFF0D, 0); commit();
    check(probe().find("QzxvNativeReturn\t") == std::string::npos, "Return not learned");
    auto completion = first("Endp");
    probe(); check(property("english_test_candidate").find("english_raw") == std::string::npos,
                   "ordinary completion suppresses raw");
    api->process_key(session, ' ', 0);
    check(commit() == completion, "normal completion selected by Space");
    check(probe().find("Endp\t") == std::string::npos, "prefix not learned");
    struct Excluded {
      const char* text;
      int key;
      int mask;
    };
    for (const auto& item : {
             Excluded{"QzxvCancelWord", 0xff1b, 0},
             Excluded{"QzxvPunctWord", '.', 0},
             Excluded{"QzxvShiftWord", ' ', 1},
             Excluded{"QzxvCtrlWord", ' ', 4},
             Excluded{"QzxvAltWord", ' ', 8},
             Excluded{"QzxvReleaseWord", ' ', 1 << 30}}) {
      check(first(item.text) == item.text, "raw exclusion fixture");
      api->process_key(session, item.key, item.mask);
      api->clear_composition(session);
      api->set_option(session, "ascii_mode", false);
      commit();
      check(probe().find(std::string(item.text) + "\t") == std::string::npos,
            "raw word learned without unmodified Space");
    }
    // Native and Lua Memory observers share one English dictionary. A menu
    // refresh in the first observer must not delete the replacement candidate.
    probe("seed|QzxvSharedFirst|qzxvsharedfirst|30");
    probe("seed|QzxvSharedSecond|qzxvsharedsecond|1");
    check(first("QzxvShared") == "QzxvSharedFirst", "shared deletion fixture");
    check(api->delete_candidate(session, 0), "delete first shared entry");
    check(first("QzxvShared") == "QzxvSharedSecond", "keep second shared entry");
    auto remaining = probe();
    check(remaining.find("QzxvSharedFirst\t") == std::string::npos &&
          remaining.find("QzxvSharedSecond\t1\t") != std::string::npos,
          "delete only the selected word");
    std::cout << "PASS " << checks << " native C API checks; pointer bits=" << sizeof(void*)*8 << '\n';
  } catch (const std::exception& e) { std::cerr << "FAIL " << e.what() << '\n'; result = 1; }
  if (session) api->destroy_session(session);
  api->finalize(); return result;
}
