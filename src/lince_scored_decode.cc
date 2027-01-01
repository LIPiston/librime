// lince_scored_decode.cc — implementation of the private lince scored decode
// C ABI v1. P1 skeleton: validates the complete request contract and the
// session privacy gate, then reports UNSUPPORTED without allocating any
// candidate or touching session/options/user data.

#include "lince_scored_decode.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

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

bool ValidKeyCandidateFlags(uint32_t flags) {
  if (flags == 0u)
    return false;
  return (flags & ~static_cast<uint32_t>(LINCE_KEY_FLAG_KNOWN_MASK)) == 0u;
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
  if (ResultCovers(result, offsetof(Result, candidate_count),
                   sizeof(result->candidate_count)))
    result->candidate_count = 0;
  if (ResultCovers(result, offsetof(Result, strings_bytes),
                   sizeof(result->strings_bytes)))
    result->strings_bytes = 0;
  if (ResultCovers(result, offsetof(Result, candidates),
                   sizeof(result->candidates)))
    result->candidates = nullptr;
  if (ResultCovers(result, offsetof(Result, strings),
                   sizeof(result->strings)))
    result->strings = nullptr;
}

int32_t lince_scored_decode_query(const lince_scored_query_v1* query,
                                  lince_scored_result_v1* result) {
  const int32_t kInvalid = LINCE_SCORED_STATUS_INVALID_ARGUMENT;
  const int32_t kUnsupported = LINCE_SCORED_STATUS_UNSUPPORTED;
  const int32_t kPrivacy = LINCE_SCORED_STATUS_PRIVACY_REQUIRED;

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
  const RimeSessionId session = static_cast<RimeSessionId>(query->session);
  if (session == 0 || !api->find_session(session))
    return Fail(result, kPrivacy);
  char schema_id[256];
  std::memset(schema_id, 0, sizeof(schema_id));
  if (!api->get_current_schema(session, schema_id, sizeof(schema_id)))
    return Fail(result, kUnsupported);
  schema_id[sizeof(schema_id) - 1] = '\0';
  if (std::strcmp(schema_id, "lince") != 0)
    return Fail(result, kUnsupported);
  if (!api->get_option(session, "private_mode") ||
      !api->get_option(session, "_no_learning"))
    return Fail(result, kPrivacy);

  // P1 skeleton: validation passed; the decoder itself is not wired yet.
  return Fail(result, kUnsupported);
}

}  // extern "C"
