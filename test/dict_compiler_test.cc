//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <rime/dict/dict_compiler.h>
#include <rime/dict/dictionary.h>
#include <rime/dict/prism.h>
#include <rime/dict/table.h>

using namespace rime;
namespace fs = std::filesystem;

namespace {

void WriteFile(const path& file, const string& content) {
  std::ofstream out(file.to_utf8_string(), std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.good()) << file;
  out << content;
  out.close();
  ASSERT_TRUE(out.good()) << file;
}

void RemoveFile(const path& file) {
  std::error_code ec;
  fs::remove(file, ec);
}

string ReadFirstBytes(const path& file, size_t count) {
  std::ifstream in(file.to_utf8_string(), std::ios::binary);
  string data(count, '\0');
  in.read(&data[0], count);
  data.resize(static_cast<size_t>(in.gcount()));
  return data;
}

the<Dictionary> MakeTestDictionary(const string& dict_name,
                                   const string& table_name,
                                   const string& prism_name) {
  return the<Dictionary>(new Dictionary(
      dict_name, {}, {New<Table>(path(table_name + ".table.bin"))},
      New<Prism>(path(prism_name + ".prism.bin"))));
}

string SchemaYaml(const string& schema_id,
                  const string& dict_name,
                  const string& algebra,
                  const string& timestamp,
                  const string& rime_version = "1.19.2") {
  return "schema:\n"
         "  schema_id: " +
         schema_id +
         "\n"
         "  version: \"1\"\n"
         "speller:\n"
         "  algebra:\n"
         "    - " +
         algebra +
         "\n"
         "translator:\n"
         "  dictionary: " +
         dict_name +
         "\n"
         "__build_info:\n"
         "  rime_version: \"" +
         rime_version +
         "\"\n"
         "  timestamps:\n"
         "    " +
         schema_id + ": \"" + timestamp + "\"\n";
}

}  // namespace

TEST(RimeDictCompilerTest, SchemaChecksumIgnoresBuildInfoAndReusesPrism) {
  const string dict_name = "deep2_schema_checksum_test";
  const string prism_name = "deep2_schema_checksum_prism";
  const path dict_file(dict_name + ".dict.yaml");
  const path table_file(dict_name + ".table.bin");
  const path reverse_file(dict_name + ".reverse.bin");
  const path prism_file(prism_name + ".prism.bin");
  const path schema_a("deep2_schema_checksum_a.yaml");
  const path schema_b("deep2_schema_checksum_b.yaml");
  const path schema_c("deep2_schema_checksum_c.yaml");
  for (const auto& f : {dict_file, table_file, reverse_file, prism_file,
                        schema_a, schema_b, schema_c}) {
    RemoveFile(f);
  }

  WriteFile(dict_file,
            "---\n"
            "name: " +
                dict_name +
                "\n"
                "version: \"1\"\n"
                "sort: original\n"
                "...\n"
                "a\ta\t10\n"
                "b\tb\t5\n");
  const string schema_id = "deep2_schema_checksum_schema";
  WriteFile(schema_a, SchemaYaml(schema_id, dict_name, "xform/^a$/A/",
                                 "file-time-v1:1/1000000000:100:0"));
  WriteFile(schema_b, SchemaYaml(schema_id, dict_name, "xform/^a$/A/",
                                 "file-time-v1:1/1000000000:999:7", "1.20.0"));
  WriteFile(schema_c, SchemaYaml(schema_id, dict_name, "xform/^b$/B/",
                                 "file-time-v1:1/1000000000:100:0"));

  auto dict = MakeTestDictionary(dict_name, dict_name, prism_name);
  dict->Remove();
  {
    DictCompiler compiler(dict.get());
    ASSERT_TRUE(compiler.Compile(schema_a));
  }
  uint32_t checksum_a = 0;
  {
    Prism prism(prism_file);
    ASSERT_TRUE(prism.Load());
    checksum_a = prism.schema_file_checksum();
  }

  // Different build metadata, same semantic schema: checksum must match and
  // the prism must not be rebuilt.
  const auto marked = fs::file_time_type::clock::now() - std::chrono::hours(2);
  fs::last_write_time(prism_file, marked);
  const auto marked_readback = fs::last_write_time(prism_file);
  {
    DictCompiler compiler(dict.get());
    ASSERT_TRUE(compiler.Compile(schema_b));
  }
  EXPECT_EQ(marked_readback, fs::last_write_time(prism_file));
  {
    Prism prism(prism_file);
    ASSERT_TRUE(prism.Load());
    EXPECT_EQ(checksum_a, prism.schema_file_checksum());
  }

  // A real algebra change must change the checksum and rebuild the prism.
  {
    DictCompiler compiler(dict.get());
    ASSERT_TRUE(compiler.Compile(schema_c));
  }
  EXPECT_NE(marked_readback, fs::last_write_time(prism_file));
  {
    Prism prism(prism_file);
    ASSERT_TRUE(prism.Load());
    EXPECT_NE(checksum_a, prism.schema_file_checksum());
  }

  for (const auto& f : {dict_file, table_file, reverse_file, prism_file,
                        schema_a, schema_b, schema_c}) {
    RemoveFile(f);
  }
}

TEST(RimeDictCompilerTest, LegacyPrismFormatIsInvalidatedAndRebuilt) {
  const string dict_name = "deep2_legacy_format_test";
  const string prism_name = "deep2_legacy_format_prism";
  const path dict_file(dict_name + ".dict.yaml");
  const path table_file(dict_name + ".table.bin");
  const path reverse_file(dict_name + ".reverse.bin");
  const path prism_file(prism_name + ".prism.bin");
  const path schema_file("deep2_legacy_format_schema.yaml");
  for (const auto& f :
       {dict_file, table_file, reverse_file, prism_file, schema_file}) {
    RemoveFile(f);
  }

  WriteFile(dict_file,
            "---\n"
            "name: " +
                dict_name +
                "\n"
                "version: \"1\"\n"
                "sort: original\n"
                "...\n"
                "a\ta\t10\n");
  WriteFile(schema_file,
            SchemaYaml("deep2_legacy_schema", dict_name, "xform/^a$/A/",
                       "file-time-v1:1/1000000000:100:0"));

  auto dict = MakeTestDictionary(dict_name, dict_name, prism_name);
  dict->Remove();
  {
    DictCompiler compiler(dict.get());
    ASSERT_TRUE(compiler.Compile(schema_file));
  }
  uint32_t checksum_before = 0;
  {
    Prism prism(prism_file);
    ASSERT_TRUE(prism.Load());
    checksum_before = prism.schema_file_checksum();
  }

  // Rewrite the metadata format field to the old 5.0 format, as an old
  // deployment would have left it.
  {
    std::fstream file(prism_file.to_utf8_string(),
                      std::ios::binary | std::ios::in | std::ios::out);
    ASSERT_TRUE(file.good());
    char format[32] = {};
    const char legacy[] = "Rime::Prism/5.0";
    std::memcpy(format, legacy, sizeof(legacy) - 1);
    file.seekp(0);
    file.write(format, sizeof(format));
    ASSERT_TRUE(file.good());
  }
  {
    Prism prism(prism_file);
    EXPECT_FALSE(prism.Load());
  }

  // The next compile must reject the legacy prism and rebuild it as 6.0.
  {
    DictCompiler compiler(dict.get());
    ASSERT_TRUE(compiler.Compile(schema_file));
  }
  EXPECT_EQ(0u, ReadFirstBytes(prism_file, 17).find("Rime::Prism/6.0"));
  {
    Prism prism(prism_file);
    ASSERT_TRUE(prism.Load());
    EXPECT_EQ(checksum_before, prism.schema_file_checksum());
  }

  for (const auto& f :
       {dict_file, table_file, reverse_file, prism_file, schema_file}) {
    RemoveFile(f);
  }
}

TEST(RimeDictCompilerTest, ChecksumCacheComputesOnceAcrossThreads) {
  DictChecksumCache cache;
  std::atomic<int> calls{0};
  constexpr int kThreads = 8;
  std::vector<std::thread> threads;
  std::atomic<bool> mismatch{false};
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&] {
      uint32_t value = cache.GetOrCompute("same-key", [&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ++calls;
        return 0x12345678u;
      });
      if (value != 0x12345678u) {
        mismatch = true;
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_FALSE(mismatch);
  EXPECT_EQ(1, calls.load());
  EXPECT_EQ(1u, cache.compute_count());

  EXPECT_EQ(0xabcdef01u,
            cache.GetOrCompute("other-key", [] { return 0xabcdef01u; }));
  EXPECT_EQ(2u, cache.compute_count());
}

TEST(RimeDictCompilerTest, ChecksumCacheKeyNormalizesSourcePaths) {
  const path file("deep3_key_norm_test.dict.yaml");
  WriteFile(file, "---\nname: deep3_key_norm_test\nversion: \"1\"\n...\n");
  vector<path> direct{path("deep3_key_norm_test.dict.yaml")};
  vector<path> detour{path("./deep3_key_norm_test.dict.yaml")};
  EXPECT_EQ(DictChecksumCache::MakeKey("deep3_key_norm_test", direct),
            DictChecksumCache::MakeKey("deep3_key_norm_test", detour));
  EXPECT_NE(DictChecksumCache::MakeKey("deep3_key_norm_test", direct),
            DictChecksumCache::MakeKey("other_dict", direct));
  RemoveFile(file);
}

TEST(RimeDictCompilerTest, SharedChecksumCacheComputesOncePerDeployment) {
  const string dict_name = "deep3_shared_checksum_test";
  const string prism_one = "deep3_shared_prism_one";
  const string prism_two = "deep3_shared_prism_two";
  const path dict_file(dict_name + ".dict.yaml");
  const path table_file(dict_name + ".table.bin");
  const path reverse_file(dict_name + ".reverse.bin");
  const path prism_one_file(prism_one + ".prism.bin");
  const path prism_two_file(prism_two + ".prism.bin");
  const path schema_one("deep3_shared_schema_one.yaml");
  const path schema_two("deep3_shared_schema_two.yaml");
  for (const auto& f : {dict_file, table_file, reverse_file, prism_one_file,
                        prism_two_file, schema_one, schema_two}) {
    RemoveFile(f);
  }

  WriteFile(dict_file,
            "---\n"
            "name: " +
                dict_name +
                "\n"
                "version: \"1\"\n"
                "sort: original\n"
                "...\n"
                "a\ta\t10\n"
                "b\tb\t5\n");
  WriteFile(schema_one,
            SchemaYaml("deep3_schema_one", dict_name, "xform/^a$/A/",
                       "file-time-v1:1/1000000000:1:0"));
  WriteFile(schema_two,
            SchemaYaml("deep3_schema_two", dict_name, "xform/^a$/X/",
                       "file-time-v1:1/1000000000:2:0"));

  // Two schemas sharing one dictionary within one deployment cycle: the
  // dictionary CRC32 must be computed only once.
  DictChecksumCache deployment_cache;
  {
    auto dict_one = MakeTestDictionary(dict_name, dict_name, prism_one);
    dict_one->Remove();
    DictCompiler compiler(dict_one.get());
    compiler.set_checksum_cache(&deployment_cache);
    ASSERT_TRUE(compiler.Compile(schema_one));
  }
  {
    auto dict_two = MakeTestDictionary(dict_name, dict_name, prism_two);
    DictCompiler compiler(dict_two.get());
    compiler.set_checksum_cache(&deployment_cache);
    ASSERT_TRUE(compiler.Compile(schema_two));
  }
  EXPECT_EQ(1u, deployment_cache.compute_count());

  uint32_t checksum_before = 0;
  {
    Prism prism(prism_one_file);
    ASSERT_TRUE(prism.Load());
    checksum_before = prism.dict_file_checksum();
  }

  // The next deployment cycle gets a fresh cache: it performs one real CRC32
  // over the modified source and rebuilds the stale prism.
  WriteFile(dict_file,
            "---\n"
            "name: " +
                dict_name +
                "\n"
                "version: \"1\"\n"
                "sort: original\n"
                "...\n"
                "a\ta\t10\n"
                "b\tb\t5\n"
                "c\tc\t1\n");
  DictChecksumCache next_deployment_cache;
  {
    auto dict_three = MakeTestDictionary(dict_name, dict_name, prism_one);
    DictCompiler compiler(dict_three.get());
    compiler.set_checksum_cache(&next_deployment_cache);
    ASSERT_TRUE(compiler.Compile(schema_one));
  }
  EXPECT_EQ(1u, next_deployment_cache.compute_count());
  {
    Prism prism(prism_one_file);
    ASSERT_TRUE(prism.Load());
    EXPECT_NE(checksum_before, prism.dict_file_checksum());
  }

  for (const auto& f : {dict_file, table_file, reverse_file, prism_one_file,
                        prism_two_file, schema_one, schema_two}) {
    RemoveFile(f);
  }
}
