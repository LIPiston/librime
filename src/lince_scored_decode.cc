// lince_scored_decode.cc — implementation of the private lince scored decode
// C ABI v1. Validates the complete request contract and session privacy gate,
// then runs the read-only ScoredLatticeDecoder and returns one allocation for
// candidates and one for strings. Never touches session/input/options/user data
// and never logs raw input, spellings or candidate text.

#include "lince_scored_decode.h"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <rime/config.h>
#include <rime/dict/dictionary.h>
#include <rime/dict/prism.h>
#include <rime/dict/table.h>
#include <rime/engine.h>
#include <rime/gear/grammar.h>
#include <rime/gear/scored_lattice_decoder.h>
#include <rime/resource.h>
#include <rime/schema.h>
#include <rime/service.h>

#include "rime_api.h"

namespace {

constexpr int32_t kQueryDataSize =
    static_cast<int32_t>(sizeof(lince_scored_query_v1) - sizeof(int32_t));
constexpr int32_t kResultDataSize =
    static_cast<int32_t>(sizeof(lince_scored_result_v1) - sizeof(int32_t));

// A result slot may declare a smaller data_size than the v1 layout. Only
// fields whose last byte lies inside the declared header are ever touched.
bool ResultCovers(const lince_scored_result_v1* result,
                  std::size_t offset,
                  std::size_t size) {
  if (result == nullptr || result->data_size < 0)
    return false;
  const std::uint64_t declared =
      sizeof(result->data_size) + static_cast<std::uint64_t>(result->data_size);
  return declared >= static_cast<std::uint64_t>(offset) + size;
}

bool ValidCost(double value) {
  return std::isfinite(value) && value >= 0.0 &&
         value <= LINCE_SCORED_MAX_COST;
}

bool ValidDictionaryWeight(double value) {
  return std::isfinite(value) && value <= 0.0 &&
         value > LINCE_SCORED_WEIGHT_FLOOR;
}

bool ValidTotalWeight(double value) {
  return std::isfinite(value) && value <= 0.0 &&
         value > LINCE_SCORED_WEIGHT_FLOOR;
}

bool ValidGrammarWeight(double value) {
  return std::isfinite(value) &&
         value > LINCE_SCORED_WEIGHT_FLOOR &&
         value <= LINCE_SCORED_MAX_GRAMMAR_BONUS;
}

// Non-OK results are all-or-nothing: no candidate or string buffer is exposed.
void ClearOutputs(lince_scored_result_v1* result) {
  using Result = lince_scored_result_v1;
  if (ResultCovers(result, offsetof(Result, candidate_count),
                   sizeof(result->candidate_count)))
    result->candidate_count = 0;
  if (ResultCovers(result, offsetof(Result, candidate_stride),
                   sizeof(result->candidate_stride)))
    result->candidate_stride = 0;
  if (ResultCovers(result, offsetof(Result, strings_bytes),
                   sizeof(result->strings_bytes)))
    result->strings_bytes = 0;
  if (ResultCovers(result, offsetof(Result, expansions),
                   sizeof(result->expansions)))
    result->expansions = 0;
  if (ResultCovers(result, offsetof(Result, budget_exhausted),
                   sizeof(result->budget_exhausted)))
    result->budget_exhausted = 0;
  if (ResultCovers(result, offsetof(Result, grammar_active),
                   sizeof(result->grammar_active)))
    result->grammar_active = 0;
  if (ResultCovers(result, offsetof(Result, elapsed_us),
                   sizeof(result->elapsed_us)))
    result->elapsed_us = 0;
  if (ResultCovers(result, offsetof(Result, candidates),
                   sizeof(result->candidates)))
    result->candidates = nullptr;
  if (ResultCovers(result, offsetof(Result, strings),
                   sizeof(result->strings)))
    result->strings = nullptr;
}

int32_t Fail(lince_scored_result_v1* result, int32_t status) {
  if (result == nullptr)
    return status;
  // status is only written when the caller's data_size covers offset 8..11.
  if (ResultCovers(result, offsetof(lince_scored_result_v1, status),
                   sizeof(result->status)))
    result->status = status;
  ClearOutputs(result);
  return status;
}

int32_t FailBudget(lince_scored_result_v1* result) {
  const int32_t status = Fail(result, LINCE_SCORED_STATUS_BUDGET_EXHAUSTED);
  if (ResultCovers(result, offsetof(lince_scored_result_v1, budget_exhausted),
                   sizeof(result->budget_exhausted)))
    result->budget_exhausted = 1;
  return status;
}

bool ValidKeyCandidateFlags(uint32_t flags) {
  if (flags == 0u)
    return false;
  return (flags & ~static_cast<uint32_t>(LINCE_KEY_FLAG_KNOWN_MASK)) == 0u;
}

bool ValidSpellingBytes(const std::string& s) {
  if (s.size() < 2 || s.size() > LINCE_SCORED_MAX_SPELLING_BYTES)
    return false;
  for (unsigned char c : s) {
    if (!((c >= 'a' && c <= 'z') || c == '\'' || c == ';'))
      return false;
  }
  return true;
}

// Strict UTF-8 with every code point >= U+2E80 (same rule as DirectRime).
bool ValidChineseText(const std::string& s) {
  if (s.empty() || s.size() > LINCE_SCORED_MAX_TEXT_BYTES)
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

bool ValidCandidateWeights(const rime::ScoredLatticeCandidate& candidate,
                           bool grammar_active) {
  if (!ValidDictionaryWeight(candidate.dictionary_weight) ||
      !ValidTotalWeight(candidate.total_weight) ||
      !ValidGrammarWeight(candidate.grammar_weight) ||
      !ValidCost(candidate.spelling_cost))
    return false;
  if (!grammar_active) {
    if (candidate.grammar_weight != 0.0)
      return false;
    if (candidate.total_weight != candidate.dictionary_weight)
      return false;
  } else if (std::fabs(candidate.total_weight -
                       (candidate.dictionary_weight +
                        candidate.grammar_weight)) > 1e-6) {
    return false;
  }
  return true;
}

struct PreparedCandidate {
  const rime::ScoredLatticeCandidate* src = nullptr;
  uint32_t spelling_off = 0;
  uint32_t spelling_len = 0;
  uint32_t text_off = 0;
  uint32_t text_len = 0;
  uint32_t flags = 0;
};

// Builds and publishes the OK result. Allocates exactly two blocks: one for
// candidates and one for strings; on failure both are freed and status is
// INTERNAL with no residual output.
int32_t PublishOk(lince_scored_query_v1 const* query,
                  lince_scored_result_v1* result,
                  const std::vector<rime::ScoredLatticeCandidate>& decoded,
                  bool grammar_active,
                  uint32_t expansions,
                  uint64_t elapsed_us) {
  using Candidate = lince_scored_candidate_v1;
  PreparedCandidate prepared[LINCE_SCORED_MAX_MAX_SENTENCES];
  size_t count = 0;
  uint32_t strings_bytes = 0;
  std::vector<std::string> seen_spellings;
  seen_spellings.reserve(decoded.size());
  for (const auto& candidate : decoded) {
    if (count >= query->max_sentences ||
        count >= LINCE_SCORED_MAX_MAX_SENTENCES)
      break;
    if (candidate.covered_len != query->raw_len)
      continue;
    if (!ValidChineseText(candidate.text) ||
        !ValidSpellingBytes(candidate.spelling))
      continue;
    if (!ValidCandidateWeights(candidate, grammar_active))
      continue;
    if (candidate.spelling == std::string(query->raw, query->raw_len) &&
        candidate.spelling_cost != 0.0)
      continue;
    bool secondary = false;
    bool seen = false;
    for (const auto& spelling : seen_spellings) {
      if (spelling == candidate.spelling) {
        seen = true;
        break;
      }
    }
    if (!seen) {
      if (seen_spellings.size() >= query->max_spellings)
        continue;
      seen_spellings.push_back(candidate.spelling);
    } else {
      secondary = true;
    }
    const uint32_t spelling_len =
        static_cast<uint32_t>(candidate.spelling.size());
    const uint32_t text_len = static_cast<uint32_t>(candidate.text.size());
    const uint64_t next_bytes =
        static_cast<uint64_t>(strings_bytes) + spelling_len + text_len;
    if (next_bytes > LINCE_SCORED_MAX_STRINGS_BYTES)
      break;
    PreparedCandidate& prepared_item = prepared[count++];
    prepared_item.src = &candidate;
    prepared_item.spelling_off = strings_bytes;
    prepared_item.spelling_len = spelling_len;
    strings_bytes += spelling_len;
    prepared_item.text_off = strings_bytes;
    prepared_item.text_len = text_len;
    strings_bytes += text_len;
    prepared_item.flags = secondary ? LINCE_SCORED_CAND_SECONDARY : 0u;
  }

  Candidate* candidates = nullptr;
  char* strings = nullptr;
  if (count > 0) {
    candidates = static_cast<Candidate*>(
        std::malloc(count * sizeof(Candidate)));
    if (candidates == nullptr)
      return Fail(result, LINCE_SCORED_STATUS_INTERNAL);
    if (strings_bytes > 0) {
      strings = static_cast<char*>(std::malloc(strings_bytes));
      if (strings == nullptr) {
        std::free(candidates);
        return Fail(result, LINCE_SCORED_STATUS_INTERNAL);
      }
    }
  }
  if (strings != nullptr) {
    size_t offset = 0;
    for (size_t i = 0; i < count; ++i) {
      const PreparedCandidate& item = prepared[i];
      std::memcpy(strings + offset, item.src->spelling.data(),
                  item.spelling_len);
      offset += item.spelling_len;
      std::memcpy(strings + offset, item.src->text.data(), item.text_len);
      offset += item.text_len;
    }
  }
  for (size_t i = 0; i < count; ++i) {
    const PreparedCandidate& item = prepared[i];
    Candidate& out = candidates[i];
    out.spelling_off = item.spelling_off;
    out.spelling_len = item.spelling_len;
    out.text_off = item.text_off;
    out.text_len = item.text_len;
    out.covered_len = query->raw_len;
    out.flags = item.flags;
    out.total_weight = item.src->total_weight;
    out.dictionary_weight = item.src->dictionary_weight;
    out.grammar_weight = item.src->grammar_weight;
    out.spelling_cost = item.src->spelling_cost;
  }

  result->status = LINCE_SCORED_STATUS_OK;
  result->flags = 0;
  result->candidate_count = static_cast<uint32_t>(count);
  result->candidate_stride = static_cast<uint32_t>(sizeof(Candidate));
  result->strings_bytes = strings_bytes;
  result->expansions = expansions;
  result->budget_exhausted = 0;
  result->grammar_active = grammar_active ? 1u : 0u;
  result->elapsed_us = elapsed_us;
  result->candidates = count > 0 ? candidates : nullptr;
  result->strings = strings_bytes > 0 ? strings : nullptr;
  return LINCE_SCORED_STATUS_OK;
}

}  // namespace

extern "C" {

uint32_t lince_scored_decode_abi_version(void) {
  return LINCE_SCORED_DECODE_ABI_VERSION;
}

void lince_scored_decode_free(lince_scored_result_v1* result) {
  if (result == nullptr)
    return;
  using Result = lince_scored_result_v1;
  if (ResultCovers(result, offsetof(Result, candidates),
                   sizeof(result->candidates)) &&
      result->candidates != nullptr) {
    std::free(const_cast<lince_scored_candidate_v1*>(result->candidates));
    result->candidates = nullptr;
  }
  if (ResultCovers(result, offsetof(Result, strings),
                   sizeof(result->strings)) &&
      result->strings != nullptr) {
    std::free(const_cast<char*>(result->strings));
    result->strings = nullptr;
  }
  if (ResultCovers(result, offsetof(Result, candidate_count),
                   sizeof(result->candidate_count)))
    result->candidate_count = 0;
  if (ResultCovers(result, offsetof(Result, strings_bytes),
                   sizeof(result->strings_bytes)))
    result->strings_bytes = 0;
}

int32_t lince_scored_decode_query(const lince_scored_query_v1* query,
                                  lince_scored_result_v1* result) {
  const int32_t kInvalid = LINCE_SCORED_STATUS_INVALID_ARGUMENT;
  const int32_t kUnsupported = LINCE_SCORED_STATUS_UNSUPPORTED;
  const int32_t kPrivacy = LINCE_SCORED_STATUS_PRIVACY_REQUIRED;
  const int32_t kInternal = LINCE_SCORED_STATUS_INTERNAL;

  // 1-2. NULL pointers. A NULL result cannot receive a status.
  if (result == nullptr)
    return kInvalid;
  if (query == nullptr)
    return Fail(result, kInvalid);

  // 3. Exact v1 header shape and ABI version.
  if (query->data_size != kQueryDataSize)
    return Fail(result, kInvalid);
  if (result->data_size != kResultDataSize)
    return Fail(result, kInvalid);
  if (query->abi_version != LINCE_SCORED_DECODE_ABI_VERSION ||
      result->abi_version != LINCE_SCORED_DECODE_ABI_VERSION)
    return Fail(result, kInvalid);

  // 4. Unknown flag bits in the query and result headers.
  if ((query->flags &
       ~static_cast<uint32_t>(LINCE_SCORED_QUERY_KNOWN_FLAGS)) != 0u)
    return Fail(result, kInvalid);
  if (result->flags != 0u)
    return Fail(result, kInvalid);

  // 5. Scalar bounds and non-NULL array pointers.
  const uint32_t raw_len = query->raw_len;
  const uint32_t key_count = query->key_count;
  const uint32_t key_candidate_count = query->key_candidate_count;
  if (raw_len < 1u || raw_len > LINCE_SCORED_MAX_RAW_LEN)
    return Fail(result, kInvalid);
  if (key_count != raw_len)
    return Fail(result, kInvalid);
  if (key_candidate_count < 1u ||
      key_candidate_count > LINCE_SCORED_MAX_KEY_CANDIDATES)
    return Fail(result, kInvalid);
  if (query->max_spellings < 1u ||
      query->max_spellings > LINCE_SCORED_MAX_MAX_SPELLINGS)
    return Fail(result, kInvalid);
  if (query->max_sentences < 1u ||
      query->max_sentences > LINCE_SCORED_MAX_MAX_SENTENCES)
    return Fail(result, kInvalid);
  if (query->beam_width < 1u ||
      query->beam_width > LINCE_SCORED_MAX_BEAM_WIDTH)
    return Fail(result, kInvalid);
  if (query->budget_ms < 1u || query->budget_ms > LINCE_SCORED_MAX_BUDGET_MS)
    return Fail(result, kInvalid);
  if (query->raw == nullptr || query->key_offsets == nullptr ||
      query->key_chars == nullptr || query->key_costs == nullptr ||
      query->key_flags == nullptr)
    return Fail(result, kInvalid);

  // 6. Flat key candidate tables: offsets, per-key counts, flags and costs.
  if (query->key_offsets[0] != 0u)
    return Fail(result, kInvalid);
  if (query->key_offsets[key_count] != key_candidate_count)
    return Fail(result, kInvalid);
  for (uint32_t key = 0; key < key_count; ++key) {
    const uint32_t start = query->key_offsets[key];
    const uint32_t end = query->key_offsets[key + 1];
    if (start > end)
      return Fail(result, kInvalid);
    if (end > key_candidate_count)
      return Fail(result, kInvalid);
    const uint32_t count = end - start;
    if (count < 1u || count > LINCE_SCORED_MAX_KEY_CANDIDATES_PER_KEY)
      return Fail(result, kInvalid);

    bool has_actual = false;
    uint8_t actual_char = 0u;
    double actual_cost = 0.0;
    for (uint32_t index = start; index < end; ++index) {
      const double cost = query->key_costs[index];
      if (!ValidCost(cost))
        return Fail(result, kInvalid);
      const uint32_t flags = query->key_flags[index];
      if (!ValidKeyCandidateFlags(flags))
        return Fail(result, kInvalid);
      if ((flags & LINCE_KEY_FLAG_ACTUAL) == 0u)
        continue;
      if (has_actual)
        return Fail(result, kInvalid);
      has_actual = true;
      actual_char = query->key_chars[index];
      actual_cost = cost;
    }
    if (!has_actual)
      return Fail(result, kInvalid);
    if (actual_cost != 0.0)
      return Fail(result, kInvalid);
    if (actual_char != static_cast<uint8_t>(query->raw[key]))
      return Fail(result, kInvalid);
  }

  // 7. Edit cost parameters.
  if (!ValidCost(query->edit_cost_duplicate) ||
      !ValidCost(query->edit_cost_deletion) ||
      !ValidCost(query->edit_cost_insertion) ||
      !ValidCost(query->edit_cost_nearby_deletion) ||
      !ValidCost(query->edit_cost_transposition))
    return Fail(result, kInvalid);

  // 8. Decoder capability: v1 only accepts lower-case ASCII raw of 3..24
  // bytes. This is a capability rejection, not a malformed request.
  if (raw_len < 3u || raw_len > 24u)
    return Fail(result, kUnsupported);
  for (uint32_t index = 0; index < raw_len; ++index) {
    const unsigned char raw_char = static_cast<unsigned char>(query->raw[index]);
    if (raw_char < 'a' || raw_char > 'z')
      return Fail(result, kUnsupported);
  }
  for (uint32_t index = 0; index < key_candidate_count; ++index) {
    const uint8_t key_char = query->key_chars[index];
    if (key_char < 'a' || key_char > 'z')
      return Fail(result, kInvalid);
  }

  // 9. Read-only session privacy gate. Fail closed when the API or session is
  // unavailable or the session is not both private and non-learning.
  RimeApi* api = rime_get_api();
  if (api == nullptr || !RIME_API_AVAILABLE(api, find_session) ||
      !RIME_API_AVAILABLE(api, get_option) ||
      !RIME_API_AVAILABLE(api, get_current_schema))
    return Fail(result, kPrivacy);
  const RimeSessionId session_id = static_cast<RimeSessionId>(query->session);
  if (session_id == 0 || !api->find_session(session_id))
    return Fail(result, kPrivacy);
  char schema_id[256];
  std::memset(schema_id, 0, sizeof(schema_id));
  if (!api->get_current_schema(session_id, schema_id, sizeof(schema_id)))
    return Fail(result, kUnsupported);
  schema_id[sizeof(schema_id) - 1] = '\0';
  if (std::strcmp(schema_id, "lince") != 0)
    return Fail(result, kUnsupported);
  if (!api->get_option(session_id, "private_mode") ||
      !api->get_option(session_id, "_no_learning"))
    return Fail(result, kPrivacy);

  // 10. Read-only resource snapshot and side-path decode.
  try {
    auto* service = &rime::Service::instance();
    rime::an<rime::Session> session =
        service->GetSession(static_cast<rime::SessionId>(query->session));
    if (!session || !session->engine())
      return Fail(result, kPrivacy);
    rime::Dictionary* dictionary =
        session->engine()->primary_dictionary();
    if (!dictionary || !dictionary->loaded() || dictionary->tables().empty())
      return Fail(result, kUnsupported);
    rime::Prism* prism = dictionary->prism().get();
    rime::Table* table = dictionary->primary_table().get();
    if (!prism || !table || !table->IsOpen())
      return Fail(result, kUnsupported);

    const bool model_active =
        (query->flags & LINCE_SCORED_QUERY_MODEL_ACTIVE) != 0;
    const bool suppress_grammar =
        (query->flags & LINCE_SCORED_QUERY_SUPPRESS_GRAMMAR) != 0;
    const bool want_grammar = model_active && !suppress_grammar;

    std::unique_ptr<rime::Grammar> grammar;
    if (want_grammar) {
      rime::Schema* schema = session->schema();
      rime::Config* config = schema ? schema->config() : nullptr;
      std::string language;
      if (!config ||
          !config->GetString("grammar/language", &language) ||
          language.empty())
        return Fail(result, kUnsupported);
      auto* grammar_component = rime::Grammar::Require("grammar");
      if (!grammar_component)
        return Fail(result, kUnsupported);
      rime::ResourceType gram_type{"gram_db", "", ".gram"};
      std::unique_ptr<rime::ResourceResolver> resolver(
          service->CreateResourceResolver(gram_type));
      if (!resolver)
        return Fail(result, kUnsupported);
      std::error_code ec;
      if (!std::filesystem::exists(resolver->ResolvePath(language), ec) || ec)
        return Fail(result, kUnsupported);
      grammar.reset(grammar_component->Create(config));
      if (!grammar)
        return Fail(result, kInternal);
    }

    rime::ScoredLatticeOptions options;
    options.key_candidates.resize(raw_len);
    for (uint32_t key = 0; key < raw_len; ++key) {
      const uint32_t start = query->key_offsets[key];
      const uint32_t end = query->key_offsets[key + 1];
      auto& list = options.key_candidates[key];
      list.reserve(end - start);
      for (uint32_t index = start; index < end; ++index) {
        rime::ScoredLatticeKeyCandidate candidate;
        candidate.ch = static_cast<char>(query->key_chars[index]);
        candidate.cost = query->key_costs[index];
        candidate.flags = query->key_flags[index];
        list.push_back(candidate);
      }
    }
    options.edit_cost_duplicate = query->edit_cost_duplicate;
    options.edit_cost_deletion = query->edit_cost_deletion;
    options.edit_cost_insertion = query->edit_cost_insertion;
    options.edit_cost_nearby_deletion = query->edit_cost_nearby_deletion;
    options.edit_cost_transposition = query->edit_cost_transposition;
    options.beam_width = query->beam_width;
    options.max_spellings = query->max_spellings;
    options.max_sentences = query->max_sentences;
    options.budget_ms = query->budget_ms;
    options.model_active = model_active;
    options.apply_grammar = want_grammar && grammar != nullptr;

    const auto started = std::chrono::steady_clock::now();
    rime::ScoredLatticeDecoder decoder(dictionary, prism, grammar.get(),
                                       std::move(options));
    rime::ScoredLatticeStats stats;
    std::vector<rime::ScoredLatticeCandidate> decoded = decoder.Decode(
        std::string(query->raw, raw_len), &stats);
    if (stats.deadline_hit)
      return FailBudget(result);
    const uint64_t elapsed_us =
        static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - started)
                .count());
    const bool grammar_active = stats.grammar_active;
    return PublishOk(query, result, decoded, grammar_active, stats.expansions,
                     elapsed_us);
  } catch (...) {
    return Fail(result, kInternal);
  }
}

}  // extern "C"
