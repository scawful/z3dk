#ifndef Z3DK_CORE_EMIT_H
#define Z3DK_CORE_EMIT_H

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "z3dk_core/assembler.h"

namespace z3dk {

struct HookContract {
  uint32_t address = 0;
  std::string name;
  std::string kind;
  std::string filename;
  int line = 0;
  int protected_size = 0;
  std::optional<int> expected_m;
  std::optional<int> expected_x;
  std::optional<int> expected_exit_m;
  std::optional<int> expected_exit_x;
  std::optional<bool> skip_abi;
};

struct TableField {
  std::string name;
  std::string type;
  int width = 0;
  int offset = 0;
};

struct TableRecord {
  std::string name;
  std::string symbol;
  std::optional<uint32_t> address;
  std::optional<uint32_t> pc;
  int stride = 0;
  std::optional<int> count;
  std::optional<uint32_t> terminator;
  int terminator_width = 0;
  std::vector<TableField> fields;
  std::string note;
  std::string filename;
  std::string source;
  int line = 0;
  std::string validation_rule;
  std::string validation_error;
};

std::string DiagnosticRuleId(const Diagnostic& diag);
std::vector<HookContract> ExtractHookContracts(const AssembleResult& result);
std::vector<TableRecord> ExtractTables(const AssembleResult& result);

std::string DiagnosticsToJson(const AssembleResult& result);
std::string DiagnosticsListToJson(const std::vector<Diagnostic>& diagnostics,
                                  bool success);
// `rom_sha256`/`rom_size` identify the output ROM written by the same
// assembler run. Leave them empty when no ROM was written (for example on
// assembly failure); consumers must then reject the hooks file.
std::string HooksToJson(const AssembleResult& result, const std::string& rom_path,
                        const std::string& rom_sha256 = "",
                        uint64_t rom_size = 0);
std::string AnnotationsToJson(const AssembleResult& result);
std::string TablesToJson(const AssembleResult& result,
                         const std::string& rom_path = "",
                         const std::string& rom_sha256 = "",
                         uint64_t rom_size = 0);
std::string SourceMapToJson(const SourceMap& map);
std::string SymbolsToMlb(const std::vector<Label>& labels);
std::string SymbolsToJson(const AssembleResult& result);

bool WriteTextFile(const std::string& path, std::string_view contents,
                   std::string* error);

}  // namespace z3dk

#endif  // Z3DK_CORE_EMIT_H
