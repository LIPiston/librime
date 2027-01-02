//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

#include <gtest/gtest.h>

#include <rime/config.h>
#include <rime/dict/dict_compiler.h>
#include <rime/lever/compile_unit.h>

using namespace rime;

static CompileUnit MakeUnit(const string& id,
                            function<bool()> run,
                            uint64_t estimated_memory = 0) {
  return CompileUnit(id, estimated_memory, std::move(run));
}

TEST(RimeCompileUnitTest, EmptyGraph) {
  CompileGraph graph;
  CompileScheduler scheduler;
  auto result = scheduler.Run(graph);
  ASSERT_TRUE(result);
  EXPECT_EQ(0, result->success);
  EXPECT_EQ(0, result->failure);
}

TEST(RimeCompileUnitTest, RunsInDependencyOrder) {
  CompileGraph graph;
  std::mutex mutex;
  vector<string> order;
  auto record = [&](const string& id) {
    std::lock_guard<std::mutex> lock(mutex);
    order.push_back(id);
    return true;
  };

  ASSERT_TRUE(
      graph.AddUnit(MakeUnit("first", [&] { return record("first"); })));
  ASSERT_TRUE(
      graph.AddUnit(MakeUnit("second", [&] { return record("second"); })));
  ASSERT_TRUE(
      graph.AddUnit(MakeUnit("third", [&] { return record("third"); })));
  ASSERT_TRUE(graph.AddDependency("first", "third"));

  CompileScheduler scheduler;
  auto result = scheduler.Run(graph);
  ASSERT_TRUE(result);
  EXPECT_EQ(3, result->success);
  EXPECT_EQ(0, result->failure);

  auto pos = [&](const string& id) {
    return std::find(order.begin(), order.end(), id) - order.begin();
  };
  ASSERT_EQ(3u, order.size());
  EXPECT_LT(pos("first"), pos("third"));
}

TEST(RimeCompileUnitTest, SerializesUnitsSharingAnOutput) {
  CompileGraph graph;
  std::atomic<int> active{0};
  std::atomic<bool> overlapped{false};
  auto work = [&]() {
    if (active.fetch_add(1) != 0) {
      overlapped = true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    active.fetch_sub(1);
    return true;
  };

  CompileUnit first = MakeUnit("first", work);
  first.AddOutput("shared");
  CompileUnit second = MakeUnit("second", work);
  second.AddOutput("shared");
  ASSERT_TRUE(graph.AddUnit(std::move(first)));
  ASSERT_TRUE(graph.AddUnit(std::move(second)));

  CompileScheduler scheduler;
  auto result = scheduler.Run(graph);
  ASSERT_TRUE(result);
  EXPECT_EQ(2, result->success);
  EXPECT_EQ(0, result->failure);
  EXPECT_FALSE(overlapped);
}

TEST(RimeCompileUnitTest, DuplicateOutputsOnSameUnitDoNotCreateCycle) {
  CompileGraph graph;
  CompileUnit unit = MakeUnit("unit", [] { return true; });
  unit.AddOutput("shared");
  unit.AddOutput("shared");
  ASSERT_TRUE(graph.AddUnit(std::move(unit)));

  CompileScheduler scheduler;
  auto result = scheduler.Run(graph);
  ASSERT_TRUE(result);
  EXPECT_EQ(1, result->success);
  EXPECT_EQ(0, result->failure);
}

TEST(RimeCompileUnitTest, SerializedUnitsRunOnCallingThread) {
  CompileGraph graph;
  const auto caller = std::this_thread::get_id();
  std::atomic<int> on_caller{0};
  auto check = [&] {
    if (std::this_thread::get_id() == caller) {
      ++on_caller;
    }
    return true;
  };
  ASSERT_TRUE(graph.AddUnit(MakeUnit("first", check)));
  ASSERT_TRUE(graph.AddUnit(MakeUnit("second", check)));
  ASSERT_TRUE(graph.AddDependency("first", "second"));

  CompileScheduler scheduler;
  auto result = scheduler.Run(graph);
  ASSERT_TRUE(result);
  EXPECT_EQ(2, result->success);
  EXPECT_EQ(0, result->failure);
  EXPECT_EQ(2, on_caller);
}

TEST(RimeCompileUnitTest, FailureDoesNotBlockSuccessors) {
  CompileGraph graph;
  std::atomic<int> good_runs{0};
  ASSERT_TRUE(graph.AddUnit(MakeUnit("bad", [] { return false; })));
  ASSERT_TRUE(graph.AddUnit(MakeUnit("good", [&] { return ++good_runs > 0; })));
  ASSERT_TRUE(graph.AddDependency("bad", "good"));

  CompileScheduler scheduler;
  auto result = scheduler.Run(graph);
  ASSERT_TRUE(result);
  EXPECT_EQ(1, result->success);
  EXPECT_EQ(1, result->failure);
  EXPECT_EQ(1, good_runs);
}

TEST(RimeCompileUnitTest, RejectsInvalidUnits) {
  CompileGraph graph;
  EXPECT_FALSE(graph.AddUnit(CompileUnit()));
  ASSERT_TRUE(graph.AddUnit(MakeUnit("a", [] { return true; })));
  EXPECT_FALSE(graph.AddUnit(MakeUnit("a", [] { return true; })));
  ASSERT_TRUE(graph.AddUnit(MakeUnit("b", [] { return true; })));
  EXPECT_FALSE(graph.AddDependency("missing", "a"));
  EXPECT_FALSE(graph.AddDependency("a", "missing"));
  EXPECT_TRUE(graph.AddDependency("a", "b"));
  EXPECT_TRUE(graph.AddDependency("a", "a"));
}

TEST(RimeCompileUnitTest, DeclarationOrderWinsOverContradictingDependency) {
  CompileGraph graph;
  std::mutex mutex;
  vector<string> order;
  auto record = [&](const string& id) {
    std::lock_guard<std::mutex> lock(mutex);
    order.push_back(id);
    return true;
  };
  ASSERT_TRUE(graph.AddUnit(MakeUnit("b", [&] { return record("b"); })));
  ASSERT_TRUE(graph.AddUnit(MakeUnit("a", [&] { return record("a"); })));
  // "a" was declared after "b"; this request is ignored instead of creating a
  // cycle with declaration order.
  EXPECT_TRUE(graph.AddDependency("a", "b"));

  CompileScheduler scheduler;
  auto result = scheduler.Run(graph);
  ASSERT_TRUE(result);
  EXPECT_EQ(2, result->success);
  EXPECT_EQ(0, result->failure);
}

namespace {

the<Config> MakeSchemaConfig(const string& schema_id,
                             const string& dict_name,
                             const string& prism_name) {
  the<Config> config(new Config());
  config->SetString("schema/schema_id", schema_id);
  config->SetString("translator/dictionary", dict_name);
  config->SetString("translator/prism", prism_name);
  return config;
}

}  // namespace

TEST(RimeCompileUnitTest, SharedDictionaryPrismsHaveNoSerialDependency) {
  CompileGraph graph;
  map<string, string> dictionary_units;
  ASSERT_EQ(CompileUnitResult::kCreated,
            AddSchemaCompileUnits(
                "cu_schema_a",
                MakeSchemaConfig("cu_schema_a", "cu_shared_dict", "cu_prism_a"),
                false, &graph, &dictionary_units));
  ASSERT_EQ(CompileUnitResult::kCreated,
            AddSchemaCompileUnits(
                "cu_schema_b",
                MakeSchemaConfig("cu_schema_b", "cu_shared_dict", "cu_prism_b"),
                false, &graph, &dictionary_units));

  ASSERT_EQ(3u, graph.size());
  EXPECT_EQ(1u, dictionary_units.size());
  EXPECT_EQ("dict:cu_shared_dict", graph.unit(0).id());
  EXPECT_EQ("cu_schema_a", graph.unit(1).id());
  EXPECT_EQ("cu_schema_b", graph.unit(2).id());

  // Only the shared dictionary unit is a prerequisite for each prism unit;
  // there is no dependency between schemas or from a schema to its dependency.
  EXPECT_TRUE(graph.unit(0).prerequisites().empty());
  EXPECT_EQ((vector<size_t>{0}), graph.unit(1).prerequisites());
  EXPECT_EQ((vector<size_t>{0}), graph.unit(2).prerequisites());

  const auto& dict_outputs = graph.unit(0).outputs();
  EXPECT_NE(dict_outputs.end(),
            std::find(dict_outputs.begin(), dict_outputs.end(),
                      "cu_shared_dict.table"));
  EXPECT_NE(
      dict_outputs.end(),
      std::find(dict_outputs.begin(), dict_outputs.end(), "cu_shared_dict"));
  EXPECT_EQ((vector<string>{"cu_prism_a.prism"}), graph.unit(1).outputs());
  EXPECT_EQ((vector<string>{"cu_prism_b.prism"}), graph.unit(2).outputs());
}

TEST(RimeCompileUnitTest, PrismsSharingTableRunInParallelAfterTable) {
  CompileGraph graph;
  std::atomic<bool> table_done{false};
  std::atomic<bool> prism_before_table{false};
  std::atomic<int> prism_started{0};
  std::mutex mutex;
  std::condition_variable cv;

  CompileUnit table = MakeUnit("dict:shared", [&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    table_done = true;
    return true;
  });
  table.AddOutput("cu_shared");
  ASSERT_TRUE(graph.AddUnit(std::move(table)));

  auto prism_work = [&](const string& id) {
    if (!table_done) {
      prism_before_table = true;
    }
    if (++prism_started == 2) {
      cv.notify_all();
    }
    std::unique_lock<std::mutex> lock(mutex);
    if (!cv.wait_for(lock, std::chrono::seconds(2),
                     [&] { return prism_started.load() == 2; })) {
      return false;
    }
    (void)id;
    return true;
  };
  CompileUnit prism_a = MakeUnit("prism:a", [&] { return prism_work("a"); });
  prism_a.AddOutput("cu_prism_a");
  ASSERT_TRUE(graph.AddUnit(std::move(prism_a)));
  CompileUnit prism_b = MakeUnit("prism:b", [&] { return prism_work("b"); });
  prism_b.AddOutput("cu_prism_b");
  ASSERT_TRUE(graph.AddUnit(std::move(prism_b)));
  ASSERT_TRUE(graph.AddDependency("dict:shared", "prism:a"));
  ASSERT_TRUE(graph.AddDependency("dict:shared", "prism:b"));

  CompileScheduler scheduler;
  auto result = scheduler.Run(graph);
  ASSERT_TRUE(result);
  EXPECT_EQ(3, result->success);
  EXPECT_EQ(0, result->failure);
  EXPECT_FALSE(prism_before_table.load());
  EXPECT_EQ(2, prism_started.load());
}

TEST(RimeCompileUnitTest, SerializesUnitsWritingSharedDictionaryTable) {
  CompileGraph graph;
  std::atomic<int> active{0};
  std::atomic<bool> overlapped{false};
  auto work = [&]() {
    if (active.fetch_add(1) != 0) {
      overlapped = true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    active.fetch_sub(1);
    return true;
  };
  CompileUnit first = MakeUnit("dict:a", work);
  first.AddOutput("cu_table");
  first.AddOutput("cu_table.reverse");
  CompileUnit second = MakeUnit("dict:b", work);
  second.AddOutput("cu_table");
  second.AddOutput("cu_table.reverse");
  ASSERT_TRUE(graph.AddUnit(std::move(first)));
  ASSERT_TRUE(graph.AddUnit(std::move(second)));

  CompileScheduler scheduler;
  auto result = scheduler.Run(graph);
  ASSERT_TRUE(result);
  EXPECT_EQ(2, result->success);
  EXPECT_FALSE(overlapped.load());
}

TEST(RimeCompileUnitTest, EstimatesAllImportedDictionarySourceFiles) {
  namespace fs = std::filesystem;
  const path root("cu_mem_root.dict.yaml");
  const path imported_a("cu_mem_a.dict.yaml");
  const path imported_b("cu_mem_b.dict.yaml");
  for (const auto& f : {root, imported_a, imported_b}) {
    std::error_code ec;
    fs::remove(f, ec);
  }
  const string root_content =
      "---\n"
      "name: cu_mem_root\n"
      "version: \"1\"\n"
      "import_tables:\n"
      "  - cu_mem_a\n"
      "  - cu_mem_b\n"
      "...\n"
      "root\tz\t1\n";
  const string a_content =
      "---\nname: cu_mem_a\nversion: \"1\"\n...\n"
      "aaaaaaaaaa\ta\t1\n";
  const string b_content =
      "---\nname: cu_mem_b\nversion: \"1\"\n...\n"
      "bbbbbbbbbbbbbbbbbbbb\tb\t1\n";
  {
    std::ofstream out(root.to_utf8_string(), std::ios::binary);
    out << root_content;
  }
  {
    std::ofstream out(imported_a.to_utf8_string(), std::ios::binary);
    out << a_content;
  }
  {
    std::ofstream out(imported_b.to_utf8_string(), std::ios::binary);
    out << b_content;
  }

  const uint64_t total_size =
      root_content.size() + a_content.size() + b_content.size();
  EXPECT_EQ(total_size * 32, EstimateCompileMemory("cu_mem_root"));

  for (const auto& f : {root, imported_a, imported_b}) {
    std::error_code ec;
    fs::remove(f, ec);
  }
}
