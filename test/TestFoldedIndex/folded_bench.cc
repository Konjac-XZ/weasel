#include <algorithm>
#include <iomanip>
#include "fixture.h"

namespace folded_test {
using Samples = vector<double>;

template <class F>
double Time(F run) {
  auto start = Clock::now();
  run();
  return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

void Report(const char* name, Samples values) {
  std::sort(values.begin(), values.end());
  std::cout << name << " n=" << values.size()
            << " p50_us=" << values[values.size() / 2]
            << " p95_us=" << values[values.size() * 95 / 100] << "\n";
}

template <class Backend>
void Benchmark(an<CountingDb<Backend>> db) {
  UserDictionary reader("reader", db), writer("writer", db);
  Check(reader.Load() && writer.Load(), "load both dictionaries");
  writer.NewTransaction();
  for (int i = 0; i < 50000; ++i) {
    const string code = char('A' + i % 26) + std::to_string(i);
    Check(db->Update(code + " \t" + code, "c=2 d=1.25 t=1"), "seed history");
  }
  Check(db->MetaUpdate("/tick", "50000"), "set clock");
  writer.CommitPendingTransaction();
  Check(db->scans == 0, "index built before first folded query");
  const auto query = [&](const string& prefix, bool predictive, size_t count) {
    UserDictEntryIterator found;
    Check(reader.LookupWordsFolded(&found, prefix, predictive) == count,
          "unexpected number of matches");
  };
  Samples cold;
  cold.push_back(Time([&] { query("zrare", true, 0); }));
  query("a", true, 1924);
  DictEntry word;
  word.custom_code = "ZRare ";
  word.text = "ZRare";
  Samples prefix, exact, write, post, both;
  for (int i = 0; i < 100; ++i) {
    prefix.push_back(Time([&] { query("a", true, 1924); }));
    exact.push_back(Time([&] { query("a", false, 0); }));
    write.push_back(Time([&] {
      writer.NewTransaction();
      Check(writer.UpdateEntry(word, 1), "append learned entry");
      writer.CommitPendingTransaction();
    }));
    post.push_back(Time([&] { query("zrare", true, 1); }));
    both.push_back(write.back() + post.back());
  }
  Report("broad_prefix", prefix);
  Report("exact_only", exact);
  Report("learn", write);
  Report("first_lookup_after_learning", post);
  Report("learn_plus_lookup", both);
  std::cout << "full_scans=" << db->scans << "\n";
  for (int i = 1; i < 15; ++i) {
    Check(db->Close() && db->Open(), "reopen benchmark DB");
    cold.push_back(Time([&] { query("zrare", true, 1); }));
  }
  Report("cold_index", cold);
}
}  // namespace folded_test

int main() try {
  using namespace folded_test;
  std::cout << std::fixed << std::setprecision(3) << "LevelDb\n";
  Run<LevelDb>("bench.userdb", Benchmark<LevelDb>);
  std::cout << "TextDb\n";
  Run<TextDb>("bench.userdb.txt", Benchmark<TextDb>);
} catch (const std::exception& ex) {
  std::cerr << ex.what() << "\n";
  return 1;
}
