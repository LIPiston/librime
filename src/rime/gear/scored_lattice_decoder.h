//
// Copyright Rime Developers
// Distributed under the BSD License
//
// Side-path scored lattice decoder for the private lince corrected-decode ABI.
// Reads only the already-loaded read-only Dictionary/Prism/Table and an
// optional Grammar object. Never constructs or touches ScriptTranslator,
// Memory, UserDictionary, Context, or any writable session state.
//
#ifndef RIME_SCORED_LATTICE_DECODER_H_
#define RIME_SCORED_LATTICE_DECODER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rime {

class Dictionary;
class Grammar;
class Prism;

struct ScoredLatticeKeyCandidate {
  char ch = 0;
  double cost = 0.0;
  uint32_t flags = 0;
};

struct ScoredLatticeOptions {
  // One entry per raw byte: candidates[i] describes possible intended keys
  // for raw[i], with cost 0 for the literal key. Costs are supplied by the
  // caller (no second hardcoded cost set lives in the decoder).
  std::vector<std::vector<ScoredLatticeKeyCandidate>> key_candidates;
  double edit_cost_duplicate = 1.0;
  double edit_cost_deletion = 1.5;
  double edit_cost_insertion = 1.75;
  double edit_cost_nearby_deletion = 1.25;
  double edit_cost_transposition = 1.25;
  size_t beam_width = 16;
  size_t max_spellings = 32;
  size_t max_sentences = 16;
  double budget_ms = 24.0;
  bool model_active = false;
  bool apply_grammar = false;
};

struct ScoredLatticeCandidate {
  std::string text;
  // Concatenated canonical syllable texts, e.g. "nifangxin".
  std::string spelling;
  // ABI v1 contract: total_weight == dictionary_weight + grammar_weight;
  // spelling_cost is reported independently and is never folded into it.
  // dictionary_weight and total_weight are <= 0; grammar_weight may be
  // finite positive (WEIGHT_FLOOR, +100] when grammar is active.
  double total_weight = 0.0;
  double dictionary_weight = 0.0;
  double grammar_weight = 0.0;
  double spelling_cost = 0.0;
  size_t covered_len = 0;
  bool secondary = false;
};

struct ScoredLatticeStats {
  bool deadline_hit = false;
  bool truncated = false;
  bool grammar_active = false;
  uint32_t expansions = 0;
  double elapsed_ms = 0.0;
  double trie_ms = 0.0;
  double lookup_ms = 0.0;
  double beam_ms = 0.0;
  size_t grammar_queries = 0;
  size_t word_options = 0;
};

class ScoredLatticeDecoder {
 public:
  ScoredLatticeDecoder(Dictionary* dictionary,
                       Prism* prism,
                       Grammar* grammar,
                       ScoredLatticeOptions options);
  ~ScoredLatticeDecoder();

  ScoredLatticeDecoder(const ScoredLatticeDecoder&) = delete;
  ScoredLatticeDecoder& operator=(const ScoredLatticeDecoder&) = delete;

  // Decodes `raw` (lower-case ASCII only) using one shared deadline.
  // Returns full-coverage candidates only. On deadline expiry returns empty
  // and sets stats->deadline_hit.
  std::vector<ScoredLatticeCandidate> Decode(
      const std::string& raw,
      ScoredLatticeStats* stats = nullptr);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  ScoredLatticeOptions options_;

  Dictionary* dictionary_ = nullptr;
  Prism* prism_ = nullptr;
  Grammar* grammar_ = nullptr;
};

}  // namespace rime

#endif  // RIME_SCORED_LATTICE_DECODER_H_
