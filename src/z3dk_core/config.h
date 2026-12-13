#ifndef Z3DK_CORE_CONFIG_H
#define Z3DK_CORE_CONFIG_H

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace z3dk {

struct MemoryRange {
  uint32_t start;
  uint32_t end;
  std::string reason;
};

struct UnknownConfigKey {
  std::string section;
  std::string key;
  int line = 0;

  std::string QualifiedName() const {
    return section.empty() ? key : (section + "." + key);
  }
};

struct Config {
  std::optional<std::string> preset;
  std::vector<std::string> include_paths;
  std::vector<std::string> defines;
  std::vector<std::string> emits;
  std::vector<std::string> main_files;
  std::optional<std::string> std_includes_path;
  std::optional<std::string> std_defines_path;
  std::optional<std::string> mapper;
  std::optional<std::string> rom_path;
  std::optional<int> rom_size;
  std::optional<std::string> symbols_format;
  std::optional<std::string> symbols_path;
  std::vector<MemoryRange> prohibited_memory_ranges;
  std::optional<bool> lsp_log_enabled;
  std::optional<std::string> lsp_log_path;
  std::optional<bool> warn_unused_symbols;
  std::optional<bool> warn_branch_outside_bank;
  std::optional<bool> warn_unknown_width;
  std::optional<bool> warn_org_collision;
  std::optional<bool> warn_unauthorized_hook;
  std::optional<bool> warn_stack_balance;
  std::optional<bool> warn_hook_return;
  std::optional<bool> warn_unindexed_slot_table;
  std::optional<bool> warn_forced_width_truncation;
  std::optional<bool> warn_spawn_unchecked;
  std::optional<bool> warn_poof_guard_missing;
  std::optional<bool> warn_cross_file_pushpc;
  std::optional<int> warn_bank_full_percent;
  std::optional<bool> lint_strict;
  std::optional<int> lint_m_width_bytes;
  std::optional<int> lint_x_width_bytes;
  std::vector<MemoryRange> slot_table_ranges;
  std::vector<MemoryRange> slot_table_exempt;
  std::vector<std::string> spawn_routines;
  std::vector<UnknownConfigKey> unknown_keys;
};

Config LoadConfigFile(const std::string& path, std::string* error);
Config LoadConfigIfExists(const std::string& path);

}  // namespace z3dk

#endif  // Z3DK_CORE_CONFIG_H
