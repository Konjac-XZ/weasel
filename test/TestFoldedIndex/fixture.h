#pragma once

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <rime/dict/level_db.h>
#include <rime/dict/text_db.h>
#include <rime/dict/user_dictionary.h>

namespace folded_test {
using namespace rime;
using Clock = std::chrono::steady_clock;

inline void Check(bool ok, const char* message) {
  if (!ok)
    throw std::runtime_error(message);
}

template <class Backend>
struct CountingDb : UserDbWrapper<Backend> {
  size_t scans = 0;

  explicit CountingDb(const path& storage)
      : UserDbWrapper<Backend>(storage, "folded-test") {}

  an<DbAccessor> QueryAll() override {
    ++scans;
    return Backend::QueryAll();
  }

  an<DbAccessor> ReferenceScan() { return Backend::QueryAll(); }
};

template <class Backend>
void Run(const string& name, void (*test)(an<CountingDb<Backend>>)) {
  path dir("folded-" + std::to_string(Clock::now().time_since_epoch().count()));
  Check(std::filesystem::create_directory(dir), "create isolated scratch dir");
  auto db = New<CountingDb<Backend>>(dir / name);
  Check(db->Open(), "open isolated DB");
  test(db);
  Check(db->Close(), "close isolated DB");
  Check(db->Remove(), "remove isolated DB");
  Check(std::filesystem::remove(dir), "remove scratch dir");
}
}  // namespace folded_test
