//
// Copyright RIME Developers
// Distributed under the BSD License
//
// simplistic sentence-making
//
// 2011-10-06 GONG Chen <chen.sst@gmail.com>
//

#ifndef RIME_POET_H_
#define RIME_POET_H_

#include <rime/common.h>
#include <rime/translation.h>
#include <rime/gear/translator_commons.h>
#include <rime/gear/contextual_translation.h>

namespace rime {

using WordGraph = map<int, map<int, DictEntryList>>;

class Grammar;
class Language;
struct Line;
struct SentenceGrammarCache;

// Bounded sentence search. ScriptTranslator selects defaults for schemas that
// request multiple sentences; other callers retain the legacy defaults here.
struct SentenceSearchOptions {
  bool unique_entries = false;
  bool packed_search = false;
  int state_budget = 64;
  int pool_budget = 32;
  int expansion_budget = 20000;
  bool character_context = false;
  double entry_scale = 1.0;
  double grammar_scale = 1.0;
  double word_bonus = 0.0;
  double diversity = 0.0;
  double diversity_window = 12.0;
  bool cache_queries = false;
  bool profile = false;
  bool metrics = false;
};

class Poet {
 public:
  // Line "less", used to compare composed line of the same input range.
  using Compare = function<bool(const Line&, const Line&)>;

  static bool CompareWeight(const Line& one, const Line& other);
  static bool LeftAssociateCompare(const Line& one, const Line& other);

  Poet(const Language* language,
       Config* config,
       Compare compare = CompareWeight);
  ~Poet();

  // Read-only diagnostic oracle. Never used to select generated candidates.
  double ReferenceScore(const WordGraph& graph, size_t total_length,
                        const string& preceding_text, const string& reference,
                        const SentenceSearchOptions& options = {});
  string ReferenceDetails(const WordGraph& graph, size_t total_length,
                          const string& preceding_text, const string& reference,
                          const SentenceSearchOptions& options);
  string SentenceDetails(const Sentence& sentence, const string& preceding_text,
                         const SentenceSearchOptions& options);
  const string& search_metrics() const { return search_metrics_; }

  an<Sentence> MakeSentence(const WordGraph& graph,
                            size_t total_length,
                            const string& preceding_text);
  deque<an<Sentence>> MakeSentences(const WordGraph& graph,
                                    size_t total_length,
                                    const string& preceding_text,
                                    size_t count,
                                    double cutoff_threshold,
                                    const SentenceSearchOptions& options = {});

  template <class TranslatorT>
  an<Translation> ContextualWeighted(an<Translation> translation,
                                     const string& input,
                                     size_t start,
                                     TranslatorT* translator) {
    if (!translator->contextual_suggestions() || !grammar_) {
      return translation;
    }
    auto preceding_text = translator->GetPrecedingText(start);
    if (preceding_text.empty()) {
      return translation;
    }
    return New<ContextualTranslation>(translation, input, preceding_text,
                                      grammar_.get());
  }

 private:
  double EvaluateEdge(const string& context, const DictEntry& entry, bool rear,
                      const SentenceSearchOptions& options,
                      SentenceGrammarCache* cache = nullptr);
  vector<const DictEntry*> ReferencePath(const WordGraph& graph, size_t total_length,
      const string& preceding_text, const string& reference,
      const SentenceSearchOptions& options, double* score);
  string DescribePath(const vector<const DictEntry*>& entries,
                      const string& preceding_text, const SentenceSearchOptions& options);
  string search_metrics_ = "{}";
  deque<an<Sentence>> MakePackedSentences(const WordGraph& graph,
                                        size_t total_length,
                                        const string& preceding_text,
                                        size_t count,
                                        double cutoff_threshold,
                                        const SentenceSearchOptions& options);
  template <class Strategy>
  an<Sentence> MakeSentenceWithStrategy(const WordGraph& graph,
                                        size_t total_length,
                                        const string& preceding_text);

  const Language* language_;
  the<Grammar> grammar_;
  Compare compare_;
};

}  // namespace rime

#endif  // RIME_POET_H_
