//
// Copyright RIME Developers
// Distributed under the BSD License
//
// simplistic sentence-making
//
// 2011-10-06 GONG Chen <chen.sst@gmail.com>
//
#include <algorithm>
#include <functional>
#include <limits>
#include <optional>
#include <queue>
#include <set>
#include <sstream>
#include <string_view>
#include <iomanip>
#include <utf8.h>
#include <unordered_map>
#include <unordered_set>
#include <chrono>
#include <rime/candidate.h>
#include <rime/config.h>
#include <rime/dict/vocabulary.h>
#include <rime/gear/grammar.h>
#include <rime/gear/poet.h>

namespace rime {

// internal data structure used during the sentence making process.
// the output line of the algorithm is transformed to an<Sentence>.
struct Line {
  // be sure the pointer to predecessor Line object is stable. it works since
  // pointer to values stored in std::map and std::unordered_map are stable.
  const Line* predecessor;
  // as long as the word graph lives, pointers to entries are valid.
  const DictEntry* entry;
  size_t end_pos;
  double weight;
  size_t text_hash;  // for dedup

  static const Line kEmpty;

  bool empty() const { return !predecessor && !entry; }

  string last_word() const { return entry ? entry->text : string(); }

  struct Components {
    vector<const Line*> lines;

    Components(const Line* line) {
      for (const Line* cursor = line; !cursor->empty();
           cursor = cursor->predecessor) {
        lines.push_back(cursor);
      }
    }

    decltype(lines.crbegin()) begin() const { return lines.crbegin(); }
    decltype(lines.crend()) end() const { return lines.crend(); }
  };

  Components components() const { return Components(this); }

  string context() const {
    // look back 2 words
    return empty() ? string()
           : !predecessor || predecessor->empty()
               ? last_word()
               : predecessor->last_word() + last_word();
  }

  vector<size_t> word_lengths() const {
    vector<size_t> lengths;
    size_t last_end_pos = 0;
    for (const auto* c : components()) {
      lengths.push_back(c->end_pos - last_end_pos);
      last_end_pos = c->end_pos;
    }
    return lengths;
  }
};

const Line Line::kEmpty{nullptr, nullptr, 0, 0.0, 0};

inline static Grammar* create_grammar(Config* config) {
  if (auto* grammar = Grammar::Require("grammar")) {
    return grammar->Create(config);
  }
  return nullptr;
}

Poet::Poet(const Language* language, Config* config, Compare compare)
    : language_(language),
      grammar_(create_grammar(config)),
      compare_(compare) {}

Poet::~Poet() {}

static string LastCharacters(const string& text, int count = 3) {
  auto begin = text.c_str();
  auto p = begin + text.size();
  for (int i = 0; p != begin && i < count; ++i) utf8::unchecked::prior(p);
  return string(p, begin + text.size());
}

static size_t CharacterCount(const string& text) {
  return utf8::unchecked::distance(text.begin(), text.end());
}

static string JsonText(const string& text) {
  std::ostringstream out;
  out << '"';
  for (unsigned char c : text) {
    if (c == '"' || c == '\\') out << '\\' << c;
    else if (c < 32) out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << int(c) << std::dec;
    else out << c;
  }
  out << '"';
  return out.str();
}

struct SentenceGrammarCache {
  struct Key {
    string context, word;
    bool rear;
    bool operator==(const Key& other) const {
      return rear == other.rear && context == other.context && word == other.word;
    }
  };
  struct Hash {
    size_t operator()(const Key& key) const {
      size_t h = std::hash<string>()(key.context);
      h ^= std::hash<string>()(key.word) + 0x9e3779b9 + (h << 6) + (h >> 2);
      return h ^ size_t(key.rear);
    }
  };
  std::unordered_map<Key, double, Hash> values;
  size_t hits = 0, misses = 0;
};

double Poet::EvaluateEdge(const string& context, const DictEntry& entry, bool rear,
                          const SentenceSearchOptions& options, SentenceGrammarCache* cache) {
  double grammar;
  if (cache) {
    SentenceGrammarCache::Key key{context, entry.text, rear};
    auto found = cache->values.find(key);
    double query;
    if (found != cache->values.end()) { query = found->second; ++cache->hits; }
    else {
      query = grammar_ ? grammar_->Query(context, entry.text, rear) : -13.815510557964274;
      cache->values.emplace(std::move(key), query); ++cache->misses;
    }
    // Preserve the exact original floating-point add/subtract order.
    grammar = (entry.weight + query) - entry.weight;
  } else {
    grammar = Grammar::Evaluate(context, entry.text, entry.weight, rear,
                                grammar_.get()) - entry.weight;
  }
  return options.entry_scale * entry.weight + options.grammar_scale * grammar + options.word_bonus;
}

vector<const DictEntry*> Poet::ReferencePath(const WordGraph& graph, size_t total_length,
                            const string& preceding_text, const string& reference,
                            const SentenceSearchOptions& options, double* score_out) {
  const double absent = -std::numeric_limits<double>::infinity();
  using Key = std::tuple<size_t, string, string>;
  struct Record { double score; vector<const DictEntry*> entries; };
  map<size_t, map<Key, Record>> states;
  states[0][{0, "", ""}] = Record{0, {}};
  for (const auto& sv : graph) {
    auto layer = states.find(sv.first);
    if (layer == states.end()) continue;
    for (const auto& state : layer->second) {
      auto [offset, previous, last] = state.first;
      for (const auto& ev : sv.second) {
        if (ev.first <= sv.first || ev.first > total_length ||
            (sv.first == 0 && ev.first == total_length)) continue;
        for (const auto& entry : ev.second) {
          if (reference.compare(offset, entry->text.size(), entry->text) != 0) continue;
          const size_t next = offset + entry->text.size();
          const string context = sv.first == 0
              ? (options.character_context ? LastCharacters(preceding_text) : preceding_text)
              : previous + last;
          const double score = state.second.score + EvaluateEdge(
              context, *entry, ev.first == total_length, options);
          auto& target = states[ev.first];
          Key key = options.character_context
              ? Key{next, "", LastCharacters(context + entry->text)}
              : Key{next, last, entry->text};
          auto found = target.find(key);
          if (found == target.end() || found->second.score < score) {
            auto entries = state.second.entries;
            entries.push_back(entry.get());
            target[key] = Record{score, std::move(entries)};
          }
        }
      }
    }
  }
  double best = absent;
  vector<const DictEntry*> path;
  for (const auto& state : states[total_length])
    if (std::get<0>(state.first) == reference.size() && state.second.score > best) {
      best = state.second.score;
      path = state.second.entries;
    }
  *score_out = best;
  return path;
}

double Poet::ReferenceScore(const WordGraph& graph, size_t total_length,
    const string& preceding_text, const string& reference, const SentenceSearchOptions& options) {
  double score;
  ReferencePath(graph, total_length, preceding_text, reference, options, &score);
  return score;
}

string Poet::ReferenceDetails(const WordGraph& graph, size_t total_length,
    const string& preceding_text, const string& reference, const SentenceSearchOptions& options) {
  double score;
  auto path = ReferencePath(graph, total_length, preceding_text, reference, options, &score);
  return std::isfinite(score) ? DescribePath(path, preceding_text, options) : "null";
}

string Poet::SentenceDetails(const Sentence& sentence, const string& preceding_text,
                              const SentenceSearchOptions& options) {
  vector<const DictEntry*> path;
  for (const auto& entry : sentence.components()) path.push_back(&entry);
  return DescribePath(path, preceding_text, options);
}

string Poet::DescribePath(const vector<const DictEntry*>& entries,
                          const string& preceding_text, const SentenceSearchOptions& options) {
  std::ostringstream steps, out;
  steps << std::setprecision(16);
  string previous, last, prefix = preceding_text, text;
  double entry_sum = 0, grammar_sum = 0, rear_delta = 0;
  size_t singles = 0, short_contexts = 0, defaults = 0;
  for (size_t i = 0; i < entries.size(); ++i) {
    const auto& entry = *entries[i];
    const string context = options.character_context ? LastCharacters(prefix) :
                            (i == 0 ? preceding_text : previous + last);
    bool rear = i + 1 == entries.size();
    double gram = Grammar::Evaluate(context, entry.text, entry.weight, rear, grammar_.get()) - entry.weight;
    double no_rear = rear ? Grammar::Evaluate(context, entry.text, entry.weight, false, grammar_.get()) - entry.weight : gram;
    bool short_context = CharacterCount(context) < (std::min)(size_t(3), CharacterCount(prefix));
    short_contexts += short_context;
    singles += CharacterCount(entry.text) == 1;
    defaults += fabs(gram + 12.0) < 1e-8;
    entry_sum += entry.weight; grammar_sum += gram; rear_delta += gram - no_rear;
    if (i) steps << ',';
    steps << "{\"word\":" << JsonText(entry.text) << ",\"context\":" << JsonText(context)
          << ",\"entry\":" << entry.weight << ",\"grammar\":" << gram
          << ",\"rear_delta\":" << gram - no_rear
          << ",\"short_context\":" << (short_context ? "true" : "false") << '}';
    previous = last; last = entry.text; prefix += entry.text; text += entry.text;
  }
  double score = options.entry_scale * entry_sum + options.grammar_scale * grammar_sum + options.word_bonus * entries.size();
  out << std::setprecision(16) << "{\"text\":" << JsonText(text)
      << ",\"score\":" << score << ",\"entry_sum\":" << entry_sum
      << ",\"grammar_sum\":" << grammar_sum << ",\"rear_delta\":" << rear_delta
      << ",\"words\":" << entries.size() << ",\"singletons\":" << singles
      << ",\"short_contexts\":" << short_contexts << ",\"default_grammar\":" << defaults
      << ",\"steps\":[" << steps.str() << "]}";
  return out.str();
}

bool Poet::CompareWeight(const Line& one, const Line& other) {
  return one.weight < other.weight;
}

// returns true if one is less than other.
bool Poet::LeftAssociateCompare(const Line& one, const Line& other) {
  if (one.weight < other.weight)
    return true;
  if (one.weight == other.weight) {
    auto one_word_lens = one.word_lengths();
    auto other_word_lens = other.word_lengths();
    // less words is more favorable
    if (one_word_lens.size() > other_word_lens.size())
      return true;
    if (one_word_lens.size() == other_word_lens.size()) {
      return std::lexicographical_compare(
          one_word_lens.begin(), one_word_lens.end(), other_word_lens.begin(),
          other_word_lens.end());
    }
  }
  return false;
}

// keep the best line candidate per last phrase
using LineCandidates = hash_map<string, Line>;

template <int N>
static vector<const Line*> find_top_candidates(const LineCandidates& candidates,
                                               Poet::Compare compare) {
  vector<const Line*> top;
  top.reserve(N + 1);
  for (const auto& candidate : candidates) {
    auto pos = std::upper_bound(
        top.begin(), top.end(), &candidate.second,
        [&](const Line* a, const Line* b) { return compare(*b, *a); });  // desc
    if (pos - top.begin() >= N)
      continue;
    top.insert(pos, &candidate.second);
    if (top.size() > N)
      top.pop_back();
  }
  return top;
}

using UpdateLineCandidate = function<void(const Line& candidate)>;

struct BeamSearch {
  using State = LineCandidates;

  static constexpr int kMaxLineCandidates = 7;

  static void Initiate(State& initial_state) {
    initial_state.emplace("", Line::kEmpty);
  }

  static void ForEachCandidate(const State& state,
                               Poet::Compare compare,
                               UpdateLineCandidate update) {
    auto top_candidates =
        find_top_candidates<kMaxLineCandidates>(state, compare);
    for (const auto* candidate : top_candidates) {
      update(*candidate);
    }
  }

  static Line& BestLineToUpdate(State& state, const Line& new_line) {
    const auto& key = new_line.last_word();
    return state[key];
  }

  static const Line& BestLineInState(const State& final_state,
                                     Poet::Compare compare) {
    const Line* best = nullptr;
    for (const auto& candidate : final_state) {
      if (!best || compare(*best, candidate.second)) {
        best = &candidate.second;
      }
    }
    return best ? *best : Line::kEmpty;
  }
};

struct DynamicProgramming {
  using State = Line;

  static void Initiate(State& initial_state) { initial_state = Line::kEmpty; }

  static void ForEachCandidate(const State& state,
                               Poet::Compare compare,
                               UpdateLineCandidate update) {
    update(state);
  }

  static Line& BestLineToUpdate(State& state, const Line& new_line) {
    return state;
  }

  static const Line& BestLineInState(const State& final_state,
                                     Poet::Compare compare) {
    return final_state;
  }
};

template <class Strategy>
an<Sentence> Poet::MakeSentenceWithStrategy(const WordGraph& graph,
                                            size_t total_length,
                                            const string& preceding_text) {
  map<int, typename Strategy::State> states;
  Strategy::Initiate(states[0]);
  for (const auto& sv : graph) {
    size_t start_pos = sv.first;
    if (states.find(start_pos) == states.end())
      continue;
    DLOG(INFO) << "start pos: " << start_pos;
    const auto& source_state = states[start_pos];
    const auto update = [this, &states, &sv, start_pos, total_length,
                         &preceding_text](const Line& candidate) {
      for (const auto& ev : sv.second) {
        size_t end_pos = ev.first;
        if (start_pos == 0 && end_pos == total_length)
          continue;  // exclude single word from the result
        DLOG(INFO) << "end pos: " << end_pos;
        bool is_rear = end_pos == total_length;
        auto& target_state = states[end_pos];
        // extend candidates with dict entries on a valid edge.
        const DictEntryList& entries = ev.second;
        for (const auto& entry : entries) {
          const string& context =
              candidate.empty() ? preceding_text : candidate.context();
          double weight = candidate.weight +
                          Grammar::Evaluate(context, entry->text, entry->weight,
                                            is_rear, grammar_.get());
          Line new_line{&candidate, entry.get(), end_pos, weight};
          Line& best = Strategy::BestLineToUpdate(target_state, new_line);
          if (best.empty() || compare_(best, new_line)) {
            DLOG(INFO) << "updated line ending at " << end_pos
                       << " with text: ..." << new_line.last_word()
                       << " weight: " << new_line.weight;
            best = new_line;
          }
        }
      }
    };
    Strategy::ForEachCandidate(source_state, compare_, update);
  }
  auto found = states.find(total_length);
  if (found == states.end() || found->second.empty())
    return nullptr;
  const Line& best = Strategy::BestLineInState(found->second, compare_);
  auto sentence = New<Sentence>(language_);
  for (const auto* c : best.components()) {
    if (!c->entry)
      continue;
    sentence->Extend(*c->entry, c->end_pos, c->weight);
  }
  return sentence;
}

an<Sentence> Poet::MakeSentence(const WordGraph& graph,
                                size_t total_length,
                                const string& preceding_text) {
  return grammar_ ? MakeSentenceWithStrategy<BeamSearch>(graph, total_length,
                                                         preceding_text)
                  : MakeSentenceWithStrategy<DynamicProgramming>(
                        graph, total_length, preceding_text);
}

// Make `max_sentences` sentences using beam search and dp on word graph.
//
// There is no strategy because it unconditionally use grammar.
deque<an<Sentence>> Poet::MakeSentences(const WordGraph& graph,
                                        size_t total_length,
                                        const string& preceding_text,
                                        size_t max_sentences,
                                        double cutoff_threshold,
                                        const SentenceSearchOptions& options) {
  search_metrics_ = "{}";
  if (options.packed_search)
    return MakePackedSentences(graph, total_length, preceding_text,
                               max_sentences, cutoff_threshold, options);
  size_t beam_width =
      max_sentences * 3;  // allow more possibilities during search
  using State = std::list<Line>;
  map<int, State> states;
  states[0].push_back(Line::kEmpty);
  for (const auto& sv : graph) {
    size_t start_pos = sv.first;
    if (states.find(start_pos) == states.end())
      continue;

    const auto& source_state = states[start_pos];
    for (const auto& ev : sv.second) {
      size_t end_pos = ev.first;
      if (start_pos == 0 && end_pos == total_length)
        continue;
      const DictEntryList& entries = ev.second;
      bool is_rear = end_pos == total_length;
      auto& target_state = states[end_pos];

      for (const auto& source_line : source_state) {
        for (const auto& entry : entries) {
          const string& context =
              source_line.empty() ? preceding_text : source_line.context();
          double weight = source_line.weight +
                          Grammar::Evaluate(context, entry->text, entry->weight,
                                            is_rear, grammar_.get());
          size_t new_hash = source_line.text_hash;
          for (char c : entry->text) {
            new_hash = new_hash * 31 + c;
          }
          Line new_line{&source_line, entry.get(), end_pos, weight, new_hash};

          // dedup by text hash
          auto dup = std::find_if(
              target_state.begin(), target_state.end(),
              [&](const Line& l) { return l.text_hash == new_line.text_hash; });
          if (dup != target_state.end()) {
            if (new_line.weight > dup->weight) {
              target_state.erase(dup);
            } else {
              continue;
            }
          }

          // insert in descending order of weight
          auto it = std::find_if(
              target_state.begin(), target_state.end(),
              [&](const Line& l) { return l.weight < new_line.weight; });
          target_state.insert(it, new_line);
          if (target_state.size() > beam_width)
            target_state.pop_back();
        }
      }
    }
  }

  auto found = states.find(total_length);
  if (found == states.end() || found->second.empty())
    return {};

  deque<an<Sentence>> results;
  double last_weight;
  double acceleration = 1.0 - 1.0 / (double)max_sentences;
  auto iter = found->second.begin();
  for (size_t i = 0; iter != found->second.end() && i < max_sentences;
       ++i, ++iter) {
    const auto& candidate = *iter;
    double cur_weight = candidate.weight;
    if (i > 0) {
      // idea: if the current sentence is, on average, not too rare when
      // compared to last sentence, we should consider it too
      if (fabs(cur_weight - last_weight) / fabs(last_weight) >
          cutoff_threshold) {
        break;
      }
      // but don't deviate too far from the first weight by accelerating
      // the cutoff threshold. cutoff_threshold becomes
      // ~0.36*cutoff_threshold after N candidates are added.
      cutoff_threshold *= acceleration;
    }
    last_weight = cur_weight;
    auto sentence = New<Sentence>(language_);
    for (const auto* c : candidate.components()) {
      if (!c->entry)
        continue;
      sentence->Extend(*c->entry, c->end_pos, c->weight);
    }
    results.emplace_back(sentence);
  }
  return results;
}

// Pack equivalent histories by the exact last two dictionary words and input
// position. Grammar::Evaluate observes only their concatenation. Different
// older histories remain available as paths through the same node.
deque<an<Sentence>> Poet::MakePackedSentences(
    const WordGraph& graph, size_t total_length, const string& preceding_text,
    size_t count, double cutoff, const SentenceSearchOptions& options) {
  using ProfileClock = std::chrono::steady_clock;
  using ProfilePoint = ProfileClock::time_point;
  auto tick = [&]() { return options.profile ? ProfileClock::now() : ProfilePoint{}; };
  auto ms = [](ProfilePoint a, ProfilePoint b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
  };
  auto begin = tick();
  double edge_ms = 0, sort_ms = 0;
  const double unavailable = -std::numeric_limits<double>::infinity();
  struct Node;
  struct Arc { Node* target; const DictEntry* entry; double weight; };
  struct Node {
    size_t pos;
    string previous, last;
    double forward, suffix;
    vector<Arc> arcs;
  };
  using Key = std::pair<string, string>;
  struct NodeKeyHash {
    size_t operator()(const Key& key) const {
      size_t h = std::hash<string>()(key.first);
      return h ^ (std::hash<string>()(key.second) + 0x9e3779b9 + (h << 6) + (h >> 2));
    }
  };
  // References to unordered_map values survive rehash. Active traversal order
  // is restored explicitly by the score/key comparator below.
  using Layer = std::unordered_map<Key, Node, NodeKeyHash>;
  map<size_t, Layer> layers;
  SentenceGrammarCache query_cache;
  auto root = layers[0].emplace(Key{"", ""}, Node{0, "", "", 0, unavailable, {}});
  Node* initial = &root.first->second;
  // There is no context to score after the final edge. Its entry, weight
  // (including the rear grammar score) and order remain on the incoming arc.
  Node terminal{total_length, "", "", unavailable, 0, {}};
  size_t expanded_states = 0;
  size_t created = 1, arcs = 0;
  for (const auto& sv : graph) {
    auto layer = layers.find(sv.first);
    if (layer == layers.end()) continue;
    vector<Node*> active;
    active.reserve(layer->second.size());
    for (auto& kv : layer->second) active.push_back(&kv.second);
    const size_t retained = (std::min)(active.size(), static_cast<size_t>(options.state_budget));
    // Original stable_sort breaks equal scores by map iteration order.
    // Make that order explicit before selecting only the retained prefix.
    auto sort_begin = tick();
    std::partial_sort(active.begin(), active.begin() + retained, active.end(), [](Node* a, Node* b) {
      if (a->forward != b->forward) return a->forward > b->forward;
      return std::tie(a->previous, a->last) < std::tie(b->previous, b->last);
    });
    active.resize(retained);
    if (options.profile) sort_ms += ms(sort_begin, tick());
    expanded_states += active.size();
    struct EdgeGroup { size_t end; Layer* targets; const DictEntryList* entries; };
    vector<EdgeGroup> groups;
    groups.reserve(sv.second.size());
    size_t arc_capacity = 0;
    for (const auto& ev : sv.second) {
      if (ev.first <= sv.first || ev.first > total_length ||
          (sv.first == 0 && ev.first == total_length)) continue;
      groups.push_back({static_cast<size_t>(ev.first),
                        ev.first == total_length ? nullptr : &layers[ev.first],
                        &ev.second});
      arc_capacity += ev.second.size();
    }
    // Nodes outside the active budget retain incoming arcs but no outgoing
    // arcs. Backward reachability excludes them from complete paths.
    for (Node* source : active) {
      source->arcs.reserve(arc_capacity);
      const string context = source == initial
          ? (options.character_context ? LastCharacters(preceding_text) : preceding_text)
          : source->previous + source->last;
      for (const auto& group : groups) {
        for (const auto& entry : *group.entries) {
          auto edge_begin = tick();
          const double weight = EvaluateEdge(context, *entry, group.end == total_length, options,
                                             options.cache_queries ? &query_cache : nullptr);
          if (options.profile) edge_ms += ms(edge_begin, tick());
          if (!group.targets) {
            source->arcs.push_back({&terminal, entry.get(), weight});
            ++arcs;
            continue;
          }
          Key key = options.character_context
              ? Key{"", LastCharacters(context + entry->text)}
              : Key{source->last, entry->text};
          auto insertion = group.targets->try_emplace(std::move(key));
          Node* target = &insertion.first->second;
          if (insertion.second) {
            target->pos = group.end;
            target->previous = insertion.first->first.first;
            target->last = insertion.first->first.second;
            target->forward = unavailable;
            target->suffix = unavailable;
            ++created;
          }
          target->forward = (std::max)(target->forward, source->forward + weight);
          source->arcs.push_back({target, entry.get(), weight});
          ++arcs;
        }
      }
    }
  }
  auto after_build = tick();
  // Exact suffix bound on the retained DAG, independent of a prefix score.
  // A* can therefore enumerate complete paths in score order, even when edge
  // scores are positive. No assumption about nonnegative costs is needed.
  for (auto it = layers.rbegin(); it != layers.rend(); ++it) {
    for (auto& kv : it->second) {
      Node& node = kv.second;
      if (node.pos == total_length) node.suffix = 0;
      else for (const auto& arc : node.arcs)
        node.suffix = (std::max)(node.suffix, arc.weight + arc.target->suffix);
    }
  }
  if (initial->suffix == unavailable) return {};
  auto after_suffix = tick();
  struct Path {
    Node* node;
    const Arc* arc;
    std::shared_ptr<const Path> parent;
    double score, bound;
    size_t serial;
    mutable size_t text_hash = 0;
  };
  using PathPtr = std::shared_ptr<const Path>;
  struct PrefixHash {
    size_t operator()(const PathPtr& path) const {
      return path->text_hash ^ std::hash<Node*>()(path->node);
    }
  };
  struct SamePrefix {
    bool operator()(const PathPtr& a, const PathPtr& b) const {
      if (a->node != b->node || a->text_hash != b->text_hash)
        return false;
      // Compare bytes across word boundaries. Hash matches alone cannot
      // establish that differently segmented prefixes spell the same text.
      auto refill = [](const Path*& p, std::string_view& text) {
        while (text.empty() && p->arc) {
          text = p->arc->entry->text;
          p = p->parent.get();
        }
      };
      auto* left = a.get();
      auto* right = b.get();
      std::string_view x, y;
      for (;;) {
        refill(left, x);
        refill(right, y);
        if (x.empty() || y.empty())
          return x.empty() && y.empty();
        const size_t n = (std::min)(x.size(), y.size());
        if (x.substr(x.size() - n) != y.substr(y.size() - n))
          return false;
        x.remove_suffix(n);
        y.remove_suffix(n);
      }
    }
  };
  auto less = [](const PathPtr& a, const PathPtr& b) {
    if (a->bound != b->bound) return a->bound < b->bound;
    // Equal bounds are common with flat dictionary/grammar weights. Expand
    // nearer-complete prefixes first, otherwise a breadth-first tie can consume
    // the entire budget before producing even one complete sentence.
    if (a->node->pos != b->node->pos) return a->node->pos < b->node->pos;
    return a->serial > b->serial;
  };
  std::priority_queue<PathPtr, vector<PathPtr>, decltype(less)> agenda(less);
  size_t serial = 0;
  agenda.push(std::make_shared<Path>(Path{initial, nullptr, nullptr, 0,
                                         initial->suffix, serial++}));
  deque<an<Sentence>> pool;
  std::set<string> seen;
  const size_t target_pool_size = options.diversity > 0
      ? static_cast<size_t>(options.pool_budget)
      : (std::min)(count, static_cast<size_t>(options.pool_budget));
  int expansions = 0;
  size_t duplicate_paths = 0, pruned_prefixes = 0, queue_peak = 1;
  // Ordinary searches need no prefix index. Start retaining paths only once
  // several segmentations have competed for the same complete text.
  constexpr size_t kDuplicateThreshold = 4;
  std::optional<std::unordered_set<PathPtr, PrefixHash, SamePrefix>> prefixes;
  vector<const Path*> pieces;
  while (!agenda.empty() && pool.size() < target_pool_size
         && expansions < options.expansion_budget) {
    ++expansions;
    auto path = agenda.top(); agenda.pop();
    if (path->node->pos == total_length) {
      pieces.clear();
      for (auto p = path.get(); p->arc; p = p->parent.get())
        pieces.push_back(p);
      string text;
      for (auto p = pieces.rbegin(); p != pieces.rend(); ++p)
        text += (*p)->arc->entry->text;
      if (!seen.insert(text).second) { ++duplicate_paths; continue; }
      auto sentence = New<Sentence>(language_);
      for (auto p = pieces.rbegin(); p != pieces.rend(); ++p)
        sentence->Extend(*(*p)->arc->entry, (*p)->node->pos, (*p)->score);
      pool.push_back(sentence);
      continue;
    }
    if (duplicate_paths >= kDuplicateThreshold) {
      if (!prefixes)
        prefixes.emplace();
      // Compute the rolling hash on pop, including ancestors queued before
      // activation. Zero simply means that the hash may need recomputing.
      pieces.clear();
      auto p = path.get();
      while (p->arc && !p->text_hash) {
        pieces.push_back(p);
        p = p->parent.get();
      }
      size_t hash = p->text_hash;
      for (auto it = pieces.rbegin(); it != pieces.rend(); ++it) {
        for (unsigned char c : (*it)->arc->entry->text)
          hash = hash * 31 + c;
        (*it)->text_hash = hash;
      }
      // Equal nodes have identical continuations. Appending any one of
      // them adds the same deviation to both bounds. The first prefix
      // popped wins even on ties (earlier enqueue of every continuation).
      if (!prefixes->insert(path).second) {
        ++pruned_prefixes;
        continue;
      }
    }
    for (const auto& arc : path->node->arcs) {
      if (arc.target->suffix == unavailable) continue;
      double score = path->score + arc.weight;
      // Propagate the suffix reduced cost rather than re-adding prefix and
      // suffix. The best suffix edge has exactly zero deviation under the same
      // arithmetic used above. Its continuation therefore keeps the bound
      // bit-for-bit, even when flat floating-point scores round differently
      // with different prefix lengths. Together with the position tie-break,
      // this prevents complete paths from starving behind near-equal prefixes.
      double deviation = (arc.weight + arc.target->suffix) - path->node->suffix;
      agenda.push(std::make_shared<Path>(Path{arc.target, &arc, path, score,
                                            path->bound + deviation, serial++}));
    }
    queue_peak = (std::max)(queue_peak, agenda.size());
  }
  auto after_enumeration = tick();
  // Reduced costs and accumulated sentence weights can differ in their last
  // floating-point bit. Present the collected unique sentences by their actual
  // weights; retain deterministic enumeration order on exact ties.
  std::stable_sort(pool.begin(), pool.end(), [](const auto& a, const auto& b) {
    return a->weight() > b->weight();
  });
  if (options.metrics || options.profile) {
    std::ostringstream metrics;
    metrics << "{\"created_nodes\":" << created + 1 << ",\"expanded_nodes\":" << expanded_states
            << ",\"arcs\":" << arcs << ",\"enqueued\":" << serial
            << ",\"popped\":" << expansions << ",\"queue_peak\":" << queue_peak
            << ",\"duplicate_complete_paths\":" << duplicate_paths
            << ",\"pruned_prefixes\":" << pruned_prefixes << ",\"pool_size\":" << pool.size()
            << ",\"grammar_cache_hits\":" << query_cache.hits
            << ",\"grammar_cache_misses\":" << query_cache.misses
            << ",\"budget_exhausted\":"
            << (expansions >= options.expansion_budget && !agenda.empty() &&
                pool.size() < target_pool_size ? "true" : "false") << '}';
    search_metrics_ = metrics.str();
  }
  deque<an<Sentence>> result;
  auto finish_profile = [&]() {
    if (!options.profile) return;
    auto after_selection = tick();
    // Measure the same container destruction work that would otherwise occur
    // on return. Move construction preserves O(n) queue destruction.
    { auto discarded = std::move(agenda); }
    prefixes.reset();
    pool.clear(); seen.clear(); query_cache.values.clear(); layers.clear();
    auto after_release = tick();
    search_metrics_.pop_back();
    std::ostringstream phases;
    phases << std::setprecision(12)
           << ",\"dag_build_ms\":" << ms(begin, after_build)
           << ",\"edge_score_ms\":" << edge_ms
           << ",\"state_selection_ms\":" << sort_ms
           << ",\"suffix_ms\":" << ms(after_build, after_suffix)
           << ",\"enumeration_ms\":" << ms(after_suffix, after_enumeration)
           << ",\"selection_metrics_ms\":" << ms(after_enumeration, after_selection)
           << ",\"release_ms\":" << ms(after_selection, after_release)
           << ",\"profile_total_ms\":" << ms(begin, after_release) << '}';
    search_metrics_ += phases.str();
  };
  if (options.diversity > 0 && !pool.empty()) {
    vector<std::u32string> texts;
    for (const auto& sentence : pool) {
      std::u32string text;
      utf8::unchecked::utf8to32(sentence->text().begin(), sentence->text().end(), std::back_inserter(text));
      texts.push_back(std::move(text));
    }
    auto distance = [](const std::u32string& a, const std::u32string& b) {
      vector<size_t> row(b.size() + 1);
      for (size_t j = 0; j <= b.size(); ++j) row[j] = j;
      for (size_t i = 1; i <= a.size(); ++i) {
        size_t diagonal = row[0]; row[0] = i;
        for (size_t j = 1; j <= b.size(); ++j) {
          size_t old = row[j];
          row[j] = (std::min)({row[j] + 1, row[j - 1] + 1,
                              diagonal + size_t(a[i - 1] != b[j - 1])});
          diagonal = old;
        }
      }
      return row.back();
    };
    vector<size_t> chosen{0};
    result.push_back(pool[0]);
    while (result.size() < count && chosen.size() < pool.size()) {
      size_t best = pool.size(); double merit = -std::numeric_limits<double>::infinity();
      for (size_t i = 1; i < pool.size(); ++i) {
        if (std::find(chosen.begin(), chosen.end(), i) != chosen.end() ||
            pool[0]->weight() - pool[i]->weight() > options.diversity_window) continue;
        size_t closest = (std::numeric_limits<size_t>::max)();
        for (auto j : chosen) closest = (std::min)(closest, distance(texts[i], texts[j]));
        double value = pool[i]->weight() + options.diversity * closest;
        if (value > merit) { merit = value; best = i; }
      }
      if (best == pool.size()) {
        for (size_t i = 1; i < pool.size(); ++i)
          if (std::find(chosen.begin(), chosen.end(), i) == chosen.end()) { best = i; break; }
      }
      if (best == pool.size()) break;
      chosen.push_back(best); result.push_back(pool[best]);
    }
    finish_profile();
    return result;
  }
  double previous = 0;
  for (auto& sentence : pool) {
    if (result.size() >= count) break;
    double score = sentence->weight();
    if (!result.empty()) {
      if (fabs(score - previous) / (std::max)(fabs(previous), 1e-12) > cutoff)
        break;
      cutoff *= 1.0 - 1.0 / count;
    }
    previous = score;
    result.push_back(sentence);
  }
  finish_profile();
  return result;
}

}  // namespace rime
