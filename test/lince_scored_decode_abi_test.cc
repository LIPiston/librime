// Contract tests for the private lince scored decode C ABI v1.
// Covers F2 §3.1 rules 1-9 validation, session privacy gate, all-or-nothing
// zero-candidate guarantees, free() idempotence and read-only side effects.

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <rime_api.h>
#include <lince_scored_decode.h>

namespace {

constexpr int32_t kQueryDataSize = static_cast<int32_t>(
    sizeof(lince_scored_query_v1) - sizeof(int32_t));
constexpr int32_t kResultDataSize = static_cast<int32_t>(
    sizeof(lince_scored_result_v1) - sizeof(int32_t));

constexpr int32_t kInvalid = LINCE_SCORED_STATUS_INVALID_ARGUMENT;
constexpr int32_t kUnsupported = LINCE_SCORED_STATUS_UNSUPPORTED;
constexpr int32_t kPrivacy = LINCE_SCORED_STATUS_PRIVACY_REQUIRED;

lince_scored_result_v1 InitResult() {
  lince_scored_result_v1 result = LINCE_SCORED_RESULT_V1_INIT;
  return result;
}

struct GuardedResult {
  lince_scored_result_v1 result;
  uint32_t guard[8];
};

struct LogCapture {
  std::string messages;
};

void CaptureRimeLog(void* user_data,
                    RimeLogLevel,
                    const char*,
                    int,
                    const char* message) {
  auto* capture = static_cast<LogCapture*>(user_data);
  if (capture != nullptr && message != nullptr) {
    capture->messages.append(message);
    capture->messages.push_back('\n');
  }
}

using UserDbSnapshot =
    std::map<std::string,
             std::pair<std::uintmax_t, std::filesystem::file_time_type>>;

UserDbSnapshot SnapshotUserDb() {
  UserDbSnapshot snapshot;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(".", ec)) {
    if (ec)
      break;
    const std::string name = entry.path().filename().string();
    if (name.find(".userdb") == std::string::npos)
      continue;
    const std::uintmax_t size = entry.file_size(ec);
    if (ec)
      continue;
    const auto mtime = std::filesystem::last_write_time(entry.path(), ec);
    if (ec)
      continue;
    snapshot.emplace(name, std::make_pair(size, mtime));
  }
  return snapshot;
}

class TestSession {
 public:
  explicit TestSession(RimeApi* api) : api_(api) {}
  ~TestSession() {
    if (api_ != nullptr && id_ != 0)
      api_->destroy_session(id_);
  }
  TestSession(const TestSession&) = delete;
  TestSession& operator=(const TestSession&) = delete;

  bool Open(const std::string& schema_id,
            bool private_mode,
            bool no_learning) {
    if (api_ == nullptr)
      return false;
    const std::string file = schema_id + ".schema.yaml";
    {
      std::ofstream out(file);
      out << "schema:\n  schema_id: " << schema_id
          << "\n  name: " << schema_id << "\n";
      if (!out)
        return false;
    }
    id_ = api_->create_session();
    const bool created = id_ != 0;
    bool selected = false;
    if (created)
      selected = api_->select_schema(id_, schema_id.c_str());
    std::remove(file.c_str());
    if (!created || !selected)
      return false;
    api_->set_option(id_, "private_mode", private_mode ? 1 : 0);
    api_->set_option(id_, "_no_learning", no_learning ? 1 : 0);
    return true;
  }

  RimeSessionId id() const { return id_; }

 private:
  RimeApi* api_;
  RimeSessionId id_ = 0;
};

class LinceScoredDecodeAbiTest : public ::testing::Test {
 protected:
  using Query = lince_scored_query_v1;
  using Result = lince_scored_result_v1;
  using Candidate = lince_scored_candidate_v1;

  void SetUp() override { ResetQuery(); }

  void ResetResult() { result_ = InitResult(); }

  void BuildIdentityKeys() {
    offsets_.assign(1, 0u);
    chars_.clear();
    costs_.clear();
    flags_.clear();
    for (size_t i = 0; i < raw_.size(); ++i) {
      chars_.push_back(static_cast<uint8_t>(raw_[i]));
      costs_.push_back(0.0);
      flags_.push_back(LINCE_KEY_FLAG_ACTUAL);
      offsets_.push_back(static_cast<uint32_t>(chars_.size()));
    }
  }

  void SyncPointers() {
    query_.raw = raw_.empty() ? nullptr : raw_.data();
    query_.key_offsets = offsets_.data();
    query_.key_chars = chars_.data();
    query_.key_costs = costs_.data();
    query_.key_flags = flags_.data();
    query_.raw_len = static_cast<uint32_t>(raw_.size());
    query_.key_count = static_cast<uint32_t>(raw_.size());
    query_.key_candidate_count = static_cast<uint32_t>(chars_.size());
  }

  void ResetQuery() {
    raw_ = "nihao";
    BuildIdentityKeys();
    query_ = Query{};
    query_.data_size = kQueryDataSize;
    query_.abi_version = LINCE_SCORED_DECODE_ABI_VERSION;
    query_.flags = 0;
    query_.max_spellings = 32;
    query_.max_sentences = 16;
    query_.beam_width = 64;
    query_.budget_ms = 12;
    query_.session = 0;
    query_.edit_cost_duplicate = 1.0;
    query_.edit_cost_deletion = 0.8;
    query_.edit_cost_insertion = 0.9;
    query_.edit_cost_nearby_deletion = 0.7;
    query_.edit_cost_transposition = 1.2;
    SyncPointers();
    ResetResult();
  }

  void SetRawIdentity(const std::string& raw) {
    raw_ = raw;
    BuildIdentityKeys();
    SyncPointers();
  }

  int32_t Run() {
    return lince_scored_decode_query(&query_, &result_);
  }

  int32_t RunExpect(int32_t expected) {
    const int32_t actual = Run();
    EXPECT_EQ(expected, actual);
    if (result_.data_size >= 8) {
      EXPECT_EQ(expected, result_.status);
    }
    if (expected != LINCE_SCORED_STATUS_OK) {
      EXPECT_EQ(0u, result_.candidate_count);
      EXPECT_EQ(0u, result_.strings_bytes);
      EXPECT_EQ(nullptr, result_.candidates);
      EXPECT_EQ(nullptr, result_.strings);
    }
    return actual;
  }

  int32_t ExpectQueryStatus(int32_t expected) {
    ResetResult();
    return RunExpect(expected);
  }

  void ExpectInvalid(const char* name, const std::function<void()>& mutate) {
    SCOPED_TRACE(name);
    ResetQuery();
    mutate();
    EXPECT_EQ(kInvalid, RunExpect(kInvalid));
  }

  std::string raw_;
  std::vector<uint32_t> offsets_;
  std::vector<uint8_t> chars_;
  std::vector<double> costs_;
  std::vector<uint32_t> flags_;
  Query query_;
  Result result_;
};

}  // namespace

TEST_F(LinceScoredDecodeAbiTest, AbiVersionIsOne) {
  EXPECT_EQ(1u, LINCE_SCORED_DECODE_ABI_VERSION);
  EXPECT_EQ(1u, lince_scored_decode_abi_version());
  EXPECT_EQ(kQueryDataSize, query_.data_size);
  EXPECT_EQ(kResultDataSize, result_.data_size);
}

TEST_F(LinceScoredDecodeAbiTest, NullPointersAreRejected) {
  ResetResult();
  EXPECT_EQ(kInvalid, lince_scored_decode_query(nullptr, nullptr));
  ResetResult();
  EXPECT_EQ(kInvalid, lince_scored_decode_query(&query_, nullptr));
  ResetResult();
  EXPECT_EQ(kInvalid, lince_scored_decode_query(nullptr, &result_));
  EXPECT_EQ(kInvalid, result_.status);
  EXPECT_EQ(0u, result_.candidate_count);
  EXPECT_EQ(0u, result_.strings_bytes);
  EXPECT_EQ(nullptr, result_.candidates);
  EXPECT_EQ(nullptr, result_.strings);

  const std::function<void()> clear_fields[] = {
      [&] { query_.raw = nullptr; },
      [&] { query_.key_offsets = nullptr; },
      [&] { query_.key_chars = nullptr; },
      [&] { query_.key_costs = nullptr; },
      [&] { query_.key_flags = nullptr; },
  };
  for (const auto& clear : clear_fields) {
    ResetQuery();
    clear();
    EXPECT_EQ(kInvalid, ExpectQueryStatus(kInvalid));
  }
}

TEST_F(LinceScoredDecodeAbiTest, HeaderSizeAndAbiMismatchesAreRejected) {
  ExpectInvalid("query data_size smaller",
                [&] { query_.data_size = kQueryDataSize - 4; });
  ExpectInvalid("query data_size larger",
                [&] { query_.data_size = kQueryDataSize + 4; });
  ExpectInvalid("query data_size zero", [&] { query_.data_size = 0; });
  ExpectInvalid("result data_size smaller",
                [&] { result_.data_size = kResultDataSize - 4; });
  ExpectInvalid("result data_size larger",
                [&] { result_.data_size = kResultDataSize + 4; });
  ExpectInvalid("result data_size zero", [&] { result_.data_size = 0; });
  ExpectInvalid("query abi zero", [&] { query_.abi_version = 0u; });
  ExpectInvalid("query abi two", [&] { query_.abi_version = 2u; });
  ExpectInvalid("result abi zero", [&] { result_.abi_version = 0u; });
  ExpectInvalid("result abi two", [&] { result_.abi_version = 2u; });
}

TEST_F(LinceScoredDecodeAbiTest, ResultWritesRespectDeclaredDataSize) {
  Candidate dummy_candidate{};
  const char dummy_strings[] = "x";
  auto make_guarded = [&] {
    GuardedResult guarded{};
    guarded.result = InitResult();
    guarded.result.flags = 0;
    guarded.result.status = 777;
    guarded.result.candidate_count = 7;
    guarded.result.candidate_stride = 99;
    guarded.result.strings_bytes = 13;
    guarded.result.expansions = 5;
    guarded.result.budget_exhausted = 1;
    guarded.result.grammar_active = 1;
    guarded.result.elapsed_us = 42;
    guarded.result.candidates = &dummy_candidate;
    guarded.result.strings = dummy_strings;
    for (auto& word : guarded.guard)
      word = 0xA5A5A5A5u;
    return guarded;
  };

  {
    GuardedResult guarded = make_guarded();
    guarded.result.data_size = 4;  // covers data_size and abi only
    const int32_t status =
        lince_scored_decode_query(&query_, &guarded.result);
    EXPECT_EQ(kInvalid, status);
    EXPECT_EQ(777, guarded.result.status);
    EXPECT_EQ(7u, guarded.result.candidate_count);
    EXPECT_EQ(13u, guarded.result.strings_bytes);
    EXPECT_EQ(&dummy_candidate, guarded.result.candidates);
    for (uint32_t word : guarded.guard)
      EXPECT_EQ(0xA5A5A5A5u, word);
  }
  {
    GuardedResult guarded = make_guarded();
    guarded.result.data_size = 8;  // covers status, nothing after
    const int32_t status =
        lince_scored_decode_query(&query_, &guarded.result);
    EXPECT_EQ(kInvalid, status);
    EXPECT_EQ(kInvalid, guarded.result.status);
    EXPECT_EQ(7u, guarded.result.candidate_count);
    EXPECT_EQ(13u, guarded.result.strings_bytes);
    EXPECT_EQ(&dummy_candidate, guarded.result.candidates);
    for (uint32_t word : guarded.guard)
      EXPECT_EQ(0xA5A5A5A5u, word);
  }
}

TEST_F(LinceScoredDecodeAbiTest, UnknownFlagBitsAreRejected) {
  ExpectInvalid("query unknown flag low", [&] { query_.flags = 1u << 3; });
  ExpectInvalid("query unknown flag high",
                [&] { query_.flags = 1u << 31; });
  ExpectInvalid("result unknown flag", [&] { result_.flags = 1u; });
  ExpectInvalid("result unknown flag high",
                [&] { result_.flags = 1u << 31; });
  ExpectInvalid("key flag unknown bit", [&] {
    flags_[0] = LINCE_KEY_FLAG_ACTUAL | (1u << 4);
  });
  ExpectInvalid("key flag unknown high bit", [&] {
    flags_[0] = LINCE_KEY_FLAG_ACTUAL | (1u << 31);
  });
  ExpectInvalid("key flag zero", [&] { flags_[1] = 0u; });

  ResetQuery();
  flags_[0] = LINCE_KEY_FLAG_ACTUAL | LINCE_KEY_FLAG_ADJACENT;
  EXPECT_EQ(kPrivacy, ExpectQueryStatus(kPrivacy));

  ResetQuery();
  query_.flags = LINCE_SCORED_QUERY_MODEL_ACTIVE |
                 LINCE_SCORED_QUERY_SUPPRESS_GRAMMAR;
  EXPECT_EQ(kPrivacy, ExpectQueryStatus(kPrivacy));
}

TEST_F(LinceScoredDecodeAbiTest, ScalarBoundsAreRejected) {
  ExpectInvalid("raw_len zero", [&] { query_.raw_len = 0u; });
  ExpectInvalid("raw_len 65", [&] { query_.raw_len = 65u; });
  ExpectInvalid("key_count mismatch",
                [&] { query_.key_count = query_.raw_len - 1u; });
  ExpectInvalid("key_count higher",
                [&] { query_.key_count = query_.raw_len + 1u; });
  ExpectInvalid("key_candidate_count zero",
                [&] { query_.key_candidate_count = 0u; });
  ExpectInvalid("key_candidate_count 513",
                [&] { query_.key_candidate_count = 513u; });
  ExpectInvalid("max_spellings zero",
                [&] { query_.max_spellings = 0u; });
  ExpectInvalid("max_spellings 97",
                [&] { query_.max_spellings = 97u; });
  ExpectInvalid("max_sentences zero",
                [&] { query_.max_sentences = 0u; });
  ExpectInvalid("max_sentences 33",
                [&] { query_.max_sentences = 33u; });
  ExpectInvalid("beam_width zero", [&] { query_.beam_width = 0u; });
  ExpectInvalid("beam_width 65", [&] { query_.beam_width = 65u; });
  ExpectInvalid("budget_ms zero", [&] { query_.budget_ms = 0u; });
  ExpectInvalid("budget_ms 25", [&] { query_.budget_ms = 25u; });
}

TEST_F(LinceScoredDecodeAbiTest, MinAndMaxScalarBoundsReachPrivacyGate) {
  ResetQuery();
  query_.max_spellings = 1;
  query_.max_sentences = 1;
  query_.beam_width = 1;
  query_.budget_ms = 1;
  SetRawIdentity("abc");
  EXPECT_EQ(kPrivacy, ExpectQueryStatus(kPrivacy));

  ResetQuery();
  query_.max_spellings = LINCE_SCORED_MAX_MAX_SPELLINGS;
  query_.max_sentences = LINCE_SCORED_MAX_MAX_SENTENCES;
  query_.beam_width = LINCE_SCORED_MAX_BEAM_WIDTH;
  query_.budget_ms = LINCE_SCORED_MAX_BUDGET_MS;
  SetRawIdentity("aaaaaaaaaaaaaaaaaaaaaaaa");
  EXPECT_EQ(kPrivacy, ExpectQueryStatus(kPrivacy));
}

TEST_F(LinceScoredDecodeAbiTest, KeyOffsetsAndPerKeyCandidateCountsAreValidated) {
  ExpectInvalid("offset zero nonzero",
                [&] { offsets_[0] = 1u; SyncPointers(); });
  ExpectInvalid("last offset below total",
                [&] { offsets_.back() = offsets_.back() - 1u; SyncPointers(); });
  ExpectInvalid("last offset above total",
                [&] { offsets_.back() = offsets_.back() + 1u; SyncPointers(); });
  ExpectInvalid("offsets not monotonic", [&] {
    raw_ = "abc";
    BuildIdentityKeys();
    offsets_[2] = 0u;
    SyncPointers();
  });
  ExpectInvalid("empty key candidate range", [&] {
    raw_ = "abc";
    BuildIdentityKeys();
    offsets_[1] = 0u;
    SyncPointers();
  });
  ExpectInvalid("key has nine candidates", [&] {
    raw_ = "abc";
    offsets_ = {0u, 9u, 10u, 11u};
    chars_ = {'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'b', 'c'};
    costs_ = {0.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 0.0, 0.0};
    flags_ = {LINCE_KEY_FLAG_ACTUAL,
              LINCE_KEY_FLAG_ADJACENT,
              LINCE_KEY_FLAG_ADJACENT,
              LINCE_KEY_FLAG_ADJACENT,
              LINCE_KEY_FLAG_ADJACENT,
              LINCE_KEY_FLAG_ADJACENT,
              LINCE_KEY_FLAG_ADJACENT,
              LINCE_KEY_FLAG_ADJACENT,
              LINCE_KEY_FLAG_ADJACENT,
              LINCE_KEY_FLAG_ACTUAL,
              LINCE_KEY_FLAG_ACTUAL};
    SyncPointers();
  });
}

TEST_F(LinceScoredDecodeAbiTest, KeyCandidatesRequireUniqueActualAndValidChars) {
  ExpectInvalid("missing actual", [&] {
    flags_[0] = LINCE_KEY_FLAG_ADJACENT;
    costs_[0] = 1.0;
  });
  ExpectInvalid("duplicate actual", [&] {
    raw_ = "nbc";
    offsets_ = {0u, 2u, 3u, 4u};
    chars_ = {'n', 'n', 'b', 'c'};
    costs_ = {0.0, 0.0, 0.0, 0.0};
    flags_ = {LINCE_KEY_FLAG_ACTUAL, LINCE_KEY_FLAG_ACTUAL,
              LINCE_KEY_FLAG_ACTUAL, LINCE_KEY_FLAG_ACTUAL};
    SyncPointers();
  });
  ExpectInvalid("actual cost nonzero", [&] { costs_[0] = 0.5; });
  ExpectInvalid("actual char differs", [&] { chars_[0] = 'x'; });
  ExpectInvalid("candidate char outside a-z", [&] {
    raw_ = "nbc";
    offsets_ = {0u, 2u, 3u, 4u};
    chars_ = {'n', 'A', 'b', 'c'};
    costs_ = {0.0, 1.0, 0.0, 0.0};
    flags_ = {LINCE_KEY_FLAG_ACTUAL, LINCE_KEY_FLAG_ADJACENT,
              LINCE_KEY_FLAG_ACTUAL, LINCE_KEY_FLAG_ACTUAL};
    SyncPointers();
  });
  ExpectInvalid("non-actual candidate cost negative", [&] {
    raw_ = "nbc";
    offsets_ = {0u, 2u, 3u, 4u};
    chars_ = {'n', 'b', 'b', 'c'};
    costs_ = {0.0, -0.1, 0.0, 0.0};
    flags_ = {LINCE_KEY_FLAG_ACTUAL, LINCE_KEY_FLAG_ADJACENT,
              LINCE_KEY_FLAG_ACTUAL, LINCE_KEY_FLAG_ACTUAL};
    SyncPointers();
  });
}

TEST_F(LinceScoredDecodeAbiTest, NonFiniteAndOutOfRangeCostsAreRejected) {
  const double bad_costs[] = {
      std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity(),
      -std::numeric_limits<double>::infinity(),
      -0.1,
      100.001,
  };
  for (double bad : bad_costs) {
    ExpectInvalid("key cost invalid", [&, bad] { costs_[0] = bad; });
  }

  double Query::*const edit_costs[] = {
      &Query::edit_cost_duplicate,
      &Query::edit_cost_deletion,
      &Query::edit_cost_insertion,
      &Query::edit_cost_nearby_deletion,
      &Query::edit_cost_transposition,
  };
  for (double Query::*field : edit_costs) {
    for (double bad : bad_costs) {
      ExpectInvalid("edit cost invalid", [&, field, bad] {
        query_.*field = bad;
      });
    }
  }

  ResetQuery();
  costs_[0] = -0.0;
  query_.edit_cost_duplicate = -0.0;
  query_.edit_cost_deletion = 0.0;
  query_.edit_cost_insertion = 100.0;
  query_.edit_cost_nearby_deletion = -0.0;
  query_.edit_cost_transposition = 100.0;
  EXPECT_EQ(kPrivacy, ExpectQueryStatus(kPrivacy));
}

TEST_F(LinceScoredDecodeAbiTest, RawCapabilityFailuresReturnUnsupported) {
  SetRawIdentity("ab");
  EXPECT_EQ(kUnsupported, ExpectQueryStatus(kUnsupported));

  SetRawIdentity("a");
  EXPECT_EQ(kUnsupported, ExpectQueryStatus(kUnsupported));

  SetRawIdentity("aaaaaaaaaaaaaaaaaaaaaaaaa");
  EXPECT_EQ(kUnsupported, ExpectQueryStatus(kUnsupported));

  SetRawIdentity("ABC");
  EXPECT_EQ(kUnsupported, ExpectQueryStatus(kUnsupported));

  SetRawIdentity("ab1");
  EXPECT_EQ(kUnsupported, ExpectQueryStatus(kUnsupported));

  SetRawIdentity("a-c");
  EXPECT_EQ(kUnsupported, ExpectQueryStatus(kUnsupported));

  SetRawIdentity("abc");
  EXPECT_EQ(kPrivacy, ExpectQueryStatus(kPrivacy));

  SetRawIdentity("aaaaaaaaaaaaaaaaaaaaaaaa");
  EXPECT_EQ(kPrivacy, ExpectQueryStatus(kPrivacy));
}

TEST_F(LinceScoredDecodeAbiTest,
       PrivacyGateRequiresPrivateModeNoLearningAndLinceSchema) {
  RimeApi* api = rime_get_api();
  ASSERT_NE(nullptr, api);
  ASSERT_TRUE(RIME_API_AVAILABLE(api, create_session));
  ASSERT_TRUE(RIME_API_AVAILABLE(api, destroy_session));
  ASSERT_TRUE(RIME_API_AVAILABLE(api, select_schema));
  ASSERT_TRUE(RIME_API_AVAILABLE(api, set_option));
  ASSERT_TRUE(RIME_API_AVAILABLE(api, get_option));
  ASSERT_TRUE(RIME_API_AVAILABLE(api, get_current_schema));

  query_.session = 0;
  EXPECT_EQ(kPrivacy, ExpectQueryStatus(kPrivacy));
  query_.session = static_cast<uintptr_t>(1);
  EXPECT_EQ(kPrivacy, ExpectQueryStatus(kPrivacy));

  for (bool private_mode : {false, true}) {
    for (bool no_learning : {false, true}) {
      SCOPED_TRACE(std::string("private=") +
                   (private_mode ? "1" : "0") +
                   " no_learning=" + (no_learning ? "1" : "0"));
      TestSession session(api);
      ASSERT_TRUE(session.Open("lince", private_mode, no_learning));
      query_.session = session.id();
      const int32_t expected =
          (private_mode && no_learning) ? kUnsupported : kPrivacy;
      EXPECT_EQ(expected, ExpectQueryStatus(expected));
    }
  }

  {
    TestSession other(api);
    ASSERT_TRUE(other.Open("lince_other", true, true));
    query_.session = other.id();
    EXPECT_EQ(kUnsupported, ExpectQueryStatus(kUnsupported));
  }
  {
    // Schema capability is checked before the privacy gate.
    TestSession other(api);
    ASSERT_TRUE(other.Open("lince_other", false, false));
    query_.session = other.id();
    EXPECT_EQ(kUnsupported, ExpectQueryStatus(kUnsupported));
  }
}

TEST_F(LinceScoredDecodeAbiTest,
       ValidatedQueryReturnsUnsupportedWithoutSideEffects) {
  RimeApi* api = rime_get_api();
  ASSERT_NE(nullptr, api);
  ASSERT_TRUE(RIME_API_AVAILABLE(api, create_session));
  ASSERT_TRUE(RIME_API_AVAILABLE(api, select_schema));
  ASSERT_TRUE(RIME_API_AVAILABLE(api, set_option));
  ASSERT_TRUE(RIME_API_AVAILABLE(api, get_current_schema));

  TestSession session(api);
  ASSERT_TRUE(session.Open("lince", true, true));
  SetRawIdentity("qwertz");
  query_.session = session.id();

  bool has_input = false;
  std::string input_before;
  if (RIME_API_AVAILABLE(api, set_input) &&
      RIME_API_AVAILABLE(api, get_input)) {
    ASSERT_TRUE(api->set_input(session.id(), raw_.c_str()));
    const char* input = api->get_input(session.id());
    ASSERT_NE(nullptr, input);
    input_before = input;
    ASSERT_EQ(raw_, input_before);
    has_input = true;
  }

  const bool private_before =
      api->get_option(session.id(), "private_mode") != 0;
  const bool no_learning_before =
      api->get_option(session.id(), "_no_learning") != 0;
  const bool ascii_before =
      api->get_option(session.id(), "ascii_mode") != 0;
  ASSERT_TRUE(private_before);
  ASSERT_TRUE(no_learning_before);

  char schema_buffer[256];
  std::memset(schema_buffer, 0, sizeof(schema_buffer));
  ASSERT_TRUE(api->get_current_schema(session.id(), schema_buffer,
                                      sizeof(schema_buffer)));
  const std::string schema_before(schema_buffer);
  ASSERT_EQ("lince", schema_before);

  lince_scored_query_v1 query_before;
  std::memcpy(&query_before, &query_, sizeof(query_));
  const std::string raw_before = raw_;
  const std::vector<uint32_t> offsets_before = offsets_;
  const std::vector<uint8_t> chars_before = chars_;
  const std::vector<double> costs_before = costs_;
  const std::vector<uint32_t> flags_before = flags_;
  const UserDbSnapshot userdb_before = SnapshotUserDb();

  LogCapture logs;
  const bool capture_logs = RIME_API_AVAILABLE(api, set_log_handler);
  if (capture_logs)
    api->set_log_handler(CaptureRimeLog, &logs);
  ResetResult();
  const int32_t status = Run();
  if (capture_logs)
    api->set_log_handler(nullptr, nullptr);

  EXPECT_EQ(kUnsupported, status);
  EXPECT_EQ(kUnsupported, result_.status);
  EXPECT_EQ(0u, result_.candidate_count);
  EXPECT_EQ(0u, result_.strings_bytes);
  EXPECT_EQ(nullptr, result_.candidates);
  EXPECT_EQ(nullptr, result_.strings);
  EXPECT_EQ(std::string::npos, logs.messages.find(raw_));

  EXPECT_EQ(0, std::memcmp(&query_before, &query_, sizeof(query_)));
  EXPECT_EQ(raw_before, raw_);
  EXPECT_EQ(offsets_before, offsets_);
  EXPECT_EQ(chars_before, chars_);
  EXPECT_EQ(costs_before, costs_);
  EXPECT_EQ(flags_before, flags_);

  EXPECT_EQ(private_before,
            api->get_option(session.id(), "private_mode") != 0);
  EXPECT_EQ(no_learning_before,
            api->get_option(session.id(), "_no_learning") != 0);
  EXPECT_EQ(ascii_before, api->get_option(session.id(), "ascii_mode") != 0);

  if (has_input) {
    const char* input_after = api->get_input(session.id());
    ASSERT_NE(nullptr, input_after);
    EXPECT_EQ(input_before, input_after);
  }

  char schema_after[256];
  std::memset(schema_after, 0, sizeof(schema_after));
  EXPECT_TRUE(api->get_current_schema(session.id(), schema_after,
                                      sizeof(schema_after)));
  EXPECT_EQ(schema_before, std::string(schema_after));
  EXPECT_EQ(userdb_before, SnapshotUserDb());

  lince_scored_decode_free(&result_);
  EXPECT_EQ(nullptr, result_.candidates);
  EXPECT_EQ(nullptr, result_.strings);
  EXPECT_EQ(0u, result_.candidate_count);
  EXPECT_EQ(0u, result_.strings_bytes);
  lince_scored_decode_free(&result_);
  EXPECT_EQ(nullptr, result_.candidates);
  EXPECT_EQ(nullptr, result_.strings);
  EXPECT_EQ(0u, result_.candidate_count);
  EXPECT_EQ(0u, result_.strings_bytes);
}

TEST_F(LinceScoredDecodeAbiTest, FailureClearsPreviouslyPopulatedOutputFields) {
  ResetResult();
  Candidate dummy_candidate{};
  const char dummy_strings[] = "x";
  result_.candidate_count = 5;
  result_.candidate_stride = 99;
  result_.strings_bytes = 11;
  result_.expansions = 4;
  result_.budget_exhausted = 1;
  result_.grammar_active = 1;
  result_.elapsed_us = 123;
  result_.candidates = &dummy_candidate;
  result_.strings = dummy_strings;
  query_.raw = nullptr;

  EXPECT_EQ(kInvalid, Run());
  EXPECT_EQ(kInvalid, result_.status);
  EXPECT_EQ(0u, result_.candidate_count);
  EXPECT_EQ(0u, result_.candidate_stride);
  EXPECT_EQ(0u, result_.strings_bytes);
  EXPECT_EQ(0u, result_.expansions);
  EXPECT_EQ(0u, result_.budget_exhausted);
  EXPECT_EQ(0u, result_.grammar_active);
  EXPECT_EQ(0u, result_.elapsed_us);
  EXPECT_EQ(nullptr, result_.candidates);
  EXPECT_EQ(nullptr, result_.strings);
}

TEST_F(LinceScoredDecodeAbiTest, FreeIsNullSafeAndIdempotent) {
  lince_scored_decode_free(nullptr);

  Candidate* allocated_candidates =
      static_cast<Candidate*>(std::malloc(sizeof(Candidate)));
  ASSERT_NE(nullptr, allocated_candidates);
  char* allocated_strings = static_cast<char*>(std::malloc(2));
  ASSERT_NE(nullptr, allocated_strings);
  allocated_strings[0] = 'x';
  allocated_strings[1] = 'y';
  GuardedResult guarded{};
  guarded.result = InitResult();
  guarded.result.candidate_count = 3;
  guarded.result.strings_bytes = 9;
  guarded.result.candidates = allocated_candidates;
  guarded.result.strings = allocated_strings;
  for (auto& word : guarded.guard)
    word = 0xA5A5A5A5u;

  lince_scored_decode_free(&guarded.result);
  EXPECT_EQ(nullptr, guarded.result.candidates);
  EXPECT_EQ(nullptr, guarded.result.strings);
  EXPECT_EQ(0u, guarded.result.candidate_count);
  EXPECT_EQ(0u, guarded.result.strings_bytes);
  for (uint32_t word : guarded.guard)
    EXPECT_EQ(0xA5A5A5A5u, word);

  lince_scored_decode_free(&guarded.result);
  EXPECT_EQ(nullptr, guarded.result.candidates);
  EXPECT_EQ(nullptr, guarded.result.strings);
  EXPECT_EQ(0u, guarded.result.candidate_count);
  EXPECT_EQ(0u, guarded.result.strings_bytes);
  for (uint32_t word : guarded.guard)
    EXPECT_EQ(0xA5A5A5A5u, word);

  lince_scored_result_v1 zeroed = {};
  lince_scored_decode_free(&zeroed);
  EXPECT_EQ(nullptr, zeroed.candidates);
  EXPECT_EQ(nullptr, zeroed.strings);
  EXPECT_EQ(0u, zeroed.candidate_count);
  EXPECT_EQ(0u, zeroed.strings_bytes);

  Candidate dummy_candidate{};
  const char dummy_strings[] = "x";
  GuardedResult small{};
  small.result = InitResult();
  small.result.data_size = 4;  // no pointer/count field is covered
  small.result.candidate_count = 3;
  small.result.strings_bytes = 9;
  small.result.candidates = &dummy_candidate;
  small.result.strings = dummy_strings;
  for (auto& word : small.guard)
    word = 0x5A5A5A5Au;
  lince_scored_decode_free(&small.result);
  EXPECT_EQ(3u, small.result.candidate_count);
  EXPECT_EQ(9u, small.result.strings_bytes);
  EXPECT_EQ(&dummy_candidate, small.result.candidates);
  EXPECT_EQ(dummy_strings, small.result.strings);
  for (uint32_t word : small.guard)
    EXPECT_EQ(0x5A5A5A5Au, word);
}
