//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_ADAPTIVE_TABLE_TRANSLATION_H_
#define RIME_ADAPTIVE_TABLE_TRANSLATION_H_

#include <algorithm>
#include <cmath>
#include <numeric>
#include <rime/gear/translator_commons.h>

namespace rime {

// All learned entries precede the static tail. Heap indices preserve the
// lookup order of tied entries without sorting or wrapping every match.
class AdaptiveTableTranslation : public Translation {
 public:
  AdaptiveTableTranslation(DictEntryList entries,
                           an<Translation> tail,
                           const Language* language,
                           size_t start,
                           const string& input,
                           double initial_quality)
      : entries_(std::move(entries)),
        order_(entries_.size()),
        tail_(std::move(tail)),
        language_(language),
        start_(start),
        input_(input),
        initial_quality_(initial_quality) {
    std::iota(order_.begin(), order_.end(), size_t(0));
    std::make_heap(order_.begin(), order_.end(), LowerRank{entries_});
    Advance();
  }

  an<Candidate> Peek() override { return current_; }

  bool Next() override {
    if (exhausted())
      return false;
    if (showing_tail_)
      tail_->Next();
    Advance();
    return !exhausted();
  }

 private:
  struct LowerRank {
    const DictEntryList& entries;
    bool operator()(size_t i, size_t j) const {
      const auto& a = *entries[i];
      const auto& b = *entries[j];
      if (a.weight != b.weight)
        return a.weight < b.weight;
      bool exact_a = a.remaining_code_length == 0;
      bool exact_b = b.remaining_code_length == 0;
      return exact_a != exact_b ? exact_b : i > j;
    }
  };

  void Advance() {
    while (!order_.empty()) {
      std::pop_heap(order_.begin(), order_.end(), LowerRank{entries_});
      auto entry = std::move(entries_[order_.back()]);
      order_.pop_back();
      if (!seen_.insert(entry->text).second)
        continue;
      // Keep the genuine entry (including its original code) for Memory.
      const char* type =
          entry->remaining_code_length ? "completion" : "user_table";
      auto phrase = New<Phrase>(language_, type, start_, start_ + input_.size(),
                                entry);
      phrase->set_preedit(input_);
      phrase->set_comment("");
      phrase->set_quality(initial_quality_ + 0.5 + std::exp(entry->weight));
      current_ = std::move(phrase);
      return;
    }
    showing_tail_ = true;
    while (tail_ && !tail_->exhausted()) {
      current_ = tail_->Peek();
      if (!current_)
        break;
      if (seen_.insert(current_->text()).second)
        return;
      tail_->Next();
    }
    current_.reset();
    set_exhausted(true);
  }

  DictEntryList entries_;
  vector<size_t> order_;
  an<Translation> tail_;
  const Language* language_;
  size_t start_;
  string input_;
  double initial_quality_;
  bool showing_tail_ = false;
  hash_set<string> seen_;
  an<Candidate> current_;
};

}  // namespace rime

#endif  // RIME_ADAPTIVE_TABLE_TRANSLATION_H_
