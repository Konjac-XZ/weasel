#include <algorithm>
#include <random>
#include <type_traits>
#include <boost/algorithm/string.hpp>
#include "fixture.h"

namespace folded_test {
// The old algorithm is a useful oracle: rescan the visible database, preserving
// source order within equivalent folded codes, then evaluate native weights.
string Fold(string code) {
  for (char& c : code)
    if (c >= 'A' && c <= 'Z')
      c += 'a' - 'A';
  return code;
}

template <class Backend>
void Compare(CountingDb<Backend>* db,
             UserDictionary& dict,
             const string& input,
             bool predictive) {
  string tick;
  Check(db->MetaFetch("/tick", &tick), "missing committed clock");
  const TickCount present = std::stoul(tick) + 1;
  std::multimap<string, pair<string, string>> legacy;
  auto cursor = db->ReferenceScan();
  string key, value;
  while (cursor->GetNextRecord(&key, &value)) {
    auto tab = key.find('\t');
    if (tab == string::npos)
      continue;
    string code = key.substr(0, tab);
    boost::trim_right(code);
    legacy.emplace(Fold(code), make_pair(key, value));
  }
  UserDictEntryIterator actual;
  auto count = dict.LookupWordsFolded(&actual, input, predictive);
  const string prefix = Fold(input);
  size_t expected_count = 0;
  for (const auto& [code, raw] : legacy) {
    if (predictive ? !boost::starts_with(code, prefix) : code != prefix)
      continue;
    string full;
    auto expected = UserDictionary::CreateDictEntry(
        raw.first, raw.second, present, 1.0, input.size(), &full);
    if (!expected)
      continue;
    auto e = actual.Peek();
    Check(e && e->text == expected->text && e->custom_code == full &&
              e->weight == expected->weight &&
              e->quality_len == expected->quality_len &&
              e->commit_count == expected->commit_count &&
              e->remaining_code_length == int(code.size() - prefix.size()),
          "candidate order, original key, weight or fields differ");
    actual.Next();
    ++expected_count;
  }
  Check(actual.exhausted() && expected_count == count, "wrong number of matches");
}

template <class Backend>
void Exercise(an<CountingDb<Backend>> db) {
  constexpr bool transactional = std::is_base_of_v<Transactional, Backend>;
  UserDictionary first("first", db), second("second", db);
  Check(first.Load() && second.Load(), "load both dictionaries");
  const string value = "c=2 d=4.25 t=3";
  Check(db->MetaUpdate("/tick", "20"), "initialize clock");
  for (auto key : {"a \ta", "Alpha \tAlpha", "alpha \tALPHA", "ab \tAb",
                   "alpine \tAlpine", "éA \tÉa", "a  \tspaces"})
    Check(db->Update(key, value), "seed record");
  Check(db->scans == 0, "index allocated without folded lookup");
  if constexpr (transactional) {
    Check(db->BeginTransaction(), "first transaction");
    Check(db->Update("ALPHA \tBeta", value), "write before index exists");
    Check(db->MetaUpdate("/tick", "21"), "pending clock");
  }
  Compare(db.get(), first, "a", true);
  Compare(db.get(), second, "ALPHA", false);
  Check(first.tick() == 20 && second.tick() == 20,
        "readers missed the committed clock during a pending write");
  if constexpr (transactional)
    Check(db->CommitTransaction(), "commit pre-index write");
  for (auto prefix : {"", "a", "A", "AlPhA", "é", "É", "nonexistent"}) {
    Compare(db.get(), first, prefix, true);
    Compare(db.get(), second, prefix, false);
  }
  Check(db->scans == 1, "index not shared between dictionary instances");

  // Same-code entries inserted out of order, replacements, tombstones and
  // undeletes must invalidate the decoded value without changing the raw key.
  const string key = "ALPHA \tAAA";
  for (auto packed : {"c=1 d=2 t=3", "c=100 d=0.1 t=5", "c=-3 t=2",
                      "c=oops", "c=1 d=2 t=3"}) {
    Check(db->Update(key, packed), "replace folded value");
    Compare(db.get(), first, "alpha", false);
    Compare(db.get(), second, "A", true);
  }
  Check(db->Erase(key), "physical erase");
  Compare(db.get(), first, "alpha", true);
  Check(db->MetaUpdate("/tick", "45"), "metadata-only clock");
  Compare(db.get(), first, "A", true);
  Compare(db.get(), second, "A", true);
  Check(first.tick() == 45 && second.tick() == 45, "shared clock not refreshed");
  if constexpr (transactional) {
    const auto before = db->revision();
    Check(db->BeginTransaction() && db->CommitTransaction(), "empty commit");
    Check(db->revision() == before, "empty batch advanced revision");
    DictEntry entry;
    entry.text = "Alpha";
    entry.custom_code = "Alpha ";
    Check(first.NewTransaction() && first.UpdateEntry(entry, 1), "learn");
    Check(first.tick() == 46, "pending clock");
    Compare(db.get(), first, "al", true);
    Compare(db.get(), second, "al", true);
    Check(first.RevertRecentTransaction(), "rollback");
    Check(first.tick() == 45 && db->revision() == before, "rollback clock");
    Compare(db.get(), first, "al", true);

    Check(db->MetaUpdate("/tick", "46"), "new committed tick");
    Check(first.NewTransaction() && first.UpdateEntry(entry, 1), "pending learn");
    Compare(db.get(), first, "al", true);
    Check(first.tick() == 47, "lookup overwrote writer clock");
    Check(db->Update(key, value) && db->Erase(key) &&
              db->Update(key, "c=7 d=8.8 t=47"),
          "write-erase-write same key");
    Check(first.CommitPendingTransaction(), "commit");
    Compare(db.get(), second, "al", true);
    Check(second.tick() == 47, "committed clock");
    // A different Memory can observe its first change during a transaction.
    // Rollback leaves the revision unchanged. A subsequent direct write by
    // the reader must continue from the last committed clock.
    Check(db->MetaUpdate("/tick", "48"), "advance shared clock");
    Check(first.NewTransaction() && first.UpdateEntry(entry, 1), "pending write");
    Compare(db.get(), second, "al", true);
    Check(first.RevertRecentTransaction(), "revert pending write");
    Compare(db.get(), second, "al", true);
    Check(second.UpdateEntry(entry, 1) && second.tick() == 49,
          "reader rewound the clock after rollback");
    Compare(db.get(), first, "al", true);
    Check(first.tick() == 49, "subsequent write lost the committed clock");
  }
  std::mt19937 rng(20261219);
  for (int i = 0; i < 512; ++i) {
    if constexpr (transactional)
      Check(db->BeginTransaction(), "begin random batch");
    for (int j = 0; j < 4; ++j) {
      string k = string(rng() % 2 ? "Word" : "wOrD") +
                 std::to_string(rng() % 20) + " \t" + std::to_string(rng() % 3);
      if (rng() % 4)
        Check(db->Update(k, "c=" + std::to_string(int(rng() % 13) - 2) +
                                " d=1.25 t=" + std::to_string(i)),
              "random put");
      else
        db->Erase(k);
    }
    Check(db->MetaUpdate("/tick", std::to_string(i + 50)), "random tick");
    if constexpr (transactional) {
      Compare(db.get(), first, "W", true);
      Check(rng() % 4 ? db->CommitTransaction() : db->AbortTransaction(),
            "finish random batch");
    }
    Compare(db.get(), first, "w", true);
    Compare(db.get(), second, "Word1", bool(rng() % 2));
  }
  Check(db->scans == 1, "incremental updates triggered a full rescan");

  const path snapshot = db->file_path().parent_path() / "snapshot.userdb.txt";
  Check(db->Backup(snapshot), "snapshot");
  Check(db->Erase("a \ta"), "delete before restore");
  Check(db->Restore(snapshot), "merge snapshot");
  Compare(db.get(), second, "", true);
  if constexpr (!transactional) {
    Check(db->Update("outside \textra", value), "record outside snapshot");
    Check(db->TextDb::Restore(snapshot), "replace from snapshot");
    Compare(db.get(), first, "", true);
    Check(db->Update("saved \tentry", value), "mark restored text DB dirty");
  }
  Check(std::filesystem::remove(snapshot), "remove isolated snapshot");
  Check(db->Close(), "close before read-only");
  UserDictEntryIterator closed;
  Check(!first.LookupWordsFolded(&closed, "", true), "closed DB returned words");
  Check(db->OpenReadOnly(), "reopen read-only");
  size_t scans = db->scans;
  Check(!db->Update(key, value) && !db->Erase(key), "read-only write");
  Compare(db.get(), first, "", true);
  Compare(db.get(), second, "w", true);
  Check(db->scans == scans + 1, "did not rebuild exactly once on reopen");
  Check(db->Close() && db->Open(), "reopen writable");
  Compare(db.get(), first, "", true);

  UserDictEntryIterator filtered;
  first.LookupWordsFolded(&filtered, "", true);
  filtered.AddFilter([](an<DictEntry> e) { return e->text.size() > 1; });
  auto head = filtered.Peek();
  Check(head && filtered.Next(), "filter setup");
  auto rest = std::move(filtered).TakeEntries();
  Check(!rest.empty() && std::all_of(rest.begin(), rest.end(), [&](auto e) {
          return e != head && e->text.size() > 1;
        }), "TakeEntries ignored cursor or filter");
  std::cout << db->file_path().filename().string()
            << ": shared index, clock, restore, reopen and 512 batches passed\n";
}
}  // namespace folded_test

int main() try {
  using namespace folded_test;
  Run<LevelDb>("test.userdb", Exercise<LevelDb>);
  Run<TextDb>("test.userdb.txt", Exercise<TextDb>);
} catch (const std::exception& ex) {
  std::cerr << ex.what() << "\n";
  return 1;
}
