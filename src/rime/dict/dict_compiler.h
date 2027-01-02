//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-11-27 GONG Chen <chen.sst@gmail.com>
//
#ifndef RIME_DICT_COMPILER_H_
#define RIME_DICT_COMPILER_H_

#include <rime/common.h>
#include <rime/dict/vocabulary.h>
#include <rime_api.h>

namespace rime {

class Dictionary;
class Prism;
class Table;
class ReverseDb;
class DictSettings;
class EditDistanceCorrector;
class EntryCollector;
class ResourceResolver;

// Shares primary dictionary checksum computations across the compile units of
// one deployment cycle. Entries live only for that cycle: the first lookup for
// a key always reads the real source files, and concurrent lookups for the same
// dictionary wait for that single computation instead of repeating it.
class RIME_DLL DictChecksumCache {
 public:
  DictChecksumCache();
  ~DictChecksumCache();
  DictChecksumCache(const DictChecksumCache&) = delete;
  DictChecksumCache& operator=(const DictChecksumCache&) = delete;

  // Returns the checksum cached for |key|, calling |compute| exactly once.
  uint32_t GetOrCompute(const string& key, const function<uint32_t()>& compute);
  // Number of times the real compute callback ran.
  size_t compute_count() const;
  // Builds a normalized key from the dictionary name and ordered source files.
  static string MakeKey(const string& dict_name,
                        const vector<path>& dict_files,
                        const string& preset_vocabulary_path = string());

 private:
  struct Impl;
  the<Impl> impl_;
};

class DictCompiler {
 public:
  enum Options {
    kRebuildPrism = 1,
    kRebuildTable = 2,
    kRebuild = kRebuildPrism | kRebuildTable,
    kDump = 4,
    // Split scheduling: compile only one half of the artifacts.
    kSkipPrism = 8,
    kSkipTable = 16,
  };

  RIME_DLL explicit DictCompiler(Dictionary* dictionary);
  RIME_DLL virtual ~DictCompiler();

  RIME_DLL bool Compile(const path& schema_file);
  void set_options(int options) { options_ = options; }
  void set_checksum_cache(DictChecksumCache* cache) { checksum_cache_ = cache; }

 private:
  uint32_t CacheDictFileChecksum(uint32_t initial_checksum,
                                 const vector<path>& dict_files,
                                 DictSettings& settings);
  bool BuildTable(int table_index,
                  EntryCollector& collector,
                  DictSettings* settings,
                  const vector<path>& dict_files,
                  uint32_t dict_file_checksum);
  bool BuildPrism(const path& schema_file,
                  uint32_t dict_file_checksum,
                  uint32_t schema_file_checksum,
                  const Syllabary& syllabary);
  bool BuildReverseDb(DictSettings* settings,
                      const Syllabary& syllabary,
                      const Vocabulary& vocabulary,
                      const ReverseLookupTable& stems,
                      uint32_t dict_file_checksum);

  const string& dict_name_;
  const vector<string>& packs_;
  an<Prism> prism_;
  an<EditDistanceCorrector> correction_;
  vector<of<Table>> tables_;
  int options_ = 0;
  DictChecksumCache* checksum_cache_ = nullptr;
  the<ResourceResolver> source_resolver_;
  the<ResourceResolver> target_resolver_;
};

}  // namespace rime

#endif  // RIME_DICT_COMPILER_H_
