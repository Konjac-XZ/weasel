#include <rime/gear/poet.h>
#include <rime/dict/vocabulary.h>
#include <rime/gear/grammar.h>
#include <cmath>
#include <iostream>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <utf8.h>

using namespace rime;
// Sentence is an internal, unexported class. Use its production Extend
// implementation here so the separately linked Poet can create real sentences.
void rime::Sentence::Extend(const DictEntry& another, size_t end_pos, double new_weight) {
  entry_->weight = new_weight;
  entry_->text.append(another.text);
  entry_->code.insert(entry_->code.end(), another.code.begin(), another.code.end());
  components_.push_back(another);
  word_lengths_.push_back(end_pos - end());
  set_end(end_pos);
}
class TestGrammar : public Grammar {
 public:
  explicit TestGrammar(Config*) {}
  double Query(const string& context, const string& word, bool rear) override {
    unsigned hash = rear ? 19 : 7;
    for (unsigned char c : context + "/" + word) hash = hash * 31 + c;
    return static_cast<double>(hash % 10000) / 333.0 - 15;
  }
};
// Exhaustive oracle on small DAGs, including duplicate texts, alternative
// segmentations and positive edge scores. No dictionary or corpus is used.
int main() {
  {
    // Eight equal-score choices at six positions produce 262144 paths, but
    // only 64 last-two-word states. Equal-bound prefixes must not starve all
    // completions under the default 20000 expansion budget.
    Poet poet(nullptr, nullptr);
    WordGraph graph;
    for (int pos = 0; pos < 6; ++pos) {
      for (int k = 0; k < 8; ++k) {
        auto entry = New<DictEntry>();
        entry->text = string(1, char('a' + k));
        entry->weight = 0;
        graph[pos][pos + 1].push_back(entry);
      }
    }
    SentenceSearchOptions options;
    options.packed_search = true;
    options.entry_scale = 0.75;
    options.grammar_scale = 0;
    options.word_bonus = -2;
    auto result = poet.MakeSentences(graph, 6, "", 5, 1.0, options);
    std::set<string> seen;
    if (result.size() != 5) throw std::runtime_error("flat-score completion starvation");
    for (const auto& sentence : result)
      if (sentence->end() != 6 || sentence->weight() != -12 ||
          !seen.insert(sentence->text()).second)
        throw std::runtime_error("incorrect flat-score completion");
    std::cout << "Flat-score completion regression passed\n";
  }
  for (const auto& spec : vector<std::pair<int,double>>{{8,-0.1},{38,0.0}}) {
    Poet poet(nullptr, nullptr);
    WordGraph graph;
    for (int pos = 0; pos < spec.first; ++pos) {
      for (int k = 0; k < 8; ++k) {
        auto entry = New<DictEntry>();
        entry->text = string(1, char('a' + k));
        entry->weight = spec.second;
        graph[pos][pos + 1].push_back(entry);
      }
    }
    SentenceSearchOptions options;
    options.packed_search = true;
    options.entry_scale = 0.75;
    options.word_bonus = -2;
    auto result = poet.MakeSentences(graph, spec.first, "", 5, 1.0, options);
    std::set<string> seen;
    if (result.size() != 5) throw std::runtime_error("floating-bound completion starvation");
    for (const auto& sentence : result)
      if (sentence->end() != spec.first || !std::isfinite(sentence->weight()) ||
          !seen.insert(sentence->text()).second)
        throw std::runtime_error("incorrect floating-bound completion");
    std::cout << "Floating flat-score regression length " << spec.first << " passed\n";
  }
  std::mt19937 rng(20261023);
  for (int with_grammar = 0; with_grammar < 2; ++with_grammar) {
  if (with_grammar) Registry::instance().Register("grammar", new Component<TestGrammar>);
  Poet poet(nullptr, nullptr);
  TestGrammar grammar(nullptr);
  for (int trial = 0; trial < 100; ++trial) {
    SentenceSearchOptions options;
    options.packed_search = true;
    options.state_budget = 4096;
    options.pool_budget = 8;
    options.expansion_budget = 1000000;
    options.character_context = trial % 2 == 0;
    options.entry_scale = trial % 3 == 0 ? 0.7 : 1.0;
    options.grammar_scale = trial % 4 == 0 ? 1.3 : 1.0;
    options.word_bonus = trial % 5 == 0 ? 1.5 : 0.0;
    WordGraph graph;
    const int length = 5;
    for (int start = 0; start < length; ++start)
      for (int end = start + 1; end <= (std::min)(length, start + 2); ++end)
        for (int k = 0; k < 3; ++k) {
          auto entry = New<DictEntry>();
          const vector<string> alphabet = trial % 3 ? vector<string>{"甲", "乙", "丙"} : vector<string>{"a", "b", "c"};
          string symbol = alphabet[rng() % 3];
          for (int n = 0; n < end - start; ++n) entry->text += symbol;
          entry->weight = static_cast<double>(rng() % 4000) / 100.0 - 10;
          graph[start][end].push_back(entry);
        }
    std::map<string, double> oracle;
    std::function<void(int, string, double, string, string)> visit = [&](int pos, string text, double score, string previous, string last) {
      if (pos == length) {
        auto it = oracle.find(text);
        if (it == oracle.end() || it->second < score) oracle[text] = score;
        return;
      }
      string context = pos == 0 ? "prior" : previous + last;
      if (options.character_context) {
        string prefix = "prior" + text;
        const char* p = prefix.c_str() + prefix.size();
        for (int n = 0; p != prefix.c_str() && n < 3; ++n) utf8::unchecked::prior(p);
        context = string(p);
      }
      for (const auto& ev : graph[pos]) for (const auto& entry : ev.second) {
        double gram = Grammar::Evaluate(context, entry->text, entry->weight,
          ev.first == length, with_grammar ? &grammar : nullptr) - entry->weight;
        visit(ev.first, text + entry->text, score + options.entry_scale * entry->weight +
          options.grammar_scale * gram + options.word_bonus, last, entry->text);
      }
    };
    visit(0, "", 0, "", "");
    vector<std::pair<string, double>> expected(oracle.begin(), oracle.end());
    std::sort(expected.begin(), expected.end(), [](auto& a, auto& b) {return a.second > b.second;});
    auto result = poet.MakeSentences(graph, length, "prior", 8, 1e9, options);
    if (result.size() != 8) throw std::runtime_error("missing outputs");
    std::set<string> seen;
    for (size_t i = 0; i < result.size(); ++i) {
      if (!seen.insert(result[i]->text()).second ||
          fabs(result[i]->weight() - expected[i].second) > 1e-8 ||
          fabs(result[i]->weight() - oracle.at(result[i]->text())) > 1e-8 ||
          result[i]->end() != length)
        throw std::runtime_error("K-best disagrees with exhaustive search");
      if (fabs(poet.ReferenceScore(graph, length, "prior", expected[i].first, options) - expected[i].second) > 1e-8)
        throw std::runtime_error("reference oracle disagrees with exhaustive search");
    }
    options.expansion_budget = 1;
    if (!poet.MakeSentences(graph, length, "", 8, 1e9, options).empty())
      throw std::runtime_error("expansion cap ignored");
    if (std::isfinite(poet.ReferenceScore(graph, length, "prior", "zzzzz")))
      throw std::runtime_error("unreachable reference reported reachable");
  }
  }
  std::cout << "200 exhaustive DAG comparisons: UTF-8, character context, calibrated scores, target oracle and budget checks passed\n";
}
