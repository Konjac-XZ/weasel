//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <gtest/gtest.h>
#include <random>
#include <rime/gear/adaptive_table_translation.h>

using namespace rime;

TEST(AdaptiveTableTranslationTest, StableRankingAndCompleteStaticTail) {
  std::mt19937 rng(20261219);
  for (size_t count : {0, 1, 8, 97, 4096}) {
    SCOPED_TRACE(count);
    DictEntryList entries;
    for (size_t i = 0; i < count; ++i) {
      auto e = New<DictEntry>();
      e->weight = -double(rng() % 7);
      e->remaining_code_length = rng() % 4;
      e->text = (i % 2 ? "Text" : "text") + std::to_string(rng() % 1100);
      e->custom_code = "OriginalKey" + std::to_string(i) + " ";
      e->comment = "~suffix";
      entries.push_back(e);
    }
    auto expected = entries;
    std::stable_sort(expected.begin(), expected.end(),
                     [](const auto& a, const auto& b) {
                       if (a->weight != b->weight)
                         return a->weight > b->weight;
                       return !a->remaining_code_length &&
                              b->remaining_code_length;
                     });
    auto tail = New<FifoTranslation>();
    if (!entries.empty())
      tail->Append(New<SimpleCandidate>("table", 3, 6, entries[0]->text));
    for (int i = 0; i < 123; ++i)
      tail->Append(New<SimpleCandidate>("table", 3, 6,
                                        "static" + std::to_string(i / 2)));
    AdaptiveTableTranslation t(std::move(entries), tail, nullptr, 3, "TeX", 1);
    if (count > 1) {
      // Only the first Phrase should have been materialized.
      EXPECT_EQ("~suffix", expected[1]->comment);
      EXPECT_TRUE(expected[1]->preedit.empty());
    }
    set<string> seen;
    for (const auto& e : expected) {
      if (!seen.insert(e->text).second)
        continue;
      auto p = As<Phrase>(t.Peek());
      ASSERT_TRUE(p);
      EXPECT_EQ(p, t.Peek());
      EXPECT_EQ(&p->entry(), e.get());
      EXPECT_EQ(e->remaining_code_length ? "completion" : "user_table",
                p->type());
      EXPECT_EQ(3u, p->start());
      EXPECT_EQ(6u, p->end());
      EXPECT_EQ("TeX", p->preedit());
      EXPECT_TRUE(p->comment().empty());
      EXPECT_EQ(1.5 + std::exp(e->weight), p->quality());
      ASSERT_TRUE(t.Next());
    }
    for (int i = 0; i < 62; ++i) {
      ASSERT_TRUE(t.Peek());
      EXPECT_EQ("static" + std::to_string(i), t.Peek()->text());
      EXPECT_EQ(i != 61, t.Next());
    }
    EXPECT_TRUE(t.exhausted());
    EXPECT_FALSE(t.Peek());
    EXPECT_FALSE(t.Next());
  }
}

TEST(AdaptiveTableTranslationTest, NoTail) {
  AdaptiveTableTranslation empty({}, nullptr, nullptr, 0, "", 0);
  EXPECT_TRUE(empty.exhausted());
  EXPECT_FALSE(empty.Peek());
  EXPECT_FALSE(empty.Next());
  auto entry = New<DictEntry>();
  entry->text = "Only";
  DictEntryList entries;
  entries.push_back(entry);
  AdaptiveTableTranslation t(std::move(entries), nullptr, nullptr, 0, "O", 1);
  ASSERT_TRUE(t.Peek());
  EXPECT_EQ("Only", t.Peek()->text());
  EXPECT_FALSE(t.Next());
  EXPECT_TRUE(t.exhausted());
  EXPECT_FALSE(t.Peek());
}
