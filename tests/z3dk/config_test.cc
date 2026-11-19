#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "z3dk_core/config.h"
#include "z3dk_core/lint.h"

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void Expect(bool cond, const std::string& msg) {
  if (!cond) {
    std::cerr << "FAIL: " << msg << "\n";
    ++g_failures;
  }
}

fs::path WriteTempToml(const std::string& name, const std::string& contents) {
  fs::path dir = fs::temp_directory_path() / "z3dk_config_test";
  fs::create_directories(dir);
  fs::path path = dir / name;
  std::ofstream out(path);
  out << contents;
  out.close();
  return path;
}

void TestFlatBackwardsCompat() {
  fs::path path = WriteTempToml(
      "flat.toml",
      "preset = \"alttp\"\n"
      "mapper = \"lorom\"\n"
      "rom_size = 0x200000\n"
      "include_paths = [\"src\", \"include\"]\n"
      "defines = [\"FOO=1\", \"BAR\"]\n"
      "main = \"main.asm\"\n"
      "symbols = \"wla\"\n"
      "warn_unused_symbols = false\n"
      "warn_org_collision = false\n"
      "warn_stack_balance = false\n"
      "warn_unauthorized_hook = false\n"
      "warn_hook_return = false\n"
      "warn_unknown_width = false\n"
      "warn_branch_outside_bank = false\n"
      "warn_unindexed_slot_table = false\n"
      "warn_forced_width_truncation = false\n"
      "warn_spawn_unchecked = false\n"
      "warn_poof_guard_missing = false\n"
      "warn_cross_file_pushpc = false\n"
      "prohibited_memory_ranges = [\n"
      "  \"$7EF300-$7EF304: overlay flags\",\n"
      "]\n"
      "emit = [\"diagnostics.json\", \"lint.json\"]\n");

  std::string err;
  z3dk::Config cfg = z3dk::LoadConfigFile(path.string(), &err);
  Expect(err.empty(), "flat config load error: " + err);
  Expect(cfg.unknown_keys.empty(), "flat config should have no unknown keys");
  Expect(cfg.preset == "alttp", "flat preset");
  Expect(cfg.mapper == "lorom", "flat mapper");
  Expect(cfg.rom_size == 0x200000, "flat rom_size");
  Expect(cfg.include_paths.size() == 2 && cfg.include_paths[1] == "include",
         "flat include_paths");
  Expect(cfg.defines.size() == 2 && cfg.defines[0] == "FOO=1", "flat defines");
  Expect(cfg.main_files.size() == 1 && cfg.main_files[0] == "main.asm",
         "flat main_files");
  Expect(cfg.prohibited_memory_ranges.size() == 1 &&
             cfg.prohibited_memory_ranges[0].start == 0x7EF300 &&
             cfg.prohibited_memory_ranges[0].end == 0x7EF305 &&
             cfg.prohibited_memory_ranges[0].reason == "overlay flags",
         "flat prohibited_memory_ranges");

  z3dk::LintOptions lint_opts;
  z3dk::ApplyLintConfig(cfg, &lint_opts);
  Expect(!lint_opts.warn_unused_symbols, "ApplyLintConfig unused");
  Expect(!lint_opts.warn_org_collision, "ApplyLintConfig org_collision");
  Expect(!lint_opts.warn_stack_balance, "ApplyLintConfig stack_balance");
  Expect(!lint_opts.warn_unauthorized_hook, "ApplyLintConfig unauthorized_hook");
  Expect(!lint_opts.warn_hook_return, "ApplyLintConfig hook_return");
  Expect(!lint_opts.warn_unknown_width, "ApplyLintConfig unknown_width");
  Expect(!lint_opts.warn_branch_outside_bank,
         "ApplyLintConfig branch_outside_bank");
  Expect(!lint_opts.warn_unindexed_slot_table,
         "ApplyLintConfig unindexed_slot_table");
  Expect(!lint_opts.warn_forced_width_truncation,
         "ApplyLintConfig forced_width_truncation");
  Expect(!lint_opts.warn_spawn_unchecked, "ApplyLintConfig spawn_unchecked");
  Expect(!lint_opts.warn_poof_guard_missing,
         "ApplyLintConfig poof_guard_missing");
  Expect(!lint_opts.warn_cross_file_pushpc,
         "ApplyLintConfig cross_file_pushpc");
  Expect(lint_opts.prohibited_memory_ranges.size() == 1,
         "ApplyLintConfig prohibited_memory_ranges");
}

void TestNestedTablesAndUnknownKeys() {
  fs::path path = WriteTempToml(
      "nested.toml",
      "[project]\n"
      "preset = \"alttp\"\n"
      "mapper = \"lorom\"\n"
      "main = \"Oracle_main.asm\"\n"
      "symbols = \"wla\"\n"
      "rom_path = \"out.sfc\"\n"
      "\n"
      "[project.defines]\n"
      "ORACLE = \"1\"\n"
      "DEBUG = \"0\"\n"
      "\n"
      "[project.include_paths]\n"
      "paths = [\n"
      "  \".\",\n"
      "  \"Core\",\n"
      "]\n"
      "\n"
      "[emit]\n"
      "diagnostics = \"diagnostics.json\"\n"
      "symbols_mlb = \"out.mlb\"\n"
      "hooks = \"hooks.json\"\n"
      "\n"
      "[lint]\n"
      "strict = true\n"
      "m_width = 16\n"
      "x_width = 8\n"
      "stack_balance = false\n"
      "warn_unused_symbols = false\n"
      "check_hooks = true\n"
      "bogus_list = [\n"
      "  \"a\",\n"
      "  \"b\",\n"
      "]\n"
      "\n"
      "[project.lint]\n"
      "poof_guard_missing = false\n"
      "cross_file_pushpc = false\n"
      "\n"
      "[lint.prohibited_memory_ranges]\n"
      "\"$7EF300-$7EF304\" = \"ZSOW overlay flags\"\n"
      "\n"
      "[memory]\n"
      "rom_size = 0x200000\n"
      "bank_full_percent = 90\n"
      "slot_table_exempt = [\"$0D50\"]\n"
      "\n"
      "[lsp]\n"
      "log_enabled = true\n"
      "log_path = \"z3lsp.log\"\n"
      "\n"
      "[hooks]\n"
      "root = \".\"\n");

  std::string err;
  z3dk::Config cfg = z3dk::LoadConfigFile(path.string(), &err);
  Expect(err.empty(), "nested config load error: " + err);
  Expect(cfg.preset == "alttp", "nested preset");
  Expect(cfg.mapper == "lorom", "nested mapper");
  Expect(cfg.main_files.size() == 1 && cfg.main_files[0] == "Oracle_main.asm",
         "nested main");
  Expect(cfg.symbols_format == "wla", "nested symbols");
  Expect(cfg.rom_path == "out.sfc", "nested rom_path");
  Expect(cfg.defines.size() == 2 && cfg.defines[0] == "ORACLE=1" &&
             cfg.defines[1] == "DEBUG=0",
         "nested project.defines");
  Expect(cfg.include_paths.size() == 2 && cfg.include_paths[1] == "Core",
         "nested project.include_paths");
  Expect(cfg.emits.size() == 3 &&
             cfg.emits[0] == "diagnostics:diagnostics.json" &&
             cfg.emits[1] == "symbols-mlb:out.mlb" &&
             cfg.emits[2] == "hooks:hooks.json",
         "nested emit table");
  Expect(cfg.lint_strict == true, "nested lint.strict");
  Expect(cfg.lint_m_width_bytes == 2, "nested lint.m_width=16");
  Expect(cfg.lint_x_width_bytes == 1, "nested lint.x_width=8");
  Expect(cfg.warn_stack_balance == false, "nested lint.stack_balance");
  Expect(cfg.warn_unused_symbols == false, "nested lint.warn_unused_symbols");
  Expect(cfg.warn_poof_guard_missing == false,
         "nested project.lint.poof_guard_missing");
  Expect(cfg.warn_cross_file_pushpc == false,
         "nested project.lint.cross_file_pushpc");
  Expect(cfg.prohibited_memory_ranges.size() == 1 &&
             cfg.prohibited_memory_ranges[0].start == 0x7EF300 &&
             cfg.prohibited_memory_ranges[0].end == 0x7EF305 &&
             cfg.prohibited_memory_ranges[0].reason == "ZSOW overlay flags",
         "nested lint.prohibited_memory_ranges map");
  Expect(cfg.rom_size == 0x200000, "nested memory.rom_size");
  Expect(cfg.warn_bank_full_percent == 90, "nested memory.bank_full_percent");
  Expect(cfg.slot_table_exempt.size() == 1 &&
             cfg.slot_table_exempt[0].start == 0x0D50,
         "nested memory.slot_table_exempt");
  Expect(cfg.lsp_log_enabled == true && cfg.lsp_log_path == "z3lsp.log",
         "nested lsp section");

  Expect(cfg.unknown_keys.size() == 3,
         "expected 3 unknown keys, got " +
             std::to_string(cfg.unknown_keys.size()));
  if (cfg.unknown_keys.size() == 3) {
    Expect(cfg.unknown_keys[0].QualifiedName() == "lint.check_hooks" &&
               cfg.unknown_keys[0].line == 29,
           "unknown key 0: " + cfg.unknown_keys[0].QualifiedName() + ":" +
               std::to_string(cfg.unknown_keys[0].line));
    Expect(cfg.unknown_keys[1].QualifiedName() == "lint.bogus_list" &&
               cfg.unknown_keys[1].line == 30,
           "unknown key 1: " + cfg.unknown_keys[1].QualifiedName() + ":" +
               std::to_string(cfg.unknown_keys[1].line));
    Expect(cfg.unknown_keys[2].QualifiedName() == "hooks.root",
           "unknown key 2: " + cfg.unknown_keys[2].QualifiedName());
  }

  z3dk::LintOptions opts;
  z3dk::ApplyLintConfig(cfg, &opts);
  Expect(opts.default_m_width_bytes == 2 && opts.default_x_width_bytes == 1,
         "ApplyLintConfig widths");
  Expect(opts.warn_bank_full_percent == 90,
         "ApplyLintConfig bank_full_percent");
  Expect(!opts.warn_stack_balance && !opts.warn_poof_guard_missing &&
             !opts.warn_cross_file_pushpc,
         "ApplyLintConfig toggles");
}

void TestInlineDottedKeys() {
  fs::path path = WriteTempToml(
      "dotted.toml",
      "project.mapper = 'hirom'\n"
      "lint.warn_hook_return = false\n"
      "memory.warn_bank_full_percent = 85\n"
      "lint.not_a_real_key = 1\n");

  std::string err;
  z3dk::Config cfg = z3dk::LoadConfigFile(path.string(), &err);
  Expect(err.empty(), "dotted load error: " + err);
  Expect(cfg.mapper == "hirom", "dotted project.mapper");
  Expect(cfg.warn_hook_return == false, "dotted lint.warn_hook_return");
  Expect(cfg.warn_bank_full_percent == 85,
         "dotted memory.warn_bank_full_percent");
  Expect(cfg.unknown_keys.size() == 1 &&
             cfg.unknown_keys[0].QualifiedName() == "lint.not_a_real_key" &&
             cfg.unknown_keys[0].line == 4,
         "dotted unknown key");
}

}  // namespace

int main() {
  TestFlatBackwardsCompat();
  TestNestedTablesAndUnknownKeys();
  TestInlineDottedKeys();
  if (g_failures == 0) {
    std::cout << "z3dk_config_test PASS\n";
    return EXIT_SUCCESS;
  }
  std::cerr << "z3dk_config_test FAIL (" << g_failures << " failures)\n";
  return EXIT_FAILURE;
}
