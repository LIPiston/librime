//
// Copyright Rime Developers
// Distributed under the BSD License
//
// Side-path scored lattice decoder. Port of the validated P1C prototype:
// direct read-only Table index traversal + weighted Darts trie + grammar cache
// + beam search under one shared deadline. No ScriptTranslator, Memory,
// UserDictionary, Context or writable session state is touched, and nothing is
// logged.
//
#include "scored_lattice_decoder.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <queue>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <boost/container/small_vector.hpp>

#include <darts.h>
#include <rime/algo/syllabifier.h>
#include <rime/dict/dictionary.h>
#include <rime/dict/prism.h>
#include <rime/dict/table.h>
#include <rime/gear/grammar.h>

namespace rime {
namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kEps = 1e-9;
constexpr double kLog1e8 = 18.420680743952367;  // as in dictionary.cc
constexpr double kWeightFloor = -10000.0;
constexpr double kMaxCost = 100.0;
constexpr double kMaxGrammarBonus = 100.0;
constexpr double kNoGrammarPenalty = -13.815510557964274;  // log(1e-6)
constexpr size_t kMaxSpellingBytes = 25;
constexpr size_t kMaxTextBytes = 512;
constexpr uint32_t kKeyFlagAdjacent = 1u << 1;

// Mirrors DirectRime's activeKeyboardCostWeight; used only for internal
// ordering so the returned top-k matches the caller's competition score.
// spelling_cost is never folded into total_weight.
constexpr double kKeyboardCostWeightModel = 4.5;
constexpr double kKeyboardCostWeightBase = 6.0;

constexpr size_t kMaxEdgesPerStart = 128;
constexpr size_t kMaxSpellingVariants = 4;
constexpr size_t kMaxHomophones = 8;
constexpr size_t kMaxOptionsPerSpan = 10;
constexpr size_t kMaxWordSyllables = 4;

inline uint64_t fnv_append(uint64_t h, const char* data, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    h ^= static_cast<unsigned char>(data[i]);
    h *= 1099511628211ULL;
  }
  return h;
}

struct Deadline {
  std::chrono::steady_clock::time_point start;
  std::chrono::steady_clock::time_point expires;
  uint64_t counter = 0;
  bool expired = false;

  explicit Deadline(double ms) {
    start = std::chrono::steady_clock::now();
    const long long us =
        ms > 0.0 ? static_cast<long long>(ms * 1000.0 + 0.5) : 0LL;
    expires = start + std::chrono::microseconds(us);
  }
  double now_ms() const {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now() - start)
        .count();
  }
  bool force_check() {
    if (!expired && std::chrono::steady_clock::now() >= expires)
      expired = true;
    return expired;
  }
  // Check the clock only once per 64 ticks.
  bool tick() {
    if (expired)
      return true;
    if ((++counter & 63) == 0)
      return force_check();
    return false;
  }
};

struct PairHash {
  size_t operator()(const std::pair<uint64_t, uint64_t>& p) const noexcept {
    return static_cast<size_t>(p.first ^ (p.second * 0x9e3779b97f4a7c15ULL));
  }
};

bool ValidSpellingBytes(const std::string& s) {
  if (s.size() < 2 || s.size() > kMaxSpellingBytes)
    return false;
  for (unsigned char c : s) {
    if (!((c >= 'a' && c <= 'z') || c == '\'' || c == ';'))
      return false;
  }
  return true;
}

// Strict UTF-8 with every code point >= U+2E80 (ABI text contract).
bool ValidChineseText(const std::string& s) {
  if (s.empty() || s.size() > kMaxTextBytes)
    return false;
  const unsigned char* data =
      reinterpret_cast<const unsigned char*>(s.data());
  const size_t length = s.size();
  size_t index = 0;
  while (index < length) {
    const unsigned char lead = data[index];
    uint32_t codepoint = 0;
    size_t width = 0;
    if (lead < 0x80) {
      codepoint = lead;
      width = 1;
    } else if ((lead & 0xE0) == 0xC0) {
      codepoint = lead & 0x1Fu;
      width = 2;
      if (codepoint < 0x02)
        return false;
    } else if ((lead & 0xF0) == 0xE0) {
      codepoint = lead & 0x0Fu;
      width = 3;
    } else if ((lead & 0xF8) == 0xF0) {
      codepoint = lead & 0x07u;
      width = 4;
      if (codepoint > 0x04)
        return false;
    } else {
      return false;
    }
    if (index + width > length)
      return false;
    for (size_t k = 1; k < width; ++k) {
      const unsigned char next = data[index + k];
      if ((next & 0xC0) != 0x80)
        return false;
      codepoint = (codepoint << 6) | (next & 0x3Fu);
    }
    if ((width == 2 && codepoint < 0x80) ||
        (width == 3 && codepoint < 0x800) ||
        (width == 4 && codepoint < 0x10000) || codepoint > 0x10FFFF)
      return false;
    if (codepoint >= 0xD800 && codepoint <= 0xDFFF)
      return false;
    if (codepoint < 0x2E80)
      return false;
    index += width;
  }
  return true;
}

}  // namespace

struct ScoredLatticeDecoder::Impl {
  struct TrieChild {
    char c;
    uint32_t node;
    int32_t value;  // >=0 when terminal
  };

  struct TrieState {
    double penalty;
    uint32_t node;
    uint32_t idx;
    int32_t value;
    uint8_t depth;
    char key[16] = {};
  };

  struct TrieStateCmp {
    bool operator()(const TrieState& a, const TrieState& b) const {
      if (a.penalty != b.penalty)
        return a.penalty > b.penalty;
      if (a.node != b.node)
        return a.node > b.node;
      return a.idx > b.idx;
    }
  };

  struct ScoredEdge {
    uint16_t start = 0;
    uint16_t end = 0;
    SyllableId syllable = 0;
    double penalty = 0.0;
    double credibility = 0.0;
    SpellingType type = kNormalSpelling;
    bool swap_out = false;  // consumes B[0] as the next syllable's first key
    bool swap_in = false;   // seeded with the previous syllable's trailing key
  };

  struct WordOption {
    uint32_t start = 0;
    uint32_t end = 0;
    uint32_t text_id = 0;
    std::string spelling;  // canonical syllables, no delimiters
    double dict_weight = 0.0;
    double spelling_cost = 0.0;
    bool starts_with_swap_in = false;
    bool ends_with_swap_out = false;
  };

  struct BeamState {
    uint32_t prev = 0xffffffffu;
    uint32_t option = 0xffffffffu;
    uint16_t end_pos = 0;
    uint32_t prev_word_id = 0;
    uint32_t last_word_id = 0;
    uint32_t word_count = 0;
    double dict_w = 0.0;
    double gram_w = 0.0;
    double spell_cost = 0.0;
    double rank_w = 0.0;
    uint64_t text_hash = 0;
    uint64_t spelling_hash = 0;
    bool pending_swap = false;
  };

  struct Lattice {
    size_t n = 0;
    std::vector<std::vector<ScoredEdge>> vertices;  // [0..n]
  };

  Dictionary* dict = nullptr;
  Prism* prism = nullptr;
  Grammar* grammar = nullptr;
  Table* table = nullptr;
  size_t trie_size = 0;
  double ranking_weight = kKeyboardCostWeightBase;

  std::vector<std::vector<TrieChild>> child_cache;
  std::vector<uint8_t> child_built;

  std::unordered_map<int32_t, std::vector<std::pair<SyllableId, SpellingProperties>>>
      spelling_cache;
  std::unordered_map<SyllableId, std::string> syllable_text_cache;

  // Per Decode call.
  std::vector<std::array<double, 26>> key_cost;
  std::vector<std::array<uint8_t, 26>> key_adjacent;
  ScoredLatticeOptions opts;
  std::string input;

  Impl(Dictionary* d, Prism* p, Grammar* g)
      : dict(d),
        prism(p),
        grammar(g),
        table(d ? d->primary_table().get() : nullptr) {
    trie_size = prism ? prism->array_size() : 0;
    child_cache.resize(trie_size);
    child_built.assign(trie_size, 0);
  }

  const std::vector<TrieChild>& children(uint32_t node) {
    if (!child_built[node]) {
      auto& vec = child_cache[node];
      vec.clear();
      for (char c = 'a'; c <= 'z'; ++c) {
        size_t npos = node;
        size_t kpos = 0;
        int ret = prism->trie().traverse(&c, npos, kpos, 1);
        if (ret != -2)
          vec.push_back({c, static_cast<uint32_t>(npos), ret});
      }
      child_built[node] = 1;
    }
    return child_cache[node];
  }

  const std::vector<std::pair<SyllableId, SpellingProperties>>&
  spellings_for(int32_t spelling_id) {
    auto it = spelling_cache.find(spelling_id);
    if (it != spelling_cache.end())
      return it->second;
    auto& list = spelling_cache[spelling_id];
    SpellingAccessor acc = prism->QuerySpelling(spelling_id);
    while (!acc.exhausted()) {
      list.emplace_back(acc.syllable_id(), acc.properties());
      acc.Next();
    }
    return list;
  }

  const std::string& syllable_text(SyllableId id) {
    auto it = syllable_text_cache.find(id);
    if (it != syllable_text_cache.end())
      return it->second;
    auto text = table->GetSyllableById(id);
    auto res = syllable_text_cache.emplace(id, std::move(text));
    return res.first->second;
  }

  double DeleteCost(size_t idx) const {
    const char c = input[idx];
    const bool duplicate = (idx > 0 && input[idx - 1] == c) ||
                           (idx + 1 < input.size() && input[idx + 1] == c);
    if (duplicate)
      return opts.edit_cost_duplicate;
    const auto is_adjacent = [&](size_t pos) {
      const unsigned char other =
          static_cast<unsigned char>(input[pos] - 'a');
      return key_adjacent[idx][other] != 0;
    };
    if ((idx > 0 && is_adjacent(idx - 1)) ||
        (idx + 1 < input.size() && is_adjacent(idx + 1)))
      return opts.edit_cost_nearby_deletion;
    return opts.edit_cost_deletion;
  }

  // ---- weighted trie search for one start position ----
  void search_start(size_t start,
                    double max_penalty,
                    Deadline& dl,
                    ScoredLatticeStats& stats,
                    std::vector<double>& dist,
                    std::vector<uint32_t>& seen,
                    uint32_t gen,
                    std::vector<ScoredEdge>& out) {
    const size_t n = input.size();
    const size_t stride = n + 1;
    const size_t max_depth =
        std::min<size_t>(prism->max_key_length(), 16);

    std::priority_queue<TrieState, std::vector<TrieState>, TrieStateCmp> pq;
    auto push_new = [&](uint32_t node, uint32_t idx, double penalty,
                        uint8_t depth, int32_t value,
                        const TrieState* parent, const char* added,
                        uint8_t added_len) {
      if (penalty > max_penalty + kEps)
        return;
      uint64_t k = static_cast<uint64_t>(node) * stride + idx;
      if (seen[k] == gen && penalty >= dist[k] - 1e-12)
        return;
      seen[k] = gen;
      dist[k] = penalty;
      TrieState ns;
      ns.penalty = penalty;
      ns.node = node;
      ns.idx = idx;
      ns.value = value;
      ns.depth = depth;
      if (parent) {
        std::memcpy(ns.key, parent->key, sizeof(ns.key));
        for (uint8_t i = 0;
             i < added_len && static_cast<size_t>(parent->depth) + i < 16;
             ++i)
          ns.key[parent->depth + i] = added[i];
      }
      pq.push(ns);
      if (stats.expansions < std::numeric_limits<uint32_t>::max())
        ++stats.expansions;
    };

    TrieState root;
    root.penalty = 0.0;
    root.node = 0;
    root.idx = static_cast<uint32_t>(start);
    root.value = -1;
    root.depth = 0;
    {
      uint64_t k = static_cast<uint64_t>(0) * stride + start;
      seen[k] = gen;
      dist[k] = 0.0;
    }
    pq.push(root);

    std::unordered_map<uint64_t, size_t> edge_index;
    edge_index.reserve(128);

    auto emit_edges = [&](size_t end, int32_t spelling_value, double penalty,
                          const char* key, size_t key_len, bool swap_out,
                          bool swap_in) {
      const uint8_t sbits =
          (swap_out ? 1u : 0u) | (swap_in ? 2u : 0u);
      const std::string_view matched_key(key, key_len);
      for (const auto& [syllable, props] : spellings_for(spelling_value)) {
        // Abbreviations and completions are pruned: only normal and derived
        // (fuzzy) syllable edges remain.
        if (props.type > kFuzzySpelling)
          continue;
        const std::string& canonical = syllable_text(syllable);
        if (canonical.empty())
          continue;
        if (swap_out &&
            (end == 0 || canonical.back() != input[end - 1]))
          continue;
        if (swap_in &&
            (start < 2 || canonical.front() != input[start - 2]))
          continue;
        const bool derived =
            props.type != kNormalSpelling ||
            matched_key != std::string_view(canonical);
        // Preserve normal deletion contractions (dng -> deng), but reject
        // mixed edits with reordered/other derived spellings (hsi/hso/qui).
        size_t matched = 0;
        for (char c : canonical) {
          if (matched < matched_key.size() && matched_key[matched] == c)
            ++matched;
        }
        const bool deletion_contraction =
            props.type == kNormalSpelling &&
            matched_key.size() < canonical.size() &&
            matched == matched_key.size();
        if (derived && penalty > kEps && !deletion_contraction)
          continue;
        uint64_t ek =
            (static_cast<uint64_t>(end) << 40) |
            (static_cast<uint64_t>(static_cast<uint32_t>(syllable)) << 16) |
            static_cast<uint32_t>(spelling_value) |
            (static_cast<uint64_t>(sbits) << 62);
        auto it = edge_index.find(ek);
        if (it == edge_index.end()) {
          ScoredEdge e;
          e.start = static_cast<uint16_t>(start);
          e.end = static_cast<uint16_t>(end);
          e.syllable = syllable;
          e.penalty = penalty;
          e.credibility = props.credibility;
          e.type = props.type;
          e.swap_out = swap_out;
          e.swap_in = swap_in;
          edge_index.emplace(ek, out.size());
          out.push_back(e);
        } else {
          ScoredEdge& old = out[it->second];
          if (penalty < old.penalty - 1e-12)
            old.penalty = penalty;
        }
      }
    };

    while (!pq.empty()) {
      if (dl.tick()) {
        stats.deadline_hit = true;
        stats.truncated = true;
        return;
      }
      TrieState st = pq.top();
      pq.pop();

      uint64_t sk = static_cast<uint64_t>(st.node) * stride + st.idx;
      if (seen[sk] == gen && st.penalty > dist[sk] + 1e-12)
        continue;  // stale

      if (st.value >= 0 && st.idx > start)
        emit_edges(st.idx, st.value, st.penalty, st.key, st.depth, false,
                   false);

      const size_t idx = st.idx;
      const bool has_input = idx < n;
      const auto& kids = children(st.node);

      // substitution (also exact match when cost == 0)
      if (has_input) {
        for (const auto& kid : kids) {
          if (static_cast<size_t>(st.depth) + 1 > max_depth)
            break;
          const double p =
              key_cost[idx][static_cast<unsigned char>(kid.c - 'a')];
          if (p == kInf)
            continue;
          push_new(kid.node, idx + 1, st.penalty + p, st.depth + 1,
                   kid.value, &st, &kid.c, 1);
        }
        // deletion (extra typed key)
        push_new(st.node, idx + 1, st.penalty + DeleteCost(idx), st.depth,
                 st.value, &st, nullptr, 0);
      }

      // insertion (omitted typed key): any child, input_idx unchanged
      if (static_cast<size_t>(st.depth) + 1 <= max_depth) {
        for (const auto& kid : kids) {
          push_new(kid.node, idx, st.penalty + opts.edit_cost_insertion,
                   st.depth + 1, kid.value, &st, &kid.c, 1);
        }
      }

      // duplication: consume two equal typed keys, walk one trie edge
      if (has_input && idx + 1 < n && input[idx] == input[idx + 1] &&
          static_cast<size_t>(st.depth) + 1 <= max_depth) {
        for (const auto& kid : kids) {
          const double p =
              key_cost[idx][static_cast<unsigned char>(kid.c - 'a')];
          if (p == kInf)
            continue;
          push_new(kid.node, idx + 2,
                   st.penalty + opts.edit_cost_duplicate + p, st.depth + 1,
                   kid.value, &st, &kid.c, 1);
        }
      }

      // transposition: consume two keys in swapped order, walk two trie edges
      if (has_input && idx + 1 < n && input[idx] != input[idx + 1] &&
          static_cast<size_t>(st.depth) + 2 <= max_depth) {
        const char first = input[idx + 1];
        const char second = input[idx];
        const TrieChild* k1 = nullptr;
        for (const auto& kid : kids) {
          if (kid.c == first) {
            k1 = &kid;
            break;
          }
        }
        if (k1) {
          const auto& kids2 = children(k1->node);
          for (const auto& kid2 : kids2) {
            if (kid2.c != second)
              continue;
            const char added[2] = {first, second};
            push_new(kid2.node, idx + 2,
                     st.penalty + opts.edit_cost_transposition, st.depth + 2,
                     kid2.value, &st, added, 2);
            break;
          }
        }
      }

      // cross-syllable transposition (A syllable last key B0, then B's first
      // key A_last): consume both keys here as this syllable's terminal and
      // reserve B0 for a paired swap_in search at idx + 2.
      if (has_input && idx + 1 < n && input[idx] != input[idx + 1] &&
          static_cast<size_t>(st.depth) + 1 <= max_depth) {
        bool root_has_next = false;
        for (const auto& root_kid : children(0)) {
          if (root_kid.c == input[idx]) {
            root_has_next = true;
            break;
          }
        }
        if (root_has_next) {
          for (const auto& kid : kids) {
            if (kid.c != input[idx + 1])
              continue;
            if (kid.value >= 0) {
              const double np =
                  st.penalty + opts.edit_cost_transposition;
              if (np <= max_penalty + kEps) {
                char akey[16] = {};
                std::memcpy(akey, st.key, sizeof(akey));
                akey[st.depth] = input[idx + 1];
                emit_edges(idx + 2, kid.value, np, akey, st.depth + 1, true,
                           false);
              }
            }
            break;
          }
        }
      }
    }
  }

  // Search the suffix of syllable B for a boundary swap seeded by the previous
  // syllable's trailing raw key B0 (input[start - 2]). B0 is not charged again.
  void search_swap_in(size_t start,
                      double max_penalty,
                      Deadline& dl,
                      ScoredLatticeStats& stats,
                      std::vector<double>& dist,
                      std::vector<uint32_t>& seen,
                      uint32_t gen,
                      std::vector<ScoredEdge>& out) {
    const size_t n = input.size();
    const size_t stride = n + 1;
    const size_t max_depth =
        std::min<size_t>(prism->max_key_length(), 16);
    if (start < 2 || start >= n || max_depth < 2)
      return;
    const char seed_char = input[start - 2];
    const TrieChild* seed = nullptr;
    for (const auto& kid : children(0)) {
      if (kid.c == seed_char) {
        seed = &kid;
        break;
      }
    }
    if (!seed)
      return;

    std::priority_queue<TrieState, std::vector<TrieState>, TrieStateCmp> pq;
    auto push_new = [&](uint32_t node, uint32_t idx, double penalty,
                        uint8_t depth, int32_t value,
                        const TrieState* parent, const char* added,
                        uint8_t added_len) {
      if (penalty > max_penalty + kEps)
        return;
      uint64_t k = static_cast<uint64_t>(node) * stride + idx;
      if (seen[k] == gen && penalty >= dist[k] - 1e-12)
        return;
      seen[k] = gen;
      dist[k] = penalty;
      TrieState ns;
      ns.penalty = penalty;
      ns.node = node;
      ns.idx = idx;
      ns.value = value;
      ns.depth = depth;
      if (parent) {
        std::memcpy(ns.key, parent->key, sizeof(ns.key));
        for (uint8_t i = 0;
             i < added_len && static_cast<size_t>(parent->depth) + i < 16;
             ++i)
          ns.key[parent->depth + i] = added[i];
      }
      pq.push(ns);
      if (stats.expansions < std::numeric_limits<uint32_t>::max())
        ++stats.expansions;
    };

    TrieState root;
    root.penalty = 0.0;
    root.node = seed->node;
    root.idx = static_cast<uint32_t>(start);
    root.value = seed->value;
    root.depth = 1;
    root.key[0] = seed_char;
    {
      uint64_t k = static_cast<uint64_t>(seed->node) * stride + start;
      seen[k] = gen;
      dist[k] = 0.0;
    }
    pq.push(root);

    std::unordered_map<uint64_t, size_t> edge_index;
    edge_index.reserve(64);

    auto emit_edges = [&](size_t end, int32_t spelling_value, double penalty,
                          const char* key, size_t key_len) {
      const std::string_view matched_key(key, key_len);
      for (const auto& [syllable, props] : spellings_for(spelling_value)) {
        if (props.type > kFuzzySpelling)
          continue;
        const std::string& canonical = syllable_text(syllable);
        if (canonical.empty() || canonical.front() != seed_char)
          continue;
        const bool derived =
            props.type != kNormalSpelling ||
            matched_key != std::string_view(canonical);
        // Preserve normal deletion contractions (dng -> deng), but reject
        // mixed edits with reordered/other derived spellings (hsi/hso/qui).
        size_t matched = 0;
        for (char c : canonical) {
          if (matched < matched_key.size() && matched_key[matched] == c)
            ++matched;
        }
        const bool deletion_contraction =
            props.type == kNormalSpelling &&
            matched_key.size() < canonical.size() &&
            matched == matched_key.size();
        if (derived && penalty > kEps && !deletion_contraction)
          continue;
        uint64_t ek =
            (static_cast<uint64_t>(end) << 40) |
            (static_cast<uint64_t>(static_cast<uint32_t>(syllable)) << 16) |
            static_cast<uint32_t>(spelling_value) |
            (static_cast<uint64_t>(2u) << 62);
        auto it = edge_index.find(ek);
        if (it == edge_index.end()) {
          ScoredEdge e;
          e.start = static_cast<uint16_t>(start);
          e.end = static_cast<uint16_t>(end);
          e.syllable = syllable;
          e.penalty = penalty;
          e.credibility = props.credibility;
          e.type = props.type;
          e.swap_in = true;
          edge_index.emplace(ek, out.size());
          out.push_back(e);
        } else {
          ScoredEdge& old = out[it->second];
          if (penalty < old.penalty - 1e-12)
            old.penalty = penalty;
        }
      }
    };

    while (!pq.empty()) {
      if (dl.tick()) {
        stats.deadline_hit = true;
        stats.truncated = true;
        return;
      }
      TrieState st = pq.top();
      pq.pop();

      uint64_t sk = static_cast<uint64_t>(st.node) * stride + st.idx;
      if (seen[sk] == gen && st.penalty > dist[sk] + 1e-12)
        continue;

      if (st.value >= 0 && st.idx > start && st.depth >= 2)
        emit_edges(st.idx, st.value, st.penalty, st.key, st.depth);

      const size_t idx = st.idx;
      const bool has_input = idx < n;
      const auto& kids = children(st.node);

      if (has_input) {
        for (const auto& kid : kids) {
          if (static_cast<size_t>(st.depth) + 1 > max_depth)
            break;
          const double p =
              key_cost[idx][static_cast<unsigned char>(kid.c - 'a')];
          if (p == kInf)
            continue;
          push_new(kid.node, idx + 1, st.penalty + p, st.depth + 1,
                   kid.value, &st, &kid.c, 1);
        }
        push_new(st.node, idx + 1, st.penalty + DeleteCost(idx), st.depth,
                 st.value, &st, nullptr, 0);
      }

      if (static_cast<size_t>(st.depth) + 1 <= max_depth) {
        for (const auto& kid : kids) {
          push_new(kid.node, idx, st.penalty + opts.edit_cost_insertion,
                   st.depth + 1, kid.value, &st, &kid.c, 1);
        }
      }

      if (has_input && idx + 1 < n && input[idx] == input[idx + 1] &&
          static_cast<size_t>(st.depth) + 1 <= max_depth) {
        for (const auto& kid : kids) {
          const double p =
              key_cost[idx][static_cast<unsigned char>(kid.c - 'a')];
          if (p == kInf)
            continue;
          push_new(kid.node, idx + 2,
                   st.penalty + opts.edit_cost_duplicate + p, st.depth + 1,
                   kid.value, &st, &kid.c, 1);
        }
      }

      if (has_input && idx + 1 < n && input[idx] != input[idx + 1] &&
          static_cast<size_t>(st.depth) + 2 <= max_depth) {
        const char first = input[idx + 1];
        const char second = input[idx];
        const TrieChild* k1 = nullptr;
        for (const auto& kid : kids) {
          if (kid.c == first) {
            k1 = &kid;
            break;
          }
        }
        if (k1) {
          const auto& kids2 = children(k1->node);
          for (const auto& kid2 : kids2) {
            if (kid2.c != second)
              continue;
            const char added[2] = {first, second};
            push_new(kid2.node, idx + 2,
                     st.penalty + opts.edit_cost_transposition, st.depth + 2,
                     kid2.value, &st, added, 2);
            break;
          }
        }
      }
    }
  }

  void finalize_start(size_t start,
                      std::vector<ScoredEdge>& raw,
                      std::vector<std::vector<ScoredEdge>>& vertices) {
    const double kw = ranking_weight;
    std::sort(raw.begin(), raw.end(), [kw](const ScoredEdge& a,
                                           const ScoredEdge& b) {
      if (a.end != b.end)
        return a.end < b.end;
      if (a.syllable != b.syllable)
        return a.syllable < b.syllable;
      const uint8_t sa_bits = (a.swap_out ? 1u : 0u) | (a.swap_in ? 2u : 0u);
      const uint8_t sb_bits = (b.swap_out ? 1u : 0u) | (b.swap_in ? 2u : 0u);
      if (sa_bits != sb_bits)
        return sa_bits < sb_bits;
      const double sa = a.credibility - kw * a.penalty;
      const double sb = b.credibility - kw * b.penalty;
      if (sa != sb)
        return sa > sb;
      if (a.penalty != b.penalty)
        return a.penalty < b.penalty;
      return a.type < b.type;
    });
    std::vector<ScoredEdge> filtered;
    filtered.reserve(raw.size());
    size_t i = 0;
    while (i < raw.size()) {
      size_t j = i;
      const uint8_t bits = (raw[i].swap_out ? 1u : 0u) |
                           (raw[i].swap_in ? 2u : 0u);
      while (j < raw.size() && raw[j].end == raw[i].end &&
             raw[j].syllable == raw[i].syllable &&
             (((raw[j].swap_out ? 1u : 0u) |
               (raw[j].swap_in ? 2u : 0u)) == bits))
        ++j;
      const size_t keep = std::min(kMaxSpellingVariants, j - i);
      for (size_t k = 0; k < keep; ++k)
        filtered.push_back(raw[i + k]);
      i = j;
    }
    if (filtered.size() > kMaxEdgesPerStart) {
      std::sort(filtered.begin(), filtered.end(),
                [](const ScoredEdge& a, const ScoredEdge& b) {
                  const bool na = a.type == kNormalSpelling;
                  const bool nb = b.type == kNormalSpelling;
                  if (na != nb)
                    return na > nb;
                  if (a.penalty != b.penalty)
                    return a.penalty < b.penalty;
                  if (a.credibility != b.credibility)
                    return a.credibility > b.credibility;
                  const uint8_t sa_bits =
                      (a.swap_out ? 1u : 0u) | (a.swap_in ? 2u : 0u);
                  const uint8_t sb_bits =
                      (b.swap_out ? 1u : 0u) | (b.swap_in ? 2u : 0u);
                  if (sa_bits != sb_bits)
                    return sa_bits < sb_bits;
                  if (a.end != b.end)
                    return a.end < b.end;
                  return a.syllable < b.syllable;
                });
      filtered.resize(kMaxEdgesPerStart);
    }
    vertices[start] = std::move(filtered);
  }

  // ---- context/grammar caches (per Decode call) ----
  struct GrammarContext {
    std::vector<std::string> texts;  // index 0 = sentinel none
    std::unordered_map<std::string, uint32_t> text_ids;
    std::vector<std::string> contexts;
    std::unordered_map<std::string, uint32_t> context_ids;
    std::unordered_map<uint64_t, uint32_t> pair_context;
    std::unordered_map<uint64_t, double> grammar_cache;
    Grammar* effective_grammar = nullptr;

    uint32_t intern_text(const std::string& s) {
      if (texts.empty())
        texts.emplace_back();  // index 0 = sentinel none
      if (s.empty())
        return 0;
      auto it = text_ids.find(s);
      if (it != text_ids.end())
        return it->second;
      uint32_t id = static_cast<uint32_t>(texts.size());
      texts.push_back(s);
      text_ids.emplace(s, id);
      return id;
    }
    uint32_t intern_context(const std::string& s) {
      auto it = context_ids.find(s);
      if (it != context_ids.end())
        return it->second;
      uint32_t id = static_cast<uint32_t>(contexts.size());
      contexts.push_back(s);
      context_ids.emplace(s, id);
      return id;
    }
    uint32_t context_for(uint32_t prev_word_id, uint32_t last_word_id) {
      if (last_word_id == 0)
        return 0;
      if (prev_word_id == 0)
        return intern_context(texts[last_word_id]);
      uint64_t k = (static_cast<uint64_t>(prev_word_id) << 32) | last_word_id;
      auto it = pair_context.find(k);
      if (it != pair_context.end())
        return it->second;
      uint32_t cid = intern_context(texts[prev_word_id] + texts[last_word_id]);
      pair_context.emplace(k, cid);
      return cid;
    }
    double grammar_score(uint32_t ctx_id,
                         uint32_t word_id,
                         bool is_rear,
                         ScoredLatticeStats& stats) {
      if (!effective_grammar)
        return 0.0;
      uint64_t k = (static_cast<uint64_t>(ctx_id) << 33) |
                   (static_cast<uint64_t>(word_id) << 1) |
                   (is_rear ? 1ULL : 0ULL);
      auto it = grammar_cache.find(k);
      if (it != grammar_cache.end())
        return it->second;
      ++stats.grammar_queries;
      double score =
          effective_grammar->Query(contexts[ctx_id], texts[word_id], is_rear);
      grammar_cache.emplace(k, score);
      return score;
    }
  };

  // ---- direct table-index traversal (penalty-bounded word lookup) ----
  void collect_direct_words(size_t n,
                            const Lattice& lat,
                            double word_budget,
                            Deadline& dl,
                            ScoredLatticeStats& stats,
                            GrammarContext& gc,
                            std::vector<WordOption>& options,
                            std::vector<std::vector<uint32_t>>& options_at_start) {
    if (!table)
      return;
    const table::Index* head =
        table->metadata() ? table->metadata()->index.get() : nullptr;
    if (!head)
      return;

    const double kw = ranking_weight;

    // Best spelling variant per (start, end, syllable): additive and
    // dominated by the best variant for every dictionary word.
    std::vector<std::vector<ScoredEdge>> dedup(n + 1);
    for (size_t s = 0; s < n; ++s) {
      if (lat.vertices[s].empty())
        continue;
      std::unordered_map<uint64_t, size_t> lookup;
      lookup.reserve(lat.vertices[s].size() * 2);
      for (const auto& e : lat.vertices[s]) {
        const uint64_t sbits =
            (e.swap_out ? 1ull : 0ull) | (e.swap_in ? 2ull : 0ull);
        uint64_t k = (static_cast<uint64_t>(e.end) << 34) |
                     (sbits << 32) | static_cast<uint32_t>(e.syllable);
        auto it = lookup.find(k);
        if (it == lookup.end()) {
          lookup.emplace(k, dedup[s].size());
          dedup[s].push_back(e);
        } else {
          ScoredEdge& cur = dedup[s][it->second];
          const double ns = e.credibility - kw * e.penalty;
          const double cs = cur.credibility - kw * cur.penalty;
          if (ns > cs + 1e-12 ||
              (std::abs(ns - cs) <= 1e-12 &&
               (e.penalty < cur.penalty - 1e-12 ||
                (std::abs(e.penalty - cur.penalty) <= 1e-12 &&
                 e.type < cur.type)))) {
            cur = e;
          }
        }
      }
    }

    std::vector<std::unordered_map<SyllableId, std::vector<const ScoredEdge*>>>
        by_syl(n + 1);
    for (size_t s = 0; s < n; ++s) {
      for (const auto& e : dedup[s])
        by_syl[s][e.syllable].push_back(&e);
    }

    auto find_node = [](const table::TrunkIndex& trunk,
                        SyllableId key) -> const table::TrunkIndexNode* {
      if (trunk.size == 0)
        return nullptr;
      const table::TrunkIndexNode* first = &trunk.at[0];
      const table::TrunkIndexNode* last = first + trunk.size;
      const table::TrunkIndexNode* it =
          std::lower_bound(first, last, key,
                           [](const table::TrunkIndexNode& node,
                              SyllableId k) { return node.key < k; });
      if (it != last && it->key == key)
        return it;
      return nullptr;
    };

    struct MatchRec {
      uint16_t end = 0;
      std::vector<SyllableId> code;
      double penalty = 0.0;
      double credibility = 0.0;
      double score = 0.0;
      const List<table::Entry>* entries = nullptr;
      const table::Entry* long_entry = nullptr;
      bool starts_swap_in = false;
      bool ends_swap_out = false;
    };

    const size_t max_syll = std::max<size_t>(1, kMaxWordSyllables);
    const size_t max_hom = std::max<size_t>(1, kMaxHomophones);

    for (size_t start = 0; start < n; ++start) {
      if (dedup[start].empty())
        continue;
      if (dl.force_check()) {
        stats.deadline_hit = true;
        stats.truncated = true;
        return;
      }
      std::map<std::tuple<uint16_t, std::vector<SyllableId>, uint8_t>,
               MatchRec>
          matches;
      std::vector<SyllableId> code;
      bool aborted = false;

      auto record = [&](uint16_t end,
                        double pen,
                        double cred,
                        const List<table::Entry>* entries,
                        const table::Entry* long_entry,
                        bool starts_swap_in,
                        bool ends_swap_out) {
        const uint8_t sbits =
            (starts_swap_in ? 1u : 0u) | (ends_swap_out ? 2u : 0u);
        auto key = std::make_tuple(end, code, sbits);
        const double score = cred - kw * pen;
        auto it = matches.find(key);
        bool take = (it == matches.end());
        if (!take) {
          const MatchRec& old = it->second;
          if (score > old.score + 1e-12)
            take = true;
          else if (std::abs(score - old.score) <= 1e-12 &&
                   pen < old.penalty - 1e-12)
            take = true;
        }
        if (take) {
          MatchRec rec;
          rec.end = end;
          rec.code = code;
          rec.penalty = pen;
          rec.credibility = cred;
          rec.score = score;
          rec.entries = entries;
          rec.long_entry = long_entry;
          rec.starts_swap_in = starts_swap_in;
          rec.ends_swap_out = ends_swap_out;
          if (it == matches.end())
            matches.emplace(std::move(key), std::move(rec));
          else
            it->second = std::move(rec);
        }
      };

      auto match_extra = [&](auto&& self_extra,
                             const table::LongEntry& le,
                             size_t k,
                             size_t pos,
                             double remaining,
                             double pen,
                             double cred,
                             bool starts_swap_in,
                             bool pending_swap) -> void {
        if (aborted)
          return;
        const size_t extra_len = le.extra_code.size;
        if (k >= extra_len)
          return;
        const SyllableId want = le.extra_code.at[k];
        auto found = by_syl[pos].find(want);
        if (found == by_syl[pos].end())
          return;
        for (const ScoredEdge* ep : found->second) {
          if (aborted)
            return;
          if (ep->swap_in != pending_swap)
            continue;
          if (ep->penalty > remaining + kEps)
            continue;
          if (dl.tick()) {
            aborted = true;
            stats.deadline_hit = true;
            stats.truncated = true;
            return;
          }
          code.push_back(want);
          const double np = pen + ep->penalty;
          const double nc = cred + ep->credibility;
          if (k + 1 == extra_len) {
            record(ep->end, np, nc, nullptr, &le.entry, starts_swap_in,
                   ep->swap_out);
          } else {
            self_extra(self_extra, le, k + 1, ep->end,
                       remaining - ep->penalty, np, nc, starts_swap_in,
                       ep->swap_out);
          }
          code.pop_back();
        }
      };

      auto walk_trunk = [&](auto&& self_trunk,
                            const table::TrunkIndex& trunk,
                            int depth,
                            size_t pos,
                            double remaining,
                            double pen,
                            double cred,
                            bool starts_swap_in,
                            bool pending_swap) -> void {
        if (aborted || remaining < -kEps)
          return;
        for (const ScoredEdge& e : dedup[pos]) {
          if (aborted)
            return;
          if (e.swap_in != pending_swap)
            continue;
          if (e.penalty > remaining + kEps)
            continue;
          if (dl.tick()) {
            aborted = true;
            stats.deadline_hit = true;
            stats.truncated = true;
            return;
          }
          const table::TrunkIndexNode* node = find_node(trunk, e.syllable);
          if (!node)
            continue;
          code.push_back(e.syllable);
          const double np = pen + e.penalty;
          const double nc = cred + e.credibility;
          if (node->entries.size > 0)
            record(e.end, np, nc, &node->entries, nullptr, starts_swap_in,
                   e.swap_out);
          if (node->next_level) {
            if (depth == 1) {
              if (max_syll > 2) {
                const auto& next_trunk = node->next_level->trunk();
                self_trunk(self_trunk, next_trunk, 2, e.end,
                           remaining - e.penalty, np, nc, starts_swap_in,
                           e.swap_out);
              }
            } else {
              // After three syllables the remaining dictionary entries are
              // long entries with an extra_code tail.
              const size_t extra_limit = max_syll - code.size();
              if (extra_limit > 0) {
                const auto& tail = node->next_level->tail();
                const table::LongEntry* lp =
                    tail.size ? &tail.at[0] : nullptr;
                for (size_t i = 0; i < tail.size && !aborted; ++i) {
                  const table::LongEntry& le = lp[i];
                  if (le.extra_code.size == 0 ||
                      le.extra_code.size > extra_limit)
                    continue;
                  if (dl.tick()) {
                    aborted = true;
                    stats.deadline_hit = true;
                    stats.truncated = true;
                    break;
                  }
                  match_extra(match_extra, le, 0, e.end,
                              remaining - e.penalty, np, nc, starts_swap_in,
                              e.swap_out);
                }
              }
            }
          }
          code.pop_back();
        }
      };

      // Level 1: iterate lattice syllables from `start` against head index.
      for (const ScoredEdge& e1 : dedup[start]) {
        if (aborted)
          break;
        if (e1.penalty > word_budget + kEps)
          continue;
        if (e1.syllable < 0 ||
            static_cast<size_t>(e1.syllable) >= head->size)
          continue;
        if (dl.tick()) {
          aborted = true;
          stats.deadline_hit = true;
          stats.truncated = true;
          break;
        }
        const table::HeadIndexNode& n1 = head->at[e1.syllable];
        code.push_back(e1.syllable);
        const double p1 = e1.penalty;
        const double c1 = e1.credibility;
        if (n1.entries.size > 0)
          record(e1.end, p1, c1, &n1.entries, nullptr, e1.swap_in,
                 e1.swap_out);
        if (n1.next_level && max_syll > 1) {
          const auto& trunk = n1.next_level->trunk();
          walk_trunk(walk_trunk, trunk, 1, e1.end, word_budget - p1, p1, c1,
                     e1.swap_in, e1.swap_out);
        }
        code.pop_back();
      }
      if (aborted)
        return;

      struct Cand {
        MatchRec* rec = nullptr;
        const table::Entry* ent = nullptr;
        double score = 0.0;
      };
      std::vector<std::vector<Cand>> per_end(n + 1);
      for (auto& kv : matches) {
        MatchRec& rec = kv.second;
        auto add_entry = [&](const table::Entry* ent) {
          const double sc =
              static_cast<double>(ent->weight) - kLog1e8 + rec.credibility -
              kw * rec.penalty;
          per_end[rec.end].push_back(Cand{&rec, ent, sc});
        };
        if (rec.long_entry) {
          add_entry(rec.long_entry);
          continue;
        }
        if (!rec.entries || rec.entries->size == 0)
          continue;
        const table::Entry* ep = rec.entries->at.get();
        const size_t cnt = rec.entries->size;
        if (cnt <= max_hom) {
          for (size_t i = 0; i < cnt; ++i)
            add_entry(&ep[i]);
        } else {
          std::vector<const table::Entry*> top;
          top.reserve(cnt);
          for (size_t i = 0; i < cnt; ++i)
            top.push_back(&ep[i]);
          std::partial_sort(
              top.begin(), top.begin() + max_hom, top.end(),
              [](const table::Entry* a, const table::Entry* b) {
                if (a->weight != b->weight)
                  return a->weight > b->weight;
                return a < b;
              });
          for (size_t i = 0; i < max_hom; ++i)
            add_entry(top[i]);
        }
      }

      auto cand_better = [](const Cand& a, const Cand& b) {
        if (a.score != b.score)
          return a.score > b.score;
        if (a.ent->weight != b.ent->weight)
          return a.ent->weight > b.ent->weight;
        if (a.rec->code != b.rec->code)
          return a.rec->code < b.rec->code;
        return a.ent < b.ent;
      };
      for (size_t end = 0; end <= n; ++end) {
        auto& cands = per_end[end];
        if (cands.empty())
          continue;
        if (cands.size() > kMaxOptionsPerSpan) {
          std::nth_element(cands.begin(), cands.begin() + kMaxOptionsPerSpan,
                           cands.end(), cand_better);
          cands.resize(kMaxOptionsPerSpan);
        }
        std::sort(cands.begin(), cands.end(), cand_better);
        for (const Cand& c : cands) {
          MatchRec& rec = *c.rec;
          const table::Entry& ent = *c.ent;
          const std::string text = table->GetEntryText(ent);
          if (!ValidChineseText(text))
            continue;
          std::string spelled;
          const size_t m = rec.code.size();
          for (size_t k = 0; k < m; ++k) {
            const std::string& syl = syllable_text(rec.code[k]);
            if (syl.empty()) {
              spelled.clear();
              break;
            }
            spelled += syl;
            if (spelled.size() > kMaxSpellingBytes)
              break;
          }
          if (!ValidSpellingBytes(spelled))
            continue;
          WordOption wo;
          wo.start = static_cast<uint32_t>(start);
          wo.end = static_cast<uint32_t>(rec.end);
          wo.text_id = gc.intern_text(text);
          wo.spelling = std::move(spelled);
          wo.dict_weight =
              static_cast<double>(ent.weight) - kLog1e8 + rec.credibility;
          wo.spelling_cost = rec.penalty;
          wo.starts_with_swap_in = rec.starts_swap_in;
          wo.ends_with_swap_out = rec.ends_swap_out;
          uint32_t oid = static_cast<uint32_t>(options.size());
          options.push_back(std::move(wo));
          options_at_start[start].push_back(oid);
          ++stats.word_options;
        }
      }
    }
  }

  std::vector<ScoredLatticeCandidate> Decode(const ScoredLatticeOptions& options,
                                             ScoredLatticeStats* stats_out) {
    ScoredLatticeStats stats;
    Deadline dl(options.budget_ms);
    std::vector<ScoredLatticeCandidate> result;

    opts = options;
    input = current_raw;
    const size_t n = input.size();

    auto finish = [&](std::vector<ScoredLatticeCandidate> out) {
      if (stats.deadline_hit) {
        out.clear();
        stats.truncated = true;
      }
      stats.elapsed_ms = dl.now_ms();
      if (stats_out)
        *stats_out = std::move(stats);
      return out;
    };

    if (!table || n < 3 || n > 24 || options.key_candidates.size() != n ||
        options.beam_width == 0 || options.max_spellings == 0 ||
        options.max_sentences == 0) {
      return finish({});
    }
    for (char c : input) {
      if (c < 'a' || c > 'z')
        return finish({});
    }

    ranking_weight = options.model_active
                         ? kKeyboardCostWeightModel
                         : kKeyboardCostWeightBase;

    // Per-position key costs and nearby adjacency from the query only.
    key_cost.assign(n, {});
    key_adjacent.assign(n, {});
    double max_key_cost = 0.0;
    for (size_t i = 0; i < n; ++i) {
      key_cost[i].fill(kInf);
      key_adjacent[i].fill(0);
      for (const auto& cand : options.key_candidates[i]) {
        if (cand.ch < 'a' || cand.ch > 'z')
          continue;
        if (!std::isfinite(cand.cost) || cand.cost < 0.0)
          continue;
        const unsigned char ci =
            static_cast<unsigned char>(cand.ch - 'a');
        key_cost[i][ci] = std::min(key_cost[i][ci], cand.cost);
        max_key_cost = std::max(max_key_cost, cand.cost);
        if ((cand.flags & kKeyFlagAdjacent) != 0)
          key_adjacent[i][ci] = 1;
      }
      // The literal key is always available at zero cost.
      const unsigned char actual =
          static_cast<unsigned char>(input[i] - 'a');
      key_cost[i][actual] = 0.0;
    }
    const double max_edit_cost =
        std::max({options.edit_cost_duplicate, options.edit_cost_deletion,
                  options.edit_cost_insertion,
                  options.edit_cost_nearby_deletion,
                  options.edit_cost_transposition});
    const double max_step = std::max(max_key_cost, max_edit_cost);
    // Bound per-word and lattice spelling work from the query-supplied costs:
    // up to ~3.0 in the standard Kotlin scale (two substitutions such as
    // 1.25 explicit + 1.0 adjacent = 2.25 fit, while deeper edit combinations
    // multiply trie/lookup/beam work without adding target recall). Both
    // bounds scale with query costs; no second cost scale is introduced.
    double max_word_spelling_penalty =
        std::min(kMaxCost, 1.75 * max_step);
    if (max_key_cost > 0.0) {
      max_word_spelling_penalty =
          std::min(max_word_spelling_penalty, 2.5 * max_key_cost);
    }
    const double max_edit_penalty = max_word_spelling_penalty;

    // ---- 1. weighted syllable lattice ----
    auto trie_t0 = std::chrono::steady_clock::now();
    Lattice lat;
    lat.n = n;
    lat.vertices.resize(n + 1);
    std::vector<uint8_t> reachable(n + 1, 0);
    reachable[0] = 1;
    std::vector<uint8_t> swap_out_in(n + 1, 0);

    const size_t stride = n + 1;
    std::vector<double> dist(trie_size * stride, 0.0);
    std::vector<uint32_t> seen(trie_size * stride, 0);
    uint32_t gen = 0;

    for (size_t start = 0; start < n; ++start) {
      if (dl.force_check()) {
        stats.deadline_hit = true;
        stats.truncated = true;
        break;
      }
      if (!reachable[start])
        continue;
      ++gen;
      std::vector<ScoredEdge> raw;
      search_start(start, max_edit_penalty, dl, stats, dist, seen, gen, raw);
      if (swap_out_in[start] && start >= 2) {
        ++gen;
        search_swap_in(start, max_edit_penalty, dl, stats, dist, seen, gen,
                       raw);
      }
      finalize_start(start, raw, lat.vertices);
      for (const auto& e : lat.vertices[start]) {
        if (e.end < n)
          reachable[e.end] = 1;
        if (e.swap_out && e.end <= n)
          swap_out_in[e.end] = 1;
      }
      if (stats.deadline_hit)
        break;
    }
    stats.trie_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - trie_t0)
                        .count();
    if (stats.deadline_hit)
      return finish({});

    // ---- 2. dictionary word options (direct Table index traversal) ----
    auto lookup_t0 = std::chrono::steady_clock::now();
    std::vector<WordOption> options_out;
    std::vector<std::vector<uint32_t>> options_at_start(n + 1);
    GrammarContext gc;
    gc.effective_grammar =
        (options.apply_grammar && grammar != nullptr) ? grammar : nullptr;
    stats.grammar_active = gc.effective_grammar != nullptr;
    gc.intern_context(std::string());  // index 0 sentinel

    collect_direct_words(n, lat, max_word_spelling_penalty, dl, stats, gc,
                         options_out, options_at_start);
    stats.lookup_ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - lookup_t0)
                          .count();
    if (stats.deadline_hit)
      return finish({});

    // ---- 3. beam search ----
    auto beam_t0 = std::chrono::steady_clock::now();
    std::vector<BeamState> pool;
    std::vector<std::vector<uint32_t>> buckets(n + 1);
    {
      BeamState init;
      init.prev = 0xffffffffu;
      init.option = 0xffffffffu;
      init.end_pos = 0;
      pool.push_back(init);
      buckets[0].push_back(0);
    }

    auto state_text = [&](uint32_t idx) {
      std::string s;
      std::vector<uint32_t> chain;
      for (uint32_t p = idx; p != 0xffffffffu && p < pool.size();
           p = pool[p].prev) {
        if (pool[p].option < options_out.size())
          chain.push_back(pool[p].option);
        else
          break;
      }
      for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        s += gc.texts[options_out[*it].text_id];
      return s;
    };

    auto better_state = [&](uint32_t ia, uint32_t ib) {
      const BeamState& a = pool[ia];
      const BeamState& b = pool[ib];
      if (a.rank_w != b.rank_w)
        return a.rank_w > b.rank_w;
      if (a.dict_w != b.dict_w)
        return a.dict_w > b.dict_w;
      if (a.spell_cost != b.spell_cost)
        return a.spell_cost < b.spell_cost;
      if (a.end_pos != b.end_pos)
        return a.end_pos > b.end_pos;
      return state_text(ia) < state_text(ib);
    };

    auto prune_bucket = [&](std::vector<uint32_t>& bucket) {
      if (bucket.empty())
        return;
      std::sort(bucket.begin(), bucket.end(), better_state);
      std::unordered_set<std::pair<uint64_t, uint64_t>, PairHash> seen_keys;
      seen_keys.reserve(bucket.size() * 2);
      std::vector<uint32_t> kept;
      kept.reserve(std::min(bucket.size(), options.beam_width));
      for (uint32_t id : bucket) {
        auto key = std::make_pair(pool[id].text_hash, pool[id].spelling_hash);
        if (!seen_keys.insert(key).second)
          continue;
        kept.push_back(id);
        if (kept.size() >= options.beam_width)
          break;
      }
      bucket.swap(kept);
    };

    bool beam_aborted = false;
    for (size_t pos = 0; pos <= n && !beam_aborted; ++pos) {
      if (dl.force_check()) {
        stats.deadline_hit = true;
        stats.truncated = true;
        break;
      }
      auto& bucket = buckets[pos];
      if (bucket.empty())
        continue;
      prune_bucket(bucket);
      if (pos == n)
        continue;
      const auto& opts = options_at_start[pos];
      if (opts.empty())
        continue;
      for (uint32_t sid : bucket) {
        const BeamState src = pool[sid];
        for (uint32_t oid : opts) {
          if (dl.tick()) {
            stats.deadline_hit = true;
            stats.truncated = true;
            beam_aborted = true;
            break;
          }
          const WordOption& wo = options_out[oid];
          if (wo.starts_with_swap_in != src.pending_swap)
            continue;
          double g = 0.0;
          double dict_add = wo.dict_weight;
          // A single full-span WordOption is a phrase candidate, not a Poet
          // sentence. Legacy ContextualWeighted skips grammar when there is no
          // preceding text and Poet::MakeSentences excludes the single-word
          // full-span sentence, so the phrase keeps its dictionary weight and
          // gets neither Grammar::Query nor the inactive fallback penalty.
          const bool single_phrase = (src.word_count == 0 && wo.end == n);
          if (single_phrase) {
            g = 0.0;
          } else if (stats.grammar_active) {
            uint32_t ctx_id =
                gc.context_for(src.prev_word_id, src.last_word_id);
            bool is_rear = (wo.end == n);
            g = gc.grammar_score(ctx_id, wo.text_id, is_rear, stats);
            if (!std::isfinite(g))
              continue;
          } else {
            // Legacy Grammar::Evaluate fallback round-trip: when grammar is
            // inactive the per-word constant lives in dictionary_weight so
            // total_weight == dictionary_weight and the weight scale matches
            // the legacy LC2 path.
            dict_add += kNoGrammarPenalty;
          }
          BeamState ns;
          ns.prev = sid;
          ns.option = oid;
          ns.end_pos = static_cast<uint16_t>(wo.end);
          ns.prev_word_id = src.last_word_id;
          ns.last_word_id = wo.text_id;
          ns.word_count = src.word_count + 1;
          ns.dict_w = src.dict_w + dict_add;
          ns.gram_w = src.gram_w + g;
          ns.spell_cost = src.spell_cost + wo.spelling_cost;
          ns.pending_swap = wo.ends_with_swap_out;
          // Internal rank only; spelling_cost is never folded into the
          // published total_weight.
          ns.rank_w = ns.dict_w + ns.gram_w - ranking_weight * ns.spell_cost;
          const std::string& wt = gc.texts[wo.text_id];
          ns.text_hash = fnv_append(src.text_hash, wt.data(), wt.size());
          ns.spelling_hash =
              fnv_append(src.spelling_hash, wo.spelling.data(),
                         wo.spelling.size());
          ns.spelling_hash = fnv_append(ns.spelling_hash, "\x1f", 1);
          const uint8_t swap_bits =
              (wo.starts_with_swap_in ? 1u : 0u) |
              (wo.ends_with_swap_out ? 2u : 0u);
          if (swap_bits)
            ns.spelling_hash =
                fnv_append(ns.spelling_hash,
                           reinterpret_cast<const char*>(&swap_bits), 1);
          uint32_t nid = static_cast<uint32_t>(pool.size());
          pool.push_back(ns);
          buckets[wo.end].push_back(nid);
          if (stats.expansions < std::numeric_limits<uint32_t>::max())
            ++stats.expansions;
        }
        if (beam_aborted)
          break;
      }
    }
    stats.beam_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - beam_t0)
                        .count();
    if (stats.deadline_hit)
      return finish({});

    // ---- 4. collect full-coverage candidates ----
    struct RawCandidate {
      ScoredLatticeCandidate cand;
      double effective = 0.0;
    };
    std::vector<RawCandidate> raw_candidates;
    if (!buckets[n].empty()) {
      prune_bucket(buckets[n]);
      for (uint32_t id : buckets[n]) {
        const BeamState& st = pool[id];
        if (st.end_pos != n || st.pending_swap)
          continue;
        std::vector<uint32_t> chain;
        for (uint32_t p = id; p != 0xffffffffu && p < pool.size();
             p = pool[p].prev) {
          if (pool[p].option < options_out.size())
            chain.push_back(pool[p].option);
        }
        std::reverse(chain.begin(), chain.end());
        if (chain.empty())
          continue;
        ScoredLatticeCandidate cand;
        for (uint32_t oid : chain) {
          const WordOption& wo = options_out[oid];
          cand.text += gc.texts[wo.text_id];
          cand.spelling += wo.spelling;
        }
        cand.covered_len = n;
        if (!ValidChineseText(cand.text) || !ValidSpellingBytes(cand.spelling))
          continue;
        // Actual spelling carries no spelling cost.
        double spell_cost =
            (cand.spelling == input) ? 0.0 : st.spell_cost;
        if (!std::isfinite(spell_cost) || spell_cost < 0.0 ||
            spell_cost > kMaxCost)
          continue;
        double dict_w = st.dict_w;
        if (!std::isfinite(dict_w) || dict_w > 0.0 ||
            dict_w <= kWeightFloor)
          continue;
        double gram_w = stats.grammar_active ? st.gram_w : 0.0;
        if (!std::isfinite(gram_w) || gram_w <= kWeightFloor ||
            gram_w > kMaxGrammarBonus)
          continue;
        // total_weight is exactly dictionary_weight + grammar_weight. A
        // grammar_weight may be positive (octagram collocation bonus), but
        // total_weight must stay in (WEIGHT_FLOOR, 0].
        const double total_w = dict_w + gram_w;
        if (!std::isfinite(total_w) || total_w > 0.0 ||
            total_w <= kWeightFloor)
          continue;
        cand.dictionary_weight = dict_w;
        cand.grammar_weight = gram_w;
        cand.total_weight = total_w;
        cand.spelling_cost = spell_cost;
        cand.secondary = false;
        RawCandidate rc;
        rc.effective = total_w - ranking_weight * spell_cost;
        rc.cand = std::move(cand);
        raw_candidates.push_back(std::move(rc));
      }
    }
    std::sort(raw_candidates.begin(), raw_candidates.end(),
              [](const RawCandidate& a, const RawCandidate& b) {
                if (a.effective != b.effective)
                  return a.effective > b.effective;
                if (a.cand.spelling != b.cand.spelling)
                  return a.cand.spelling < b.cand.spelling;
                if (a.cand.text != b.cand.text)
                  return a.cand.text < b.cand.text;
                if (a.cand.dictionary_weight != b.cand.dictionary_weight)
                  return a.cand.dictionary_weight > b.cand.dictionary_weight;
                return a.cand.spelling_cost < b.cand.spelling_cost;
              });

    std::unordered_set<std::string> spellings;
    for (auto& rc : raw_candidates) {
      if (result.size() >= options.max_sentences)
        break;
      const bool secondary = spellings.count(rc.cand.spelling) != 0;
      if (!secondary) {
        if (spellings.size() >= options.max_spellings)
          continue;
        spellings.insert(rc.cand.spelling);
      }
      rc.cand.secondary = secondary;
      result.push_back(std::move(rc.cand));
    }

    if (dl.force_check()) {
      stats.deadline_hit = true;
      stats.truncated = true;
    }
    return finish(std::move(result));
  }

  // Set by Decode wrapper before invoking the implementation.
  std::string current_raw;
};

ScoredLatticeDecoder::ScoredLatticeDecoder(Dictionary* dictionary,
                                           Prism* prism,
                                           Grammar* grammar,
                                           ScoredLatticeOptions options)
    : impl_(std::make_unique<Impl>(dictionary, prism, grammar)),
      options_(std::move(options)),
      dictionary_(dictionary),
      prism_(prism),
      grammar_(grammar) {}

ScoredLatticeDecoder::~ScoredLatticeDecoder() = default;

std::vector<ScoredLatticeCandidate> ScoredLatticeDecoder::Decode(
    const std::string& raw, ScoredLatticeStats* stats) {
  if (!impl_ || !dictionary_ || !prism_ || !dictionary_->loaded()) {
    if (stats)
      *stats = ScoredLatticeStats{};
    return {};
  }
  impl_->current_raw = raw;
  return impl_->Decode(options_, stats);
}

}  // namespace rime
