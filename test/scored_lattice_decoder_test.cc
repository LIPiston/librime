//
// Copyright Rime Developers
// Distributed under the BSD License
//
// Contract tests for the side-path ScoredLatticeDecoder and its integration
// into lince_scored_decode_query.
//

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <lince_scored_decode.h>
#include <rime/algo/algebra.h>
#include <rime/config.h>
#include <rime/dict/dictionary.h>
#include <rime/dict/prism.h>
#include <rime/dict/table.h>
#include <rime/dict/vocabulary.h>
#include <rime/gear/grammar.h>
#include <rime/gear/scored_lattice_decoder.h>
#include <rime/registry.h>
#include <rime_api.h>

namespace {

constexpr const char* kDictName = "lince_scored_decoder_test";
constexpr double kFallbackPenalty = -13.815510557964274;

int g_fake_grammar_delay_ms = 0;

class FakeGrammar : public rime::Grammar {
 public:
  explicit FakeGrammar(int delay_ms = 0) : delay_ms_(delay_ms) {}
  double Query(const std::string& context,
               const std::string& word,
               bool is_rear) override {
    ++queries;
    ++queried_words[word];
    if (context.empty() && is_rear) ++empty_context_queries[word];
    if (delay_ms_ > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
    }
    if (word == "看看")
      return 0.5;  // legal positive octagram collocation bonus
    if (word == "你放")
      return -2.5;
    if (word == "放心")
      return -3.25;
    if (word == "你")
      return -1.5;
    if (word == "放")
      return -1.75;
    if (word == "看")
      return 0.25;  // two-word 看+看 still tests a positive grammar sum
    if (word == "心")
      return -1.9;
    if (word == "当")
      return -2.1;
    if (word == "行")
      return -2.2;
    if (word == "吧")
      return -2.3;
    return kFallbackPenalty;
  }
  int queries = 0;
  std::map<std::string,int> queried_words;
  std::map<std::string,int> empty_context_queries;

 private:
  int delay_ms_;
};

class FakeGrammarComponent : public rime::Grammar::Component {
 public:
  rime::Grammar* Create(rime::Config* /*config*/) override {
    return new FakeGrammar(g_fake_grammar_delay_ms);
  }
};

using Extras =
    std::map<size_t, std::vector<std::tuple<char, double, uint32_t>>>;

class SyntheticDictionaryFixture : public ::testing::Test {
 protected:
  void SetUp() override {
    table_path_ = rime::path{std::string(kDictName) + ".table.bin"};
    prism_path_ = rime::path{std::string(kDictName) + ".prism.bin"};
    syllables_ = {"ba",  "dang", "fang", "hang", "kan",
                  "ni",  "xin"};
    ids_.clear();
    size_t next_id = 0;
    for (const auto& syllable : syllables_)
      ids_[syllable] = next_id++;

    rime::Script script;
    for (const auto& syllable : syllables_) {
      script[syllable].push_back(rime::Spelling(syllable));
    }
    // Single-letter abbreviation key: maps "f" directly to fang at zero edit
    // penalty. The decoder must prune SpellingType >= kAbbreviation.
    rime::Spelling abbreviation("fang");
    abbreviation.properties.type = rime::kAbbreviation;
    abbreviation.properties.credibility = -0.693147;
    script["f"].push_back(abbreviation);

    // Both derived keys intentionally retain kNormalSpelling, as in lince.
    script["afng"].push_back(rime::Spelling("fang"));
    script["fng"].push_back(rime::Spelling("fang"));
    {
      rime::Prism builder(prism_path_);
      builder.Remove();
      ASSERT_TRUE(builder.Build(syllables_, &script));
      ASSERT_TRUE(builder.Save());
    }

    rime::Vocabulary vocabulary;
    auto add_entry = [&](const std::string& text,
                         std::initializer_list<const char*> code,
                         double weight) {
      std::vector<rime::SyllableId> ids;
      ids.reserve(code.size());
      for (const char* syllable : code)
        ids.push_back(ids_.at(syllable));
      ASSERT_TRUE(vocabulary.AddEntry(text, ids.data(), ids.size(), weight));
    };
    add_entry("你放", {"ni", "fang"}, -1.0);
    add_entry("你当", {"ni", "dang"}, -1.9);
    add_entry("你行", {"ni", "hang"}, -2.0);
    add_entry("你看", {"ni", "kan"}, -1.2);
    add_entry("你", {"ni"}, -1.1);
    add_entry("放", {"fang"}, -0.9);
    add_entry("放心", {"fang", "xin"}, -1.5);
    add_entry("看看", {"kan", "kan"}, -1.8);
    add_entry("看", {"kan"}, -1.0);
    add_entry("心", {"xin"}, -1.3);
    add_entry("当", {"dang"}, -1.4);
    add_entry("行", {"hang"}, -1.6);
    add_entry("吧", {"ba"}, -1.7);
    // Table::Build expects entries sorted by syllable code (shorter prefix
    // first), with best weight first within an identical code.
    std::sort(vocabulary.entries.begin(), vocabulary.entries.end(),
              [&](const rime::Vocabulary::Entry& a,
                  const rime::Vocabulary::Entry& b) {
                const size_t common =
                    std::min(a.code_length, b.code_length);
                for (size_t k = 0; k < common; ++k) {
                  const auto sa =
                      vocabulary.codes[a.code_offset + k];
                  const auto sb =
                      vocabulary.codes[b.code_offset + k];
                  if (sa != sb)
                    return sa < sb;
                }
                if (a.code_length != b.code_length)
                  return a.code_length < b.code_length;
                return a.weight > b.weight;
              });
    {
      rime::Table builder(table_path_);
      builder.Remove();
      ASSERT_TRUE(
          builder.Build(syllables_, vocabulary, vocabulary.entries.size()));
      ASSERT_TRUE(builder.Save());
    }
    table_ = rime::New<rime::Table>(table_path_);
    prism_ = rime::New<rime::Prism>(prism_path_);
    dictionary_ = std::make_unique<rime::Dictionary>(
        kDictName, std::vector<std::string>{},
        std::vector<rime::of<rime::Table>>{table_}, prism_);
    ASSERT_TRUE(dictionary_->Load());
  }

  void TearDown() override {
    dictionary_.reset();
    table_.reset();
    prism_.reset();
  }

  rime::path table_path_;
  rime::path prism_path_;
  std::map<std::string, rime::SyllableId> ids_;
  rime::Syllabary syllables_;
  rime::of<rime::Table> table_;
  rime::of<rime::Prism> prism_;
  std::unique_ptr<rime::Dictionary> dictionary_;
};

rime::ScoredLatticeOptions MakeOptions(const std::string& raw,
                                       const Extras& extras = {}) {
  rime::ScoredLatticeOptions options;
  options.key_candidates.resize(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    auto& list = options.key_candidates[i];
    list.push_back(
        {raw[i], 0.0, LINCE_KEY_FLAG_ACTUAL});
    auto it = extras.find(i);
    if (it != extras.end()) {
      for (const auto& [ch, cost, flags] : it->second)
        list.push_back({ch, cost, flags});
    }
  }
  options.edit_cost_duplicate = 1.0;
  options.edit_cost_deletion = 1.5;
  options.edit_cost_insertion = 1.75;
  options.edit_cost_nearby_deletion = 1.25;
  options.edit_cost_transposition = 1.25;
  options.beam_width = 16;
  options.max_spellings = 32;
  options.max_sentences = 16;
  options.budget_ms = 100.0;
  options.model_active = false;
  options.apply_grammar = false;
  return options;
}

const rime::ScoredLatticeCandidate* FindCandidate(
    const std::vector<rime::ScoredLatticeCandidate>& candidates,
    const std::string& text) {
  for (const auto& candidate : candidates) {
    if (candidate.text == text)
      return &candidate;
  }
  return nullptr;
}

class ScoredLatticeDecoderDirectTest : public SyntheticDictionaryFixture {
 protected:
  std::vector<rime::ScoredLatticeCandidate> Decode(
      const std::string& raw,
      rime::ScoredLatticeOptions options,
      rime::Grammar* grammar = nullptr,
      rime::ScoredLatticeStats* stats_out = nullptr) {
    rime::ScoredLatticeDecoder decoder(dictionary_.get(), prism_.get(),
                                       grammar, std::move(options));
    rime::ScoredLatticeStats stats;
    auto result = decoder.Decode(raw, &stats);
    if (stats_out)
      *stats_out = stats;
    return result;
  }
};

TEST_F(ScoredLatticeDecoderDirectTest,
       ExactInputHasZeroSpellingCostAndWeightsAdd) {
  FakeGrammar grammar;
  auto options = MakeOptions("nifang");
  options.model_active = true;
  options.apply_grammar = true;
  auto result = Decode("nifang", options, &grammar);
  const auto* candidate = FindCandidate(result, "你放");
  ASSERT_NE(nullptr, candidate);
  EXPECT_EQ("nifang", candidate->spelling);
  EXPECT_EQ(0.0, candidate->spelling_cost);
  EXPECT_GE(candidate->spelling_cost, 0.0);
  // A full-span dictionary entry is a phrase even when it has two syllables.
  EXPECT_DOUBLE_EQ(0.0, candidate->grammar_weight);
  EXPECT_EQ(0, grammar.empty_context_queries["你放"]);
  EXPECT_NEAR(candidate->dictionary_weight + candidate->grammar_weight,
              candidate->total_weight, 1e-9);
  EXPECT_LE(candidate->dictionary_weight, 0.0);
  EXPECT_LE(candidate->total_weight, 0.0);
  EXPECT_EQ(6u, candidate->covered_len);
}

TEST_F(ScoredLatticeDecoderDirectTest, AdjacentAndExplicitConfusion) {
  Extras adjacent;
  adjacent[2].push_back({'f', 1.0, LINCE_KEY_FLAG_ADJACENT});
  auto options = MakeOptions("nidang", adjacent);
  auto result = Decode("nidang", options);
  const auto* candidate = FindCandidate(result, "你放");
  ASSERT_NE(nullptr, candidate);
  EXPECT_EQ("nifang", candidate->spelling);
  EXPECT_DOUBLE_EQ(1.0, candidate->spelling_cost);
  EXPECT_GE(candidate->spelling_cost, 0.0);
  EXPECT_NEAR(candidate->dictionary_weight + candidate->grammar_weight,
              candidate->total_weight, 1e-9);
  EXPECT_NE(nullptr, FindCandidate(result, "你当"));

  Extras explicit_confusion;
  explicit_confusion[2].push_back({'f', 1.25, LINCE_KEY_FLAG_EXPLICIT});
  options = MakeOptions("nihang", explicit_confusion);
  result = Decode("nihang", options);
  candidate = FindCandidate(result, "你放");
  ASSERT_NE(nullptr, candidate);
  EXPECT_EQ("nifang", candidate->spelling);
  EXPECT_DOUBLE_EQ(1.25, candidate->spelling_cost);
  EXPECT_NE(nullptr, FindCandidate(result, "你行"));
}

TEST_F(ScoredLatticeDecoderDirectTest, SameSyllableDoubleError) {
  Extras extras;
  extras[0].push_back({'f', 1.25, LINCE_KEY_FLAG_EXPLICIT});
  extras[2].push_back({'n', 1.0, LINCE_KEY_FLAG_ADJACENT});
  auto options = MakeOptions("habg", extras);
  auto result = Decode("habg", options);
  const auto* candidate = FindCandidate(result, "放");
  ASSERT_NE(nullptr, candidate);
  EXPECT_EQ("fang", candidate->spelling);
  // Two edits in one syllable: explicit h->f (1.25) + adjacent b->n (1.0).
  EXPECT_DOUBLE_EQ(2.25, candidate->spelling_cost);
  EXPECT_GE(candidate->spelling_cost, 0.0);
  EXPECT_EQ(4u, candidate->covered_len);
}

TEST_F(ScoredLatticeDecoderDirectTest, PrunesAbbreviationEdges) {
  auto options = MakeOptions("fxin");
  auto result = Decode("fxin", options);
  EXPECT_EQ(nullptr, FindCandidate(result, "放心"));
  for (const auto& candidate : result) {
    EXPECT_EQ(std::string::npos, candidate.spelling.find("fangxin"));
  }
}

TEST_F(ScoredLatticeDecoderDirectTest,
       SinglePhraseSkipsGrammarAndInactiveFallback) {
  FakeGrammar grammar;
  auto active_options = MakeOptions("nifang");
  active_options.model_active = true;
  active_options.apply_grammar = true;
  auto active = Decode("nifang", active_options, &grammar);
  const auto* active_candidate = FindCandidate(active, "你放");
  ASSERT_NE(nullptr, active_candidate);

  auto inactive_options = MakeOptions("nifang");
  inactive_options.model_active = false;
  inactive_options.apply_grammar = false;
  rime::ScoredLatticeStats stats;
  auto inactive = Decode("nifang", inactive_options, nullptr, &stats);
  EXPECT_FALSE(stats.grammar_active);
  const auto* inactive_candidate = FindCandidate(inactive, "你放");
  ASSERT_NE(nullptr, inactive_candidate);
  EXPECT_EQ(0.0, inactive_candidate->grammar_weight);
  EXPECT_EQ(inactive_candidate->dictionary_weight,
            inactive_candidate->total_weight);
  EXPECT_DOUBLE_EQ(0.0, active_candidate->grammar_weight);
  EXPECT_DOUBLE_EQ(active_candidate->dictionary_weight,
                   inactive_candidate->dictionary_weight);
  EXPECT_EQ(0, grammar.empty_context_queries["你放"]);
}

TEST_F(ScoredLatticeDecoderDirectTest,
       PositiveGrammarWeightIsPreservedAndTotalAdds) {
  FakeGrammar grammar;
  auto options = MakeOptions("kankan");
  options.model_active = true;
  options.apply_grammar = true;
  auto result = Decode("kankan", options, &grammar);
  ASSERT_FALSE(result.empty());
  bool found_positive = false;
  for (const auto& candidate : result) {
    EXPECT_LE(candidate.dictionary_weight, 0.0);
    EXPECT_LE(candidate.total_weight, 0.0);
    EXPECT_NEAR(candidate.dictionary_weight + candidate.grammar_weight,
                candidate.total_weight, 1e-9);
    EXPECT_GE(candidate.spelling_cost, 0.0);
    if (candidate.text == "看看" && candidate.grammar_weight > 0.0) {
      found_positive = true;
      EXPECT_DOUBLE_EQ(0.5, candidate.grammar_weight);
    }
  }
  EXPECT_TRUE(found_positive);
}

// ---------------------------------------------------------------------------
// ABI integration tests over a real Rime session.
// ---------------------------------------------------------------------------

class ScoredLatticeAbiTest : public SyntheticDictionaryFixture {
 protected:
  static constexpr int32_t kQueryDataSize = static_cast<int32_t>(
      sizeof(lince_scored_query_v1) - sizeof(int32_t));

  void SetUp() override {
    SyntheticDictionaryFixture::SetUp();
    api_ = rime_get_api();
    ASSERT_NE(nullptr, api_);
    g_fake_grammar_delay_ms = 0;
    rime::Registry::instance().Register("grammar",
                                        new FakeGrammarComponent());
    {
      std::ofstream gram("fake.gram");
      gram << "fake grammar placeholder";
    }
    WriteSchema("lince");
    session_ = api_->create_session();
    ASSERT_NE(0u, session_);
    ASSERT_TRUE(api_->select_schema(session_, "lince"));
    api_->set_option(session_, "private_mode", 1);
    api_->set_option(session_, "_no_learning", 1);
  }

  void TearDown() override {
    g_fake_grammar_delay_ms = 0;
    if (session_ != 0u) {
      api_->destroy_session(session_);
      session_ = 0u;
    }
    rime::Registry::instance().Unregister("grammar");
    std::remove("lince.schema.yaml");
    std::remove("fake.gram");
    SyntheticDictionaryFixture::TearDown();
  }

  void WriteSchema(const std::string& schema_id) {
    std::ofstream schema(schema_id + ".schema.yaml");
    schema << "schema:\n"
              "  schema_id: "
           << schema_id
           << "\n"
              "  name: lince scored decoder test\n"
              "  version: '1'\n"
              "engine:\n"
              "  processors: [speller]\n"
              "  segmentors: [abc_segmentor]\n"
              "  translators: [script_translator]\n"
              "speller:\n"
              "  alphabet: 'abcdefghijklmnopqrstuvwxyz'\n"
              "translator:\n"
              "  dictionary: "
           << kDictName
           << "\n"
              "  enable_user_dict: false\n"
              "  enable_completion: false\n"
              "  enable_correction: false\n"
              "grammar:\n"
              "  language: fake\n"
              "menu:\n"
              "  page_size: 20\n";
  }

  lince_scored_result_v1 RunQuery(
      const std::string& raw,
      const Extras& extras,
      uint32_t flags,
      RimeSessionId session,
      uint32_t budget_ms = 12u) {
    std::vector<uint32_t> offsets;
    std::vector<uint8_t> chars;
    std::vector<double> costs;
    std::vector<uint32_t> key_flags;
    offsets.push_back(0u);
    for (size_t i = 0; i < raw.size(); ++i) {
      chars.push_back(static_cast<uint8_t>(raw[i]));
      costs.push_back(0.0);
      key_flags.push_back(LINCE_KEY_FLAG_ACTUAL);
      auto it = extras.find(i);
      if (it != extras.end()) {
        for (const auto& [ch, cost, flag] : it->second) {
          chars.push_back(static_cast<uint8_t>(ch));
          costs.push_back(cost);
          key_flags.push_back(flag);
        }
      }
      offsets.push_back(static_cast<uint32_t>(chars.size()));
    }

    lince_scored_query_v1 query{};
    query.data_size = kQueryDataSize;
    query.abi_version = LINCE_SCORED_DECODE_ABI_VERSION;
    query.flags = flags;
    query.raw_len = static_cast<uint32_t>(raw.size());
    query.key_count = static_cast<uint32_t>(raw.size());
    query.key_candidate_count = static_cast<uint32_t>(chars.size());
    query.max_spellings = 32;
    query.max_sentences = 16;
    query.beam_width = 64;
    query.budget_ms = budget_ms;
    query.session = static_cast<uintptr_t>(session);
    query.raw = raw.data();
    query.key_offsets = offsets.data();
    query.key_chars = chars.data();
    query.key_costs = costs.data();
    query.key_flags = key_flags.data();
    query.edit_cost_duplicate = 1.0;
    query.edit_cost_deletion = 1.5;
    query.edit_cost_insertion = 1.75;
    query.edit_cost_nearby_deletion = 1.25;
    query.edit_cost_transposition = 1.25;

    lince_scored_result_v1 result = LINCE_SCORED_RESULT_V1_INIT;
    const int32_t status = lince_scored_decode_query(&query, &result);
    EXPECT_EQ(status, result.status);
    return result;
  }

  static std::string Spelling(const lince_scored_result_v1& result,
                              uint32_t index) {
    const auto& candidate = result.candidates[index];
    return std::string(result.strings + candidate.spelling_off,
                       candidate.spelling_len);
  }
  static std::string Text(const lince_scored_result_v1& result,
                          uint32_t index) {
    const auto& candidate = result.candidates[index];
    return std::string(result.strings + candidate.text_off,
                       candidate.text_len);
  }

  static std::map<std::string, std::pair<uintmax_t, std::filesystem::file_time_type>>
  SnapshotUserDb() {
    std::map<std::string,
             std::pair<uintmax_t, std::filesystem::file_time_type>>
        snapshot;
    std::error_code ec;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             ".", std::filesystem::directory_options::skip_permission_denied,
             ec)) {
      if (ec)
        break;
      if (entry.path().filename().string().find(".userdb") ==
          std::string::npos)
        continue;
      const auto size = entry.file_size(ec);
      if (ec)
        continue;
      const auto mtime = entry.last_write_time(ec);
      if (ec)
        continue;
      snapshot.emplace(entry.path().string(), std::make_pair(size, mtime));
    }
    return snapshot;
  }

  RimeApi* api_ = nullptr;
  RimeSessionId session_ = 0u;
};

TEST_F(ScoredLatticeAbiTest, NoPrivacyRejectionAndZeroUserDbWrites) {
  ASSERT_TRUE(api_->get_option(session_, "private_mode"));
  ASSERT_TRUE(api_->get_option(session_, "_no_learning"));
  const std::string input_before =
      api_->get_input(session_) ? api_->get_input(session_) : "";
  const auto before = SnapshotUserDb();
  auto result = RunQuery("nifang", {}, 0u, session_);
  ASSERT_EQ(LINCE_SCORED_STATUS_OK, result.status);
  EXPECT_GE(result.candidate_count, 1u);
  EXPECT_EQ(sizeof(lince_scored_candidate_v1), result.candidate_stride);
  EXPECT_NE(nullptr, result.candidates);
  EXPECT_NE(nullptr, result.strings);
  EXPECT_EQ(before, SnapshotUserDb());
  const std::string input_after =
      api_->get_input(session_) ? api_->get_input(session_) : "";
  EXPECT_EQ(input_before, input_after);
  lince_scored_decode_free(&result);
}

TEST_F(ScoredLatticeAbiTest,
       ModelActiveZeroAndSuppressGrammarZeroGrammarWeight) {
  const auto before = SnapshotUserDb();
  for (uint32_t flags :
       {0u, static_cast<uint32_t>(LINCE_SCORED_QUERY_MODEL_ACTIVE |
                                  LINCE_SCORED_QUERY_SUPPRESS_GRAMMAR)}) {
    SCOPED_TRACE(flags == 0u ? "modelActive=0" : "SUPPRESS_GRAMMAR");
    auto result = RunQuery("nifang", {}, flags, session_);
    ASSERT_EQ(LINCE_SCORED_STATUS_OK, result.status);
    ASSERT_GE(result.candidate_count, 1u);
    EXPECT_EQ(0u, result.grammar_active);
    EXPECT_EQ(0u, result.budget_exhausted);
    for (uint32_t i = 0; i < result.candidate_count; ++i) {
      const auto& candidate = result.candidates[i];
      EXPECT_EQ(0.0, candidate.grammar_weight);
      EXPECT_NEAR(candidate.dictionary_weight, candidate.total_weight, 1e-6);
      EXPECT_LE(candidate.dictionary_weight, 0.0);
      EXPECT_LE(candidate.total_weight, 0.0);
      EXPECT_GE(candidate.spelling_cost, 0.0);
      EXPECT_EQ(6u, candidate.covered_len);
      EXPECT_GE(candidate.text_len, 1u);
      EXPECT_GE(candidate.spelling_len, 2u);
      EXPECT_LE(candidate.spelling_len,
                LINCE_SCORED_MAX_SPELLING_BYTES);
      EXPECT_EQ(0u, candidate.flags & ~LINCE_SCORED_CAND_KNOWN_MASK);
    }
    lince_scored_decode_free(&result);
  }
  EXPECT_EQ(before, SnapshotUserDb());
}

TEST_F(ScoredLatticeAbiTest,
       GrammarActiveAllowsPositiveGrammarAndWeightsAdd) {
  auto result = RunQuery("kankan", {},
                         LINCE_SCORED_QUERY_MODEL_ACTIVE, session_);
  ASSERT_EQ(LINCE_SCORED_STATUS_OK, result.status);
  ASSERT_GE(result.candidate_count, 1u);
  EXPECT_EQ(1u, result.grammar_active);
  bool found_positive_grammar = false;
  bool found_positive_total = false;
  std::map<std::string, uint32_t> spelling_rank;
  for (uint32_t i = 0; i < result.candidate_count; ++i) {
    const auto& candidate = result.candidates[i];
    const std::string spelling = Spelling(result, i);
    const uint32_t rank = spelling_rank[spelling]++;
    if (rank == 0u) {
      EXPECT_EQ(0u, candidate.flags & LINCE_SCORED_CAND_SECONDARY)
          << "spelling " << spelling << " rank 1 must be primary";
    } else {
      EXPECT_NE(0u, candidate.flags & LINCE_SCORED_CAND_SECONDARY)
          << "spelling " << spelling << " rank " << (rank + 1)
          << " must be secondary";
    }
    EXPECT_LE(candidate.dictionary_weight, 0.0);
    EXPECT_LE(candidate.total_weight, 0.0);
    if (candidate.total_weight > 0.0)
      found_positive_total = true;
    EXPECT_GT(candidate.grammar_weight, LINCE_SCORED_WEIGHT_FLOOR);
    EXPECT_LE(candidate.grammar_weight, LINCE_SCORED_MAX_GRAMMAR_BONUS);
    EXPECT_NEAR(candidate.dictionary_weight + candidate.grammar_weight,
                candidate.total_weight, 1e-6);
    EXPECT_GE(candidate.spelling_cost, 0.0);
    EXPECT_LE(candidate.spelling_cost, LINCE_SCORED_MAX_COST);
    EXPECT_EQ(6u, candidate.covered_len);
    if (Text(result, i) == "看看" && candidate.grammar_weight > 0.0)
      found_positive_grammar = true;
  }
  EXPECT_TRUE(found_positive_grammar);
  EXPECT_FALSE(found_positive_total);
  lince_scored_decode_free(&result);
}

TEST_F(ScoredLatticeAbiTest, RepeatedCallsAreDeterministic) {
  const Extras extras{
      {0, {{'f', 1.25, LINCE_KEY_FLAG_EXPLICIT}}},
  };
  auto first = RunQuery("hang", extras, LINCE_SCORED_QUERY_MODEL_ACTIVE,
                        session_);
  ASSERT_EQ(LINCE_SCORED_STATUS_OK, first.status);
  auto second = RunQuery("hang", extras, LINCE_SCORED_QUERY_MODEL_ACTIVE,
                         session_);
  ASSERT_EQ(LINCE_SCORED_STATUS_OK, second.status);
  ASSERT_EQ(first.candidate_count, second.candidate_count);
  EXPECT_EQ(first.grammar_active, second.grammar_active);
  EXPECT_EQ(first.budget_exhausted, second.budget_exhausted);
  EXPECT_EQ(first.strings_bytes, second.strings_bytes);
  for (uint32_t i = 0; i < first.candidate_count; ++i) {
    const auto& a = first.candidates[i];
    const auto& b = second.candidates[i];
    EXPECT_EQ(Spelling(first, i), Spelling(second, i));
    EXPECT_EQ(Text(first, i), Text(second, i));
    EXPECT_EQ(a.covered_len, b.covered_len);
    EXPECT_EQ(a.flags, b.flags);
    EXPECT_EQ(a.total_weight, b.total_weight);
    EXPECT_EQ(a.dictionary_weight, b.dictionary_weight);
    EXPECT_EQ(a.grammar_weight, b.grammar_weight);
    EXPECT_EQ(a.spelling_cost, b.spelling_cost);
  }
  lince_scored_decode_free(&first);
  lince_scored_decode_free(&second);
}

TEST_F(ScoredLatticeAbiTest, TimeoutReturnsBudgetExhaustedWithNoResidualOutput) {
  g_fake_grammar_delay_ms = 5;
  auto result = RunQuery("kankan", {}, LINCE_SCORED_QUERY_MODEL_ACTIVE,
                         session_, 1u);
  g_fake_grammar_delay_ms = 0;
  EXPECT_EQ(LINCE_SCORED_STATUS_BUDGET_EXHAUSTED, result.status);
  EXPECT_EQ(0u, result.candidate_count);
  EXPECT_EQ(0u, result.strings_bytes);
  EXPECT_EQ(nullptr, result.candidates);
  EXPECT_EQ(nullptr, result.strings);
  EXPECT_EQ(1u, result.budget_exhausted);
  lince_scored_decode_free(&result);
  lince_scored_decode_free(&result);  // idempotent after failure
  EXPECT_EQ(nullptr, result.candidates);
  EXPECT_EQ(nullptr, result.strings);
}

TEST_F(ScoredLatticeAbiTest, FreeIsIdempotentOnAllocatedResult) {
  auto result = RunQuery("nifang", {}, 0u, session_);
  ASSERT_EQ(LINCE_SCORED_STATUS_OK, result.status);
  ASSERT_NE(nullptr, result.candidates);
  ASSERT_NE(nullptr, result.strings);
  lince_scored_decode_free(&result);
  EXPECT_EQ(nullptr, result.candidates);
  EXPECT_EQ(nullptr, result.strings);
  EXPECT_EQ(0u, result.candidate_count);
  EXPECT_EQ(0u, result.strings_bytes);
  lince_scored_decode_free(&result);
  EXPECT_EQ(nullptr, result.candidates);
  EXPECT_EQ(nullptr, result.strings);
  EXPECT_EQ(0u, result.candidate_count);
  EXPECT_EQ(0u, result.strings_bytes);
}

TEST_F(ScoredLatticeAbiTest, CapabilityRejectionsReturnUnsupported) {
  auto too_short = RunQuery("ni", {}, 0u, session_);
  EXPECT_EQ(LINCE_SCORED_STATUS_UNSUPPORTED, too_short.status);
  EXPECT_EQ(0u, too_short.candidate_count);
  EXPECT_EQ(nullptr, too_short.candidates);
  EXPECT_EQ(nullptr, too_short.strings);

  std::string bad_raw = "niFang";
  std::vector<uint32_t> offsets = {0, 1, 2, 3, 4, 5, 6};
  std::vector<uint8_t> chars = {'n', 'i', 'F', 'a', 'n', 'g'};
  std::vector<double> costs = {0, 0, 0, 0, 0, 0};
  std::vector<uint32_t> flags(6, LINCE_KEY_FLAG_ACTUAL);
  lince_scored_query_v1 query{};
  query.data_size = kQueryDataSize;
  query.abi_version = LINCE_SCORED_DECODE_ABI_VERSION;
  query.flags = 0;
  query.raw_len = 6;
  query.key_count = 6;
  query.key_candidate_count = 6;
  query.max_spellings = 32;
  query.max_sentences = 16;
  query.beam_width = 64;
  query.budget_ms = 12;
  query.session = static_cast<uintptr_t>(session_);
  query.raw = bad_raw.data();
  query.key_offsets = offsets.data();
  query.key_chars = chars.data();
  query.key_costs = costs.data();
  query.key_flags = flags.data();
  query.edit_cost_duplicate = 1.0;
  query.edit_cost_deletion = 1.5;
  query.edit_cost_insertion = 1.75;
  query.edit_cost_nearby_deletion = 1.25;
  query.edit_cost_transposition = 1.25;
  lince_scored_result_v1 result = LINCE_SCORED_RESULT_V1_INIT;
  EXPECT_EQ(LINCE_SCORED_STATUS_UNSUPPORTED,
            lince_scored_decode_query(&query, &result));
  EXPECT_EQ(LINCE_SCORED_STATUS_UNSUPPORTED, result.status);
  EXPECT_EQ(0u, result.candidate_count);
  EXPECT_EQ(nullptr, result.candidates);
  EXPECT_EQ(nullptr, result.strings);

  {
    std::ofstream other("other.schema.yaml");
    other << "schema:\n  schema_id: other\n  name: other\n";
  }
  RimeSessionId other_session = api_->create_session();
  ASSERT_NE(0u, other_session);
  ASSERT_TRUE(api_->select_schema(other_session, "other"));
  api_->set_option(other_session, "private_mode", 1);
  api_->set_option(other_session, "_no_learning", 1);
  auto other_result = RunQuery("nifang", {}, 0u, other_session);
  EXPECT_EQ(LINCE_SCORED_STATUS_UNSUPPORTED, other_result.status);
  EXPECT_EQ(0u, other_result.candidate_count);
  EXPECT_EQ(nullptr, other_result.candidates);
  EXPECT_EQ(nullptr, other_result.strings);
  api_->destroy_session(other_session);
  std::remove("other.schema.yaml");
}

}  // namespace

TEST_F(ScoredLatticeDecoderDirectTest, MultiwordSentenceRetainsPerWordFallback) {
  auto options = MakeOptions("nifangxin");
  auto result = Decode("nifangxin", options);
  const auto* candidate = FindCandidate(result, "你放心");
  ASSERT_NE(nullptr, candidate);
  EXPECT_EQ(0.0, candidate->grammar_weight);
  EXPECT_EQ(candidate->dictionary_weight, candidate->total_weight);
  // Best two-word path is 你放(-1.0) + 心(-1.3); one fallback per word.
  EXPECT_NEAR(-2.3 - 2*18.420680743952367 + 2*kFallbackPenalty, candidate->dictionary_weight, 1e-5);
}

TEST_F(ScoredLatticeDecoderDirectTest, BoundaryTranspositionChargedOnce) {
  // ni|fang -> nf|iang: adjacent raw keys cross a syllable boundary.
  for (const auto& raw : {std::string("nfiang"), std::string("nfiangxin")}) {
    auto options = MakeOptions(raw);
    auto result = Decode(raw, options);
    const auto* candidate = FindCandidate(result, raw == "nfiang" ? "你放" : "你放心");
    ASSERT_NE(nullptr, candidate);
    EXPECT_DOUBLE_EQ(1.25, candidate->spelling_cost);
    EXPECT_NEAR(candidate->dictionary_weight + candidate->grammar_weight,
                candidate->total_weight, 1e-9);
  }
}

TEST_F(ScoredLatticeAbiTest, ActiveGrammarAllowsSinglePhraseZeroContribution) {
  auto warmup = RunQuery("nifang", {}, LINCE_SCORED_QUERY_MODEL_ACTIVE, session_);
  lince_scored_decode_free(&warmup);
  const auto before = SnapshotUserDb();
  auto result = RunQuery("nifang", {}, LINCE_SCORED_QUERY_MODEL_ACTIVE, session_);
  ASSERT_EQ(LINCE_SCORED_STATUS_OK, result.status);
  ASSERT_EQ(1u, result.grammar_active);
  bool found = false;
  for (uint32_t i=0; i<result.candidate_count; ++i) {
    const auto& c = result.candidates[i];
    EXPECT_NEAR(c.dictionary_weight+c.grammar_weight,c.total_weight,1e-9);
    if (Text(result,i)=="你放" && c.grammar_weight==0.0) {
      found=true;
      EXPECT_DOUBLE_EQ(c.dictionary_weight,c.total_weight);
    }
  }
  EXPECT_TRUE(found);
  EXPECT_EQ(before, SnapshotUserDb());
  lince_scored_decode_free(&result);
}

TEST_F(ScoredLatticeDecoderDirectTest, NarrowDerivedReorderingRejectedAfterEdit) {
  auto options=MakeOptions("nixfng", {{2, {{'a',1.0,LINCE_KEY_FLAG_ADJACENT}}}});
  options.budget_ms=1000;
  auto result=Decode("nixfng",options);
  for (const auto& c : result) {
    if (c.text == "你放") {
      EXPECT_GT(c.spelling_cost, 1.0);
    }
  }
}
TEST_F(ScoredLatticeDecoderDirectTest, NarrowNormalDeletionContractionRetained) {
  auto options=MakeOptions("nixng", {{2, {{'f',1.0,LINCE_KEY_FLAG_ADJACENT}}}});
  options.budget_ms=1000;
  auto result=Decode("nixng",options);
  const auto* c=FindCandidate(result,"你放");
  ASSERT_NE(nullptr,c); EXPECT_DOUBLE_EQ(1.0,c->spelling_cost);
}
TEST_F(ScoredLatticeDecoderDirectTest, NarrowZeroEditDerivedSpellingRetained) {
  auto options=MakeOptions("niafng");options.budget_ms=1000;
  auto result=Decode("niafng",options);
  const auto* c=FindCandidate(result,"你放");
  ASSERT_NE(nullptr,c); EXPECT_DOUBLE_EQ(0.0,c->spelling_cost);
}
