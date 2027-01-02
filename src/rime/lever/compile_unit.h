//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_COMPILE_UNIT_H_
#define RIME_COMPILE_UNIT_H_

#include <cstdint>

#include <rime/common.h>
#include <rime_api.h>

namespace rime {

class CompileGraph;
class Config;
class DictChecksumCache;
class Dictionary;

// A unit of the compiling process. Each compiling module declares the files it
// writes and the units that must be compiled before it.
class RIME_DLL CompileUnit {
 public:
  CompileUnit() = default;
  CompileUnit(string id, uint64_t estimated_memory, function<bool()> run);
  CompileUnit(CompileUnit&&) = default;
  CompileUnit& operator=(CompileUnit&&) = default;
  CompileUnit(const CompileUnit&) = delete;
  CompileUnit& operator=(const CompileUnit&) = delete;

  const string& id() const { return id_; }
  // indices of the units that must be compiled before this one
  const vector<size_t>& prerequisites() const { return prerequisites_; }
  // output file names (without extension) this unit may write; files shared
  // by two units must not be written concurrently
  const vector<string>& outputs() const { return outputs_; }
  // estimated peak memory use in bytes, used for scheduling
  uint64_t estimated_memory() const { return estimated_memory_; }
  const function<bool()>& run() const { return run_; }

  // Records an output file (without extension). Units sharing an output are
  // serialized in declaration order.
  void AddOutput(string output);

 private:
  friend class CompileGraph;

  string id_;
  vector<size_t> prerequisites_;
  vector<string> outputs_;
  uint64_t estimated_memory_ = 0;
  function<bool()> run_;
};

enum class CompileUnitResult {
  kCreated,  // a compile unit was created
  kTrivial,  // the schema does not output anything
  kError,    // failed to create a compile unit
};

// Creates a compile unit that compiles the dictionary of the given schema.
// Takes ownership of |schema_config| in every case.
CompileUnitResult CreateDictionaryCompileUnit(const string& schema_id,
                                              the<Config> schema_config,
                                              bool verbose,
                                              CompileUnit* unit);

// The split compile units for a schema: one shared dictionary unit (primary
// table, reverse db and packs) and one per-schema prism unit. The dictionary
// unit id is derived from the dictionary identity so schemas sharing a
// dictionary reuse the same unit; the prism unit id is |schema_id|.
struct DictionaryCompileUnits {
  string dictionary_key;
  string dictionary_unit_id;
  CompileUnit dictionary_unit;
  CompileUnit prism_unit;
};

// Creates the split compile units for the given schema. Takes ownership of
// |schema_config| in every case. When |checksum_cache| is null the two units
// created here still share a private cache, so the dictionary checksum is
// computed once for them.
CompileUnitResult CreateDictionaryCompileUnits(
    const string& schema_id,
    the<Config> schema_config,
    bool verbose,
    DictionaryCompileUnits* units,
    DictChecksumCache* checksum_cache = nullptr);

// Adds the split compile units of a schema to |graph|. A shared dictionary
// unit is added only once per dictionary_key and every prism unit depends only
// on its own dictionary unit. |dictionary_units| maps dictionary_key to the
// already-added dictionary unit id. Passing the same |checksum_cache| for all
// schemas of one deployment cycle shares each dictionary's CRC32.
CompileUnitResult AddSchemaCompileUnits(
    const string& schema_id,
    the<Config> schema_config,
    bool verbose,
    CompileGraph* graph,
    map<string, string>* dictionary_units,
    DictChecksumCache* checksum_cache = nullptr);

// Estimates the peak memory of compiling the named dictionary from the sizes
// of all source files listed by its DictSettings::GetTables() (the dictionary
// itself plus every import_tables entry).
uint64_t EstimateCompileMemory(const string& dict_name);

// Compiles |dict| into artifacts resolved from |compiled_schema_path|.
bool CompileDictionary(Dictionary* dict,
                       const path& compiled_schema_path,
                       bool verbose = false);

// A graph of compile units. Dependencies are expressed as ordering constraints
// only: a failed unit does not prevent its successors from running.
class RIME_DLL CompileGraph {
 public:
  CompileGraph() = default;
  CompileGraph(const CompileGraph&) = delete;
  CompileGraph& operator=(const CompileGraph&) = delete;

  // Returns false if the unit is invalid or its id is already used.
  bool AddUnit(CompileUnit unit);
  // Declares that |prerequisite| is compiled before |dependent| when possible.
  // Declaration order wins: if |dependent| was declared earlier, the request
  // is ignored because output ordering already fixes declaration order.
  // Returns false only when either unit is unknown.
  bool AddDependency(const string& prerequisite, const string& dependent);

  size_t size() const { return units_.size(); }
  const CompileUnit& unit(size_t index) const { return units_[index]; }

 private:
  vector<CompileUnit> units_;
  map<string, size_t> unit_index_;
};

// Executes the compile units of a graph: sequentially when threading is
// disabled, or with a bounded worker pool otherwise.
class RIME_DLL CompileScheduler {
 public:
  struct Result {
    int success = 0;
    int failure = 0;
  };
  // Returns nullopt if the graph contains a cycle; unit failures are counted.
  std::optional<Result> Run(const CompileGraph& graph);

 private:
  bool RunUnit(const CompileUnit& unit);
};

}  // namespace rime

#endif  // RIME_COMPILE_UNIT_H_
