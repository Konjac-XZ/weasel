//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_FOLDED_INDEX_H_
#define RIME_FOLDED_INDEX_H_

#include <variant>
#include <boost/algorithm/string/trim.hpp>
#include <rime/dict/user_db.h>

namespace rime {

// One transient index per open Db. All access follows the database's existing
// serialization rules. Entries are snapshots of committed records only.
class FoldedIndex {
 public:
  class Record {
   public:
    explicit Record(const string& packed) : value_(packed) {}

    // Parsing is expensive for broad prefixes. Do it only on first use, and
    // cache failures and tombstones too. Dynamic weights still use the current
    // committed clock, never a cached score.
    const UserDbValue* Decode() const {
      if (auto* packed = std::get_if<string>(&value_)) {
        UserDbValue decoded;
        if (decoded.Unpack(*packed) && decoded.commits >= 0)
          value_ = decoded;
        else
          value_ = std::monostate{};
      }
      return std::get_if<UserDbValue>(&value_);
    }

   private:
    mutable std::variant<string, UserDbValue, std::monostate> value_;
  };

  // A fresh QueryAll() visits original keys in byte order. Use that order to
  // break folded-code ties even when writes arrive in a different order.
  using Entries = map<pair<string, string>, Record>;

  static string Fold(string code) {
    for (char& c : code)
      if (c >= 'A' && c <= 'Z')
        c += 'a' - 'A';
    return code;
  }

  void Apply(const string& key, const string* value) {
    const auto tab = key.find('\t');
    if (tab == string::npos)
      return;
    string code = key.substr(0, tab);
    boost::trim_right(code);
    auto id = make_pair(Fold(std::move(code)), key);
    if (value) {
      // QueryAll tends to arrive in folded order. A misplaced hint (mixed
      // case, later mutations) falls back to the ordinary ordered insertion.
      entries_.insert_or_assign(entries_.end(), std::move(id), Record(*value));
    } else {
      entries_.erase(id);
    }
  }

  const Entries& entries() const { return entries_; }

 private:
  Entries entries_;
};

}  // namespace rime

#endif  // RIME_FOLDED_INDEX_H_
