#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "z3dk_core/assembler.h"
#include "z3dk_core/config.h"
#include "z3dk_core/emit.h"
#include "z3dk_core/sha256.h"
#include "z3dk_core/lint.h"

#ifndef Z3DK_GIT_SHA
#define Z3DK_GIT_SHA "unknown"
#endif

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#include <shellapi.h>
#define isatty _isatty
#define fileno _fileno
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

fs::path PathFromUtf8(const std::string& utf8) {
#ifdef _WIN32
  std::u8string u8(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size());
  return fs::path(u8);
#else
  return fs::path(utf8);
#endif
}

std::string PathToUtf8(const fs::path& path) {
#ifdef _WIN32
  std::u8string u8 = path.u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
#else
  return path.string();
#endif
}

std::string PathToGenericUtf8(const fs::path& path) {
#ifdef _WIN32
  std::u8string u8 = path.generic_u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
#else
  return path.generic_string();
#endif
}

#ifdef _WIN32
bool GetUtf8CommandLineArgs(std::vector<std::string>* storage,
                            std::vector<const char*>* argv_out) {
  int wargc = 0;
  LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
  if (!wargv || wargc <= 0) {
    return false;
  }
  storage->clear();
  storage->reserve(static_cast<size_t>(wargc));
  for (int i = 0; i < wargc; ++i) {
    int len = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0,
                                  nullptr, nullptr);
    if (len <= 1) {
      storage->emplace_back();
      continue;
    }
    std::string utf8(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, utf8.data(), len,
                        nullptr, nullptr);
    storage->push_back(std::move(utf8));
  }
  LocalFree(wargv);
  argv_out->clear();
  argv_out->reserve(storage->size());
  for (const auto& arg : *storage) {
    argv_out->push_back(arg.c_str());
  }
  return true;
}
#endif

const char* kColorReset = "\033[0m";
const char* kColorRed = "\033[1;31m";
const char* kColorYellow = "\033[1;33m";
const char* kColorCyan = "\033[1;36m";
const char* kColorGreen = "\033[1;32m";
const char* kColorBold = "\033[1m";

  struct EmitTarget {
    enum class Kind {
      kDiagnostics,
      kSourceMap,
      kSymbolsWla,
      kSymbolsMlb,
      kSymbolsJson,
      kLint,
      kHooks,
      kAnnotations,
      kTables,
    } kind;
    std::string path;
  };

struct CliOptions {
  std::string asm_path;
  std::string rom_path;
  std::string config_path;
  std::string symbols_format;
  std::string symbols_path;
  std::vector<std::string> include_paths;
  std::vector<std::pair<std::string, std::string>> defines;
  std::vector<EmitTarget> emits;
  bool use_stdin = false;
  std::string stdin_name;
  std::optional<size_t> rom_size;
  bool blank_rom = false;
  std::optional<int> lint_m_width_bytes;
  std::optional<int> lint_x_width_bytes;
  std::optional<bool> lint_warn_unknown_width;
  std::optional<bool> lint_warn_branch_outside_bank;
  std::optional<bool> lint_warn_org_collision;
  std::optional<bool> lint_strict;
  std::vector<std::string> lint_error_rules;
  bool inject_snes_registers = false;
  bool show_summary = false;
  bool show_help = false;
  bool show_version = false;
  bool is_init = false;
  std::string project_name;
};

void PrintUsage(const char* name) {
  std::cout
      << "Usage: " << name << " [options] <asm_file | -> [rom_file]\n"
      << "       " << name << " --stdin [options] [rom_file]\n"
      << "       " << name << " init [project_name]\n\n"
      << "Options:\n"
      << "  --stdin                  Read ASM source from standard input\n"
      << "  --stdin-name=<name>      Virtual filename for --stdin diagnostics (default: <stdin>)\n"
      << "  --blank-rom=<size>       Start from a zero-filled ROM buffer (e.g. 512K, 4M, 0x80000)\n"
      << "  --rom-size=<size>        ROM size in bytes/KiB/MiB when creating or padding a ROM\n"
      << "  --config=<path>          Use z3dk.toml config file\n"
      << "  -I<path>, --include <p>  Add include search path\n"
      << "  -D<def>[=val], --define  Add define\n"
      << "  --symbols=<none|wla|nocash>\n"
      << "  --symbols-path=<file>    Override symbols output path\n"
      << "  --emit-symbols-json=<p>  Emit structured symbols JSON to <p>\n"
      << "  --emit=<target>          Emit diagnostics/sourcemap/symbols outputs\n"
      << "                           Examples: --emit=diagnostics.json\n"
      << "                                     --emit=sourcemap.json\n"
      << "                                     --emit=symbols.json\n"
      << "                                     --emit=symbols.mlb\n"
      << "                                     --emit=lint.json\n"
      << "                                     --emit=hooks.json\n"
      << "                                     --emit=annotations.json\n"
      << "                                     --emit=tables.json\n"
      << "  --lint-m-width=<8|16>    Default M width for lint (bytes)\n"
      << "  --lint-x-width=<8|16>    Default X width for lint (bytes)\n"
      << "  --lint-no-unknown-width  Disable M/X unknown width warnings\n"
      << "  --lint-no-branch         Disable branch-outside-bank warnings\n"
      << "  --lint-no-org            Disable ORG collision warnings\n"
      << "  --lint-strict            Fail build on any configured lint diagnostic\n"
      << "  --no-lint-strict         Disable strict lint failure from config\n"
      << "  --lint-error[=<rules>]   Promote all or comma-separated lint rules to errors\n"
      << "  --inject-snes-registers  Pre-define standard SNES hardware registers\n"
      << "  --summary                Enable CLI summary output\n"
      << "  --no-summary             Disable CLI summary output\n"
      << "  --version                Show version\n"
      << "  --help                   Show this message\n";
}

bool ParseByteSize(const std::string& raw, size_t* size_out,
                   std::string* error) {
  constexpr uint64_t kMaxRomBytes = 16ull * 1024ull * 1024ull;
  if (raw.empty()) {
    if (error) {
      *error = "ROM size is empty";
    }
    return false;
  }

  std::string text = raw;
  bool is_hex = false;
  if (text[0] == '$') {
    is_hex = true;
    text = text.substr(1);
  } else if (text.size() >= 2 && text[0] == '0' &&
             (text[1] == 'x' || text[1] == 'X')) {
    is_hex = true;
    text = text.substr(2);
  }

  if (text.empty()) {
    if (error) {
      *error = "Invalid ROM size: " + raw;
    }
    return false;
  }

  uint64_t value = 0;
  uint64_t multiplier = 1;
  if (is_hex) {
    for (char c : text) {
      if (!std::isxdigit(static_cast<unsigned char>(c))) {
        if (error) {
          *error = "Invalid ROM size: " + raw;
        }
        return false;
      }
      uint64_t digit = 0;
      if (c >= '0' && c <= '9') {
        digit = static_cast<uint64_t>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        digit = static_cast<uint64_t>(c - 'a' + 10);
      } else {
        digit = static_cast<uint64_t>(c - 'A' + 10);
      }
      if (value > (kMaxRomBytes - digit) / 16ull) {
        if (error) {
          *error = "ROM size out of range (max 16M): " + raw;
        }
        return false;
      }
      value = value * 16ull + digit;
    }
  } else {
    size_t idx = 0;
    while (idx < text.size() &&
           std::isdigit(static_cast<unsigned char>(text[idx]))) {
      uint64_t digit = static_cast<uint64_t>(text[idx] - '0');
      if (value > (kMaxRomBytes - digit) / 10ull) {
        if (error) {
          *error = "ROM size out of range (max 16M): " + raw;
        }
        return false;
      }
      value = value * 10ull + digit;
      ++idx;
    }
    if (idx == 0) {
      if (error) {
        *error = "Invalid ROM size: " + raw;
      }
      return false;
    }
    std::string suffix = text.substr(idx);
    for (char& c : suffix) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (suffix.empty() || suffix == "b") {
      multiplier = 1ull;
    } else if (suffix == "k" || suffix == "kb" || suffix == "kib") {
      multiplier = 1024ull;
    } else if (suffix == "m" || suffix == "mb" || suffix == "mib") {
      multiplier = 1024ull * 1024ull;
    } else {
      if (error) {
        *error = "Unknown ROM size unit in: " + raw;
      }
      return false;
    }
  }

  if (value == 0 || value > kMaxRomBytes / multiplier) {
    if (error) {
      *error = "ROM size must be between 1 byte and 16M: " + raw;
    }
    return false;
  }

  *size_out = static_cast<size_t>(value * multiplier);
  return true;
}

std::string NormalizeLintRuleName(std::string_view rule) {
  std::string out;
  out.reserve(rule.size());
  for (char c : rule) {
    if (std::isspace(static_cast<unsigned char>(c))) {
      continue;
    }
    if (c == '_') {
      out.push_back('-');
    } else {
      out.push_back(
          static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
  }
  return out;
}

bool MatchesLintRule(const z3dk::Diagnostic& diag, std::string_view raw_rule) {
  std::string rule = NormalizeLintRuleName(raw_rule);
  if (rule.empty()) {
    return false;
  }
  if (rule == "all" || rule == "*") {
    return true;
  }
  if (rule == "spawn-unchecked") {
    rule = "spawn-result-unchecked";
  }
  const std::string& msg = diag.message;
  std::string bracketed = "[" + rule + "]";
  if (msg.rfind(bracketed, 0) == 0) {
    return true;
  }
  if (rule == "org-collision") {
    return msg.rfind("ORG collision:", 0) == 0;
  }
  if (rule == "prohibited-memory-range" || rule == "prohibited-memory-ranges") {
    return msg.rfind("Write to prohibited memory range", 0) == 0;
  }
  if (rule == "unauthorized-hook") {
    return msg.rfind("Unauthorized hook at ", 0) == 0;
  }
  if (rule == "bank-capacity" || rule == "bank-full") {
    return msg.rfind("Bank $", 0) == 0;
  }
  if (rule == "unknown-width") {
    return msg.rfind("Immediate size depends on ", 0) == 0;
  }
  if (rule == "branch-outside-bank") {
    return msg.rfind("Branch target leaves current bank", 0) == 0;
  }
  if (rule == "stack-balance") {
    return msg.rfind("Stack ", 0) == 0;
  }
  if (rule == "hook-return") {
    return msg.rfind("Hook at ", 0) == 0 &&
           msg.find("returns with RTS") != std::string::npos;
  }
  if (rule == "unused-symbols" || rule == "unused-label") {
    return msg.rfind("Unused label:", 0) == 0;
  }
  return false;
}

void PrintDiagnostic(const z3dk::Diagnostic& diag, bool use_color) {
  if (!diag.raw.empty()) {
    std::cerr << diag.raw << "\n";
    return;
  }
  if (use_color) {
    std::cerr << kColorBold << diag.filename << kColorReset;
    if (diag.line > 0) {
      std::cerr << ":" << kColorCyan << diag.line << kColorReset;
    }
    std::cerr << ": ";
    if (diag.severity == z3dk::DiagnosticSeverity::kError) {
      std::cerr << kColorRed << "error" << kColorReset;
    } else {
      std::cerr << kColorYellow << "warning" << kColorReset;
    }
    std::cerr << ": " << diag.message << "\n";
  } else {
    const char* level = diag.severity == z3dk::DiagnosticSeverity::kError
                            ? "error"
                            : "warning";
    std::cerr << diag.filename;
    if (diag.line > 0) {
      std::cerr << ":" << diag.line;
    }
    std::cerr << ": " << level << ": " << diag.message << "\n";
  }
}

std::optional<std::pair<std::string, std::string>> ParseDefine(const std::string& text) {
  if (text.empty()) {
    return std::nullopt;
  }
  auto pos = text.find('=');
  if (pos == std::string::npos) {
    return std::make_pair(text, std::string());
  }
  return std::make_pair(text.substr(0, pos), text.substr(pos + 1));
}

std::string Basename(const std::string& path) {
  fs::path p = PathFromUtf8(path);
  return PathToUtf8(p.filename());
}

std::string FileStem(const std::string& path) {
  fs::path p = PathFromUtf8(path);
  return PathToUtf8(p.stem());
}

std::string FileExtension(const std::string& path) {
  fs::path p = PathFromUtf8(path);
  return PathToUtf8(p.extension());
}

std::optional<EmitTarget::Kind> ParseEmitKind(const std::string& kind,
                                              const std::string& path) {
  if (kind == "diagnostics") {
    return EmitTarget::Kind::kDiagnostics;
  }
  if (kind == "sourcemap" || kind == "source-map") {
    return EmitTarget::Kind::kSourceMap;
  }
  if (kind == "symbols") {
    if (FileExtension(path) == ".mlb") {
      return EmitTarget::Kind::kSymbolsMlb;
    }
    if (FileExtension(path) == ".json") {
      return EmitTarget::Kind::kSymbolsJson;
    }
    return EmitTarget::Kind::kSymbolsWla;
  }
  if (kind == "symbols-wla") {
    return EmitTarget::Kind::kSymbolsWla;
  }
  if (kind == "symbols-mlb") {
    return EmitTarget::Kind::kSymbolsMlb;
  }
  if (kind == "symbols-json") {
    return EmitTarget::Kind::kSymbolsJson;
  }
  if (kind == "symbols-auto") {
    if (FileExtension(path) == ".mlb") {
      return EmitTarget::Kind::kSymbolsMlb;
    }
    if (FileExtension(path) == ".json") {
      return EmitTarget::Kind::kSymbolsJson;
    }
    return EmitTarget::Kind::kSymbolsWla;
  }
  if (kind == "lint") {
    return EmitTarget::Kind::kLint;
  }
  if (kind == "hooks") {
    return EmitTarget::Kind::kHooks;
  }
  if (kind == "annotations") {
    return EmitTarget::Kind::kAnnotations;
  }
  if (kind == "tables") {
    return EmitTarget::Kind::kTables;
  }
  return std::nullopt;
}

bool ParseEmitTarget(const std::string& value, EmitTarget* target,
                     std::string* error) {
  if (value.empty()) {
    if (error) {
      *error = "--emit value is empty";
    }
    return false;
  }

  std::string kind;
  std::string path;
  auto colon = value.find(':');
  if (colon != std::string::npos) {
    kind = value.substr(0, colon);
    path = value.substr(colon + 1);
  } else {
    path = value;
    std::string base = Basename(value);
    auto dot = base.find('.');
    if (dot != std::string::npos) {
      kind = base.substr(0, dot);
    } else {
      kind = "symbols-auto";
    }
  }

  auto kind_value = ParseEmitKind(kind, path);
  if (!kind_value.has_value()) {
    if (error) {
      *error = "Unknown emit target: " + kind;
    }
    return false;
  }
  target->kind = *kind_value;
  target->path = path;
  return true;
}

bool ParseArgs(int argc, const char* argv[], CliOptions* options,
               std::string* error) {
  std::vector<std::string> positional;
  bool saw_stdin_dash = false;
  for (int i = 1; i < argc; ++i) {
    std::string arg(argv[i]);
    if (arg == "init") {
      options->is_init = true;
      if (i + 1 < argc && argv[i+1][0] != '-') {
        options->project_name = argv[++i];
      }
      continue;
    }
    if (arg == "--help" || arg == "-h") {
      options->show_help = true;
      return true;
    }
    if (arg == "--version") {
      options->show_version = true;
      return true;
    }
    if (arg == "--stdin") {
      options->use_stdin = true;
      continue;
    }
    if (arg == "-") {
      if (saw_stdin_dash) {
        if (error) {
          *error = "Too many positional arguments";
        }
        return false;
      }
      saw_stdin_dash = true;
      options->use_stdin = true;
      continue;
    }
    if (arg.rfind("--stdin-name=", 0) == 0) {
      options->stdin_name = arg.substr(std::string("--stdin-name=").size());
      if (options->stdin_name.empty()) {
        if (error) {
          *error = "--stdin-name requires a non-empty name";
        }
        return false;
      }
      continue;
    }
    if (arg == "--stdin-name") {
      if (i + 1 >= argc) {
        if (error) {
          *error = "--stdin-name requires a name";
        }
        return false;
      }
      options->stdin_name = argv[++i];
      if (options->stdin_name.empty()) {
        if (error) {
          *error = "--stdin-name requires a non-empty name";
        }
        return false;
      }
      continue;
    }
    if (arg.rfind("--blank-rom=", 0) == 0) {
      size_t parsed_size = 0;
      if (!ParseByteSize(arg.substr(std::string("--blank-rom=").size()),
                         &parsed_size, error)) {
        return false;
      }
      options->rom_size = parsed_size;
      options->blank_rom = true;
      continue;
    }
    if (arg == "--blank-rom") {
      if (i + 1 >= argc) {
        if (error) {
          *error = "--blank-rom requires a size";
        }
        return false;
      }
      size_t parsed_size = 0;
      if (!ParseByteSize(argv[++i], &parsed_size, error)) {
        return false;
      }
      options->rom_size = parsed_size;
      options->blank_rom = true;
      continue;
    }
    if (arg.rfind("--rom-size=", 0) == 0) {
      size_t parsed_size = 0;
      if (!ParseByteSize(arg.substr(std::string("--rom-size=").size()),
                         &parsed_size, error)) {
        return false;
      }
      options->rom_size = parsed_size;
      continue;
    }
    if (arg == "--rom-size") {
      if (i + 1 >= argc) {
        if (error) {
          *error = "--rom-size requires a size";
        }
        return false;
      }
      size_t parsed_size = 0;
      if (!ParseByteSize(argv[++i], &parsed_size, error)) {
        return false;
      }
      options->rom_size = parsed_size;
      continue;
    }
    if (arg.rfind("--config=", 0) == 0) {
      options->config_path = arg.substr(std::string("--config=").size());
      continue;
    }
    if (arg.rfind("--symbols=", 0) == 0) {
      options->symbols_format = arg.substr(std::string("--symbols=").size());
      continue;
    }
    if (arg.rfind("--symbols-path=", 0) == 0) {
      options->symbols_path = arg.substr(std::string("--symbols-path=").size());
      continue;
    }
    if (arg.rfind("--emit-symbols-json=", 0) == 0) {
      std::string out_path =
          arg.substr(std::string("--emit-symbols-json=").size());
      if (out_path.empty()) {
        if (error) {
          *error = "--emit-symbols-json requires a path";
        }
        return false;
      }
      options->emits.push_back(
          EmitTarget{EmitTarget::Kind::kSymbolsJson, std::move(out_path)});
      continue;
    }
    if (arg == "--emit-symbols-json") {
      if (i + 1 >= argc) {
        if (error) {
          *error = "--emit-symbols-json requires a path";
        }
        return false;
      }
      std::string out_path = argv[++i];
      if (out_path.empty()) {
        if (error) {
          *error = "--emit-symbols-json requires a path";
        }
        return false;
      }
      options->emits.push_back(
          EmitTarget{EmitTarget::Kind::kSymbolsJson, std::move(out_path)});
      continue;
    }
    if (arg.rfind("--emit=", 0) == 0) {
      EmitTarget target;
      std::string emit_error;
      if (!ParseEmitTarget(arg.substr(std::string("--emit=").size()), &target,
                           &emit_error)) {
        if (error) {
          *error = emit_error;
        }
        return false;
      }
      options->emits.push_back(target);
      continue;
    }
    if (arg == "--emit") {
      if (i + 1 >= argc) {
        if (error) {
          *error = "--emit requires a target";
        }
        return false;
      }
      EmitTarget target;
      std::string emit_error;
      if (!ParseEmitTarget(argv[++i], &target, &emit_error)) {
        if (error) {
          *error = emit_error;
        }
        return false;
      }
      options->emits.push_back(target);
      continue;
    }
    if (arg.rfind("--lint-m-width=", 0) == 0) {
      std::string value = arg.substr(std::string("--lint-m-width=").size());
      if (value == "16") {
        options->lint_m_width_bytes = 2;
      } else {
        options->lint_m_width_bytes = 1;
      }
      continue;
    }
    if (arg.rfind("--lint-x-width=", 0) == 0) {
      std::string value = arg.substr(std::string("--lint-x-width=").size());
      if (value == "16") {
        options->lint_x_width_bytes = 2;
      } else {
        options->lint_x_width_bytes = 1;
      }
      continue;
    }
    if (arg == "--lint-no-unknown-width") {
      options->lint_warn_unknown_width = false;
      continue;
    }
    if (arg == "--lint-no-branch") {
      options->lint_warn_branch_outside_bank = false;
      continue;
    }
    if (arg == "--lint-no-org") {
      options->lint_warn_org_collision = false;
      continue;
    }
    if (arg == "--lint-strict") {
      options->lint_strict = true;
      continue;
    }
    if (arg == "--no-lint-strict") {
      options->lint_strict = false;
      continue;
    }
    if (arg == "--lint-error") {
      options->lint_strict = true;
      continue;
    }
    if (arg.rfind("--lint-error=", 0) == 0) {
      std::string value = arg.substr(std::string("--lint-error=").size());
      std::stringstream ss(value);
      std::string item;
      bool added = false;
      while (std::getline(ss, item, ',')) {
        std::string normalized = NormalizeLintRuleName(item);
        if (!normalized.empty()) {
          options->lint_error_rules.push_back(std::move(normalized));
          added = true;
        }
      }
      if (!added) {
        if (error) {
          *error = "--lint-error requires at least one rule name";
        }
        return false;
      }
      continue;
    }
    if (arg == "--inject-snes-registers") {
      options->inject_snes_registers = true;
      continue;
    }
    if (arg == "--summary") {
      options->show_summary = true;
      continue;
    }
    if (arg == "--no-summary") {
      options->show_summary = false;
      continue;
    }
    if (arg == "-I" || arg == "--include") {
      if (i + 1 >= argc) {
        if (error) {
          *error = arg + " requires a path";
        }
        return false;
      }
      options->include_paths.push_back(argv[++i]);
      continue;
    }
    if (arg.rfind("-I", 0) == 0) {
      options->include_paths.push_back(arg.substr(2));
      continue;
    }
    if (arg == "-D" || arg == "--define") {
      if (i + 1 >= argc) {
        if (error) {
          *error = arg + " requires a value";
        }
        return false;
      }
      auto def = ParseDefine(argv[++i]);
      if (def.has_value()) {
        options->defines.push_back(*def);
      }
      continue;
    }
    if (arg.rfind("-D", 0) == 0) {
      auto def = ParseDefine(arg.substr(2));
      if (def.has_value()) {
        options->defines.push_back(*def);
      }
      continue;
    }

    if (!arg.empty() && arg[0] == '-') {
      if (error) {
        *error = "Unknown option: " + arg;
      }
      return false;
    }

    positional.push_back(std::move(arg));
  }

  if (options->use_stdin) {
    if (positional.size() == 1) {
      options->rom_path = positional[0];
    } else if (positional.size() > 1) {
      if (error) {
        *error = "Too many positional arguments when reading from stdin";
      }
      return false;
    }
  } else {
    if (positional.size() >= 1) {
      options->asm_path = positional[0];
    }
    if (positional.size() >= 2) {
      options->rom_path = positional[1];
    }
    if (positional.size() > 2) {
      if (error) {
        *error = "Too many positional arguments";
      }
      return false;
    }
  }

  return true;
}

bool ReadFile(const fs::path& path, std::vector<uint8_t>* data,
              std::string* error) {
  std::ifstream file(path, std::ios::binary);
  if (!file.is_open()) {
    if (error) {
      *error = "Unable to read file: " + PathToUtf8(path);
    }
    return false;
  }
  data->assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  return true;
}

bool WriteBinaryFile(const fs::path& path, const std::vector<uint8_t>& data,
                     std::string* error) {
  std::ofstream file(path, std::ios::binary);
  if (!file.is_open()) {
    if (error) {
      *error = "Unable to write file: " + PathToUtf8(path);
    }
    return false;
  }
  file.write(reinterpret_cast<const char*>(data.data()),
             static_cast<std::streamsize>(data.size()));
  if (!file.good()) {
    if (error) {
      *error = "Failed to write file: " + PathToUtf8(path);
    }
    return false;
  }
  return true;
}

std::string DefaultSymbolsPath(const CliOptions& options) {
  if (!options.symbols_path.empty()) {
    return options.symbols_path;
  }
  if (!options.rom_path.empty()) {
    fs::path path = PathFromUtf8(options.rom_path);
    return PathToUtf8(path.replace_extension(".sym"));
  }
  if (options.use_stdin) {
    return "stdin.sym";
  }
  fs::path path = PathFromUtf8(options.asm_path);
  return PathToUtf8(path.replace_extension(".sym"));
}

std::vector<std::pair<std::string, std::string>> MergeDefines(
    const std::vector<std::string>& config_defs,
    const std::vector<std::pair<std::string, std::string>>& cli_defs) {
  std::vector<std::pair<std::string, std::string>> out;
  out.reserve(config_defs.size() + cli_defs.size());
  for (const auto& def : config_defs) {
    auto parsed = ParseDefine(def);
    if (parsed.has_value()) {
      out.push_back(*parsed);
    }
  }
  out.insert(out.end(), cli_defs.begin(), cli_defs.end());
  return out;
}

// asar needs absolute paths, but its CLI writes paths under the working
// directory relative. Outputs use this to match (.sym [source files], source
// maps, hooks.json).
std::string RelativeIfInsideCwd(const fs::path& path) {
  std::error_code ec;
  fs::path rel = fs::relative(path, fs::current_path(), ec);
  if (ec || rel.empty() || *rel.begin() == "..") {
    return PathToUtf8(path.lexically_normal());
  }
  return PathToGenericUtf8(rel);
}

// Rewrites absolute source paths under the working directory to relative
// ones in the source map and in the WLA symbols [source files] section.
void RelativizeSourcePaths(z3dk::AssembleResult* result) {
  for (auto& file : result->source_map.files) {
    fs::path p = PathFromUtf8(file.path);
    if (p.is_absolute()) {
      file.path = RelativeIfInsideCwd(p);
    }
  }
  for (auto& region : result->write_regions) {
    if (!region.filename.empty()) {
      fs::path p = PathFromUtf8(region.filename);
      if (p.is_absolute()) {
        region.filename = RelativeIfInsideCwd(p);
      }
    }
    if (!region.macro_body_filename.empty()) {
      fs::path p = PathFromUtf8(region.macro_body_filename);
      if (p.is_absolute()) {
        region.macro_body_filename = RelativeIfInsideCwd(p);
      }
    }
  }
  for (auto& org : result->executed_orgs) {
    if (!org.filename.empty()) {
      fs::path p = PathFromUtf8(org.filename);
      if (p.is_absolute()) {
        org.filename = RelativeIfInsideCwd(p);
      }
    }
    if (!org.macro_body_filename.empty()) {
      fs::path p = PathFromUtf8(org.macro_body_filename);
      if (p.is_absolute()) {
        org.macro_body_filename = RelativeIfInsideCwd(p);
      }
    }
  }
  if (result->wla_symbols.empty()) {
    return;
  }
  std::istringstream in(result->wla_symbols);
  std::ostringstream out;
  std::string line;
  bool in_files = false;
  while (std::getline(in, line)) {
    if (!line.empty() && line[0] == '[') {
      in_files = line.rfind("[source files]", 0) == 0;
    } else if (in_files) {
      // "<id> <crc> <path>"
      size_t first = line.find(' ');
      size_t second = first == std::string::npos ? first : line.find(' ', first + 1);
      if (second != std::string::npos) {
        std::string path = line.substr(second + 1);
        fs::path p = PathFromUtf8(path);
        if (p.is_absolute()) {
          line = line.substr(0, second + 1) + RelativeIfInsideCwd(p);
        }
      }
    }
    out << line << '\n';
  }
  result->wla_symbols = out.str();
}

std::vector<std::string> ResolveIncludePaths(
    const std::vector<std::string>& paths, const fs::path& base_dir) {
  std::vector<std::string> out;
  out.reserve(paths.size());
  for (const auto& path : paths) {
    fs::path resolved = PathFromUtf8(path);
    if (!resolved.is_absolute() && !base_dir.empty()) {
      resolved = base_dir / resolved;
    }
    out.push_back(PathToUtf8(resolved.lexically_normal()));
  }
  return out;
}

std::string ResolveConfigPath(const std::string& path, const fs::path& base_dir) {
  if (path.empty()) {
    return path;
  }
  fs::path resolved = PathFromUtf8(path);
  if (!resolved.is_absolute() && !base_dir.empty()) {
    resolved = base_dir / resolved;
  }
  return PathToUtf8(resolved.lexically_normal());
}

bool DoInit(const CliOptions& options, std::string* error) {
  fs::path root = fs::current_path();
  if (!options.project_name.empty()) {
    root /= options.project_name;
  }

  if (fs::exists(root / "z3dk.toml")) {
    if (error) *error = "Project already initialized (z3dk.toml exists)";
    return false;
  }

  if (!options.project_name.empty()) {
    if (!fs::exists(root)) {
      if (!fs::create_directories(root)) {
        if (error) *error = "Failed to create project directory: " + root.string();
        return false;
      }
    }
  }

  // Create directories
  fs::create_directories(root / "src");
  fs::create_directories(root / "include");
  fs::create_directories(root / "assets");
  fs::create_directories(root / "build");

  // Create z3dk.toml
  std::ofstream toml(root / "z3dk.toml");
  toml << "preset = \"alttp\"\n"
       << "mapper = \"lorom\"\n"
       << "rom_size = 0x200000\n"
       << "include_paths = [\"src\", \"include\"]\n"
       << "symbols = \"wla\"\n"
       << "warn_unused_symbols = true\n"
       << "emit = [\"diagnostics.json\", \"symbols.mlb\", \"hooks.json\"]\n";
  toml.close();

  // Create main.asm
  std::ofstream main_asm(root / "src" / "main.asm");
  main_asm << "; Z3DK Project: " << (options.project_name.empty() ? "MyHack" : options.project_name) << "\n\n"
           << "incsrc \"alttp/all.asm\"\n\n"
           << "; Hook into Reset vector\n"
           << "HOOK $008000, JML\n"
           << "    ; Your custom initialization code here\n"
           << "    JML !Reset ; Call original reset\n"
           << "ENDHOOK\n\n"
           << "org $F00000 ; Use a high bank for new code\n"
           << "Main:\n"
           << "    RTS\n";
  main_asm.close();

  // Create .gitignore
  std::ofstream gitignore(root / ".gitignore");
  gitignore << "build/\n"
            << "*.sfc\n"
            << "*.smc\n"
            << "*.sym\n"
            << "diagnostics.json\n"
            << "hooks.json\n";
  gitignore.close();

  std::cout << "Project initialized in " << root.string() << "\n";
  return true;
}

}  // namespace

int main(int argc, const char* argv[]) {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);
  std::vector<std::string> utf8_arg_storage;
  std::vector<const char*> utf8_argv;
  if (GetUtf8CommandLineArgs(&utf8_arg_storage, &utf8_argv)) {
    argc = static_cast<int>(utf8_argv.size());
    argv = utf8_argv.data();
  }
#endif
  CliOptions options;
  std::string error;
  bool interactive_mode = false;
  if (argc == 1) {
    interactive_mode = true;
    std::cout << "Enter patch name: " << std::flush;
    if (!std::getline(std::cin, options.asm_path)) {
      return 1;
    }
    std::cout << "Enter ROM name: " << std::flush;
    if (!std::getline(std::cin, options.rom_path)) {
      return 1;
    }
  } else {
    if (!ParseArgs(argc, argv, &options, &error)) {
      std::cerr << error << "\n";
      PrintUsage(argv[0]);
      return 1;
    }

    if (options.show_help) {
      PrintUsage(argv[0]);
      return 0;
    }

    if (options.show_version) {
      std::cout << "z3asm (Z3DK " << Z3DK_GIT_SHA << ")\n";
      return 0;
    }

    if (options.is_init) {
      if (!DoInit(options, &error)) {
        std::cerr << error << "\n";
        return 1;
      }
      return 0;
    }
  }

  if (options.asm_path.empty() && !options.use_stdin) {
    std::cerr << "Missing asm_file argument\n";
    PrintUsage(argv[0]);
    return 1;
  }
  if (!options.symbols_format.empty() && options.symbols_format != "none" &&
      options.symbols_format != "wla" && options.symbols_format != "nocash") {
    std::cerr << "Unsupported symbols format: " << options.symbols_format << "\n";
    return 1;
  }

  fs::path asm_path;
  fs::path asm_dir;
  std::optional<std::string> stdin_contents;
  if (options.use_stdin) {
    std::string virtual_name =
        options.stdin_name.empty() ? "<stdin>" : options.stdin_name;
    fs::path virtual_path = PathFromUtf8(virtual_name);
    if (virtual_path.is_absolute()) {
      asm_path = virtual_path.lexically_normal();
    } else {
      asm_path = (fs::current_path() / virtual_path).lexically_normal();
    }
    asm_dir = asm_path.parent_path();
    stdin_contents.emplace(std::istreambuf_iterator<char>(std::cin),
                           std::istreambuf_iterator<char>());
  } else {
    asm_path = fs::absolute(PathFromUtf8(options.asm_path));
    if (!fs::exists(asm_path)) {
      std::cerr << "ASM file not found: " << PathToUtf8(asm_path) << "\n";
      return 1;
    }
    asm_dir = asm_path.parent_path();
  }

  std::string config_path = options.config_path;
  if (config_path.empty()) {
    fs::path candidate = asm_dir / "z3dk.toml";
    if (fs::exists(candidate)) {
      config_path = PathToUtf8(candidate);
    } else if (fs::exists("z3dk.toml")) {
      config_path = PathToUtf8(fs::absolute("z3dk.toml"));
    }
  }

  bool use_color = isatty(fileno(stderr));
  int total_errors = 0;
  int total_warnings = 0;

  z3dk::Config config;
  if (!config_path.empty()) {
    std::string config_error;
    config = z3dk::LoadConfigFile(config_path, &config_error);
    if (!config_error.empty()) {
      std::cerr << config_error << "\n";
      return 1;
    }

    for (const auto& unk : config.unknown_keys) {
      z3dk::Diagnostic diag;
      diag.severity = z3dk::DiagnosticSeverity::kWarning;
      diag.filename = config_path;
      diag.line = unk.line;
      diag.message = "unknown config key '" + unk.QualifiedName() + "'";
      PrintDiagnostic(diag, use_color);
      total_warnings++;
    }

    // Apply presets
    if (config.preset.has_value() && *config.preset == "alttp") {
      if (!config.mapper.has_value()) {
        config.mapper = "lorom";
      }
      // Add stdlib defines/includes if not explicitly overridden
      // The actual stdlib path depends on where z3dk is installed.
      // For now, we assume it's relative to the binary or in a known location.
    }
  }

  fs::path config_dir;
  if (!config_path.empty()) {
    config_dir = PathFromUtf8(config_path).parent_path();
  }

  if (options.symbols_format.empty() && config.symbols_format.has_value()) {
    options.symbols_format = *config.symbols_format;
  }
  if (options.symbols_path.empty() && config.symbols_path.has_value()) {
    options.symbols_path = ResolveConfigPath(*config.symbols_path, config_dir);
  }
  if (!options.symbols_format.empty() && options.symbols_format != "none" &&
      options.symbols_format != "wla" && options.symbols_format != "nocash") {
    std::cerr << "Unsupported symbols format: " << options.symbols_format << "\n";
    return 1;
  }

  if (!config.emits.empty()) {
    for (const auto& emit_value : config.emits) {
      EmitTarget target;
      std::string emit_error;
      if (!ParseEmitTarget(emit_value, &target, &emit_error)) {
        std::cerr << emit_error << "\n";
        return 1;
      }
      if (!config_dir.empty()) {
        fs::path emit_path = PathFromUtf8(target.path);
        if (!emit_path.is_absolute()) {
          target.path = PathToUtf8((config_dir / emit_path).lexically_normal());
        }
      }
      options.emits.push_back(target);
    }
  }

  std::vector<std::string> include_paths =
      ResolveIncludePaths(config.include_paths, config_dir);
  include_paths.push_back(PathToUtf8(asm_dir));
  std::vector<std::string> cli_include_paths =
      ResolveIncludePaths(options.include_paths, fs::current_path());
  include_paths.insert(include_paths.end(), cli_include_paths.begin(),
                       cli_include_paths.end());

  std::vector<std::pair<std::string, std::string>> defines =
      MergeDefines(config.defines, options.defines);
  if (config.mapper.has_value()) {
    defines.emplace_back("z3dk_mapper", *config.mapper);
  }

  std::vector<uint8_t> rom_data;
  if (options.blank_rom && options.rom_size.has_value()) {
    rom_data.assign(*options.rom_size, 0);
  } else if (!options.rom_path.empty() && fs::exists(PathFromUtf8(options.rom_path))) {
    if (!ReadFile(PathFromUtf8(options.rom_path), &rom_data, &error)) {
      std::cerr << error << "\n";
      return 1;
    }
    if (options.rom_size.has_value() && rom_data.size() < *options.rom_size) {
      rom_data.resize(*options.rom_size, 0);
    }
  } else if (options.rom_size.has_value()) {
    rom_data.assign(*options.rom_size, 0);
  } else if (config.rom_size.has_value()) {
    rom_data.resize(static_cast<size_t>(*config.rom_size), 0);
  }

  z3dk::AssembleOptions assemble_options;
  // Pass the main file relative to the working directory when possible, as
  // the asar CLI does, so .sym [source files] and source maps stay relative.
  assemble_options.patch_path = PathToUtf8(asm_path);
  assemble_options.rom_data = std::move(rom_data);
  assemble_options.include_paths = std::move(include_paths);
  assemble_options.defines = std::move(defines);
  if (stdin_contents.has_value()) {
    z3dk::MemoryFile mem_file;
    mem_file.path = PathToUtf8(asm_path);
    mem_file.contents = std::move(*stdin_contents);
    assemble_options.memory_files.push_back(std::move(mem_file));
  }
  fs::path exe_dir = fs::absolute(PathFromUtf8(argv[0])).parent_path();
  fs::path default_std_includes = exe_dir / "stdincludes.txt";
  if (fs::exists(default_std_includes)) {
    assemble_options.std_includes_path = PathToUtf8(default_std_includes);
  }
  fs::path default_std_defines = exe_dir / "stddefines.txt";
  if (fs::exists(default_std_defines)) {
    assemble_options.std_defines_path = PathToUtf8(default_std_defines);
  }
  if (config.std_includes_path.has_value()) {
    fs::path std_includes = PathFromUtf8(*config.std_includes_path);
    if (!std_includes.is_absolute() && !config_dir.empty()) {
      std_includes = config_dir / std_includes;
    }
    assemble_options.std_includes_path = PathToUtf8(std_includes.lexically_normal());
  }
  if (config.std_defines_path.has_value()) {
    fs::path std_defines = PathFromUtf8(*config.std_defines_path);
    if (!std_defines.is_absolute() && !config_dir.empty()) {
      std_defines = config_dir / std_defines;
    }
    assemble_options.std_defines_path = PathToUtf8(std_defines.lexically_normal());
  }
  assemble_options.capture_nocash_symbols =
      options.symbols_format == "nocash";
  assemble_options.inject_snes_registers = options.inject_snes_registers;

  z3dk::Assembler assembler;
  z3dk::AssembleResult result = assembler.Assemble(assemble_options);
  RelativizeSourcePaths(&result);

  for (const auto& diag : result.diagnostics) {
    if (diag.severity == z3dk::DiagnosticSeverity::kError) {
      total_errors++;
    } else {
      total_warnings++;
    }
    PrintDiagnostic(diag, use_color);
  }

  for (const auto& print : result.prints) {
    std::cout << print << "\n";
  }

  const bool lint_strict =
      options.lint_strict.value_or(config.lint_strict.value_or(false));
  const bool has_lint_emit = std::any_of(
      options.emits.begin(), options.emits.end(),
      [](const EmitTarget& emit) {
        return emit.kind == EmitTarget::Kind::kLint;
      });
  const bool enforce_lint = lint_strict || !options.lint_error_rules.empty();
  const bool should_run_lint = has_lint_emit || enforce_lint;

  std::optional<z3dk::LintResult> lint_result;
  bool lint_failed = false;
  if (should_run_lint) {
    z3dk::LintOptions lint_options;
    z3dk::ApplyLintConfig(config, &lint_options);
    // A width the user passed on the command line counts as explicit at
    // routine entry, so immediate-width checks run from the first opcode.
    if (options.lint_m_width_bytes.has_value()) {
      lint_options.default_m_width_bytes = *options.lint_m_width_bytes;
      lint_options.default_m_explicit = true;
    }
    if (options.lint_x_width_bytes.has_value()) {
      lint_options.default_x_width_bytes = *options.lint_x_width_bytes;
      lint_options.default_x_explicit = true;
    }
    if (options.lint_warn_unknown_width.has_value()) {
      lint_options.warn_unknown_width = *options.lint_warn_unknown_width;
    }
    if (options.lint_warn_branch_outside_bank.has_value()) {
      lint_options.warn_branch_outside_bank =
          *options.lint_warn_branch_outside_bank;
    }
    if (options.lint_warn_org_collision.has_value()) {
      lint_options.warn_org_collision = *options.lint_warn_org_collision;
    }
    lint_result = z3dk::RunLint(result, lint_options);

    if (lint_strict) {
      for (auto& diag : lint_result->diagnostics) {
        diag.severity = z3dk::DiagnosticSeverity::kError;
      }
    } else if (!options.lint_error_rules.empty()) {
      for (auto& diag : lint_result->diagnostics) {
        for (const auto& rule : options.lint_error_rules) {
          if (MatchesLintRule(diag, rule)) {
            diag.severity = z3dk::DiagnosticSeverity::kError;
            break;
          }
        }
      }
    }

    if (enforce_lint) {
      for (const auto& diag : lint_result->diagnostics) {
        if (diag.severity == z3dk::DiagnosticSeverity::kError) {
          lint_failed = true;
          total_errors++;
          PrintDiagnostic(diag, use_color);
        }
      }
    }
  }

  const bool overall_success = result.success && !lint_failed;

  if (overall_success) {
    if (!options.rom_path.empty()) {
      if (!WriteBinaryFile(PathFromUtf8(options.rom_path), result.rom_data, &error)) {
        std::cerr << error << "\n";
        return 1;
      }
    }

    if (!options.symbols_format.empty() && options.symbols_format != "none") {
      std::string sym_path = DefaultSymbolsPath(options);
      std::string symbols;
      if (options.symbols_format == "wla") {
        symbols = result.wla_symbols;
      } else if (options.symbols_format == "nocash") {
        symbols = result.nocash_symbols;
      }
      if (!symbols.empty()) {
        if (!z3dk::WriteTextFile(sym_path, symbols, &error)) {
          std::cerr << error << "\n";
          return 1;
        }
      } else {
        std::cerr << "No symbols generated.\n";
      }
    }
  }

  // Failed assemblies may still emit diagnostics/lint/annotations for editors.
  // Never emit hooks.json without a successful ROM image + sha256 binding —
  // a hooks payload without rom.sha256 can be applied to the wrong ROM.
  auto should_emit = [&](EmitTarget::Kind kind) {
    if (overall_success) {
      return true;
    }
    return kind == EmitTarget::Kind::kDiagnostics ||
           kind == EmitTarget::Kind::kLint ||
           kind == EmitTarget::Kind::kAnnotations ||
           kind == EmitTarget::Kind::kTables;
  };

  for (const auto& emit : options.emits) {
    if (!should_emit(emit.kind)) {
      continue;
    }
    std::string contents;
    switch (emit.kind) {
      case EmitTarget::Kind::kDiagnostics:
        contents = z3dk::DiagnosticsToJson(result);
        break;
      case EmitTarget::Kind::kSourceMap:
        contents = z3dk::SourceMapToJson(result.source_map);
        break;
      case EmitTarget::Kind::kSymbolsWla:
        contents = result.wla_symbols;
        break;
      case EmitTarget::Kind::kSymbolsMlb:
        contents = z3dk::SymbolsToMlb(result.labels);
        break;
      case EmitTarget::Kind::kSymbolsJson:
        contents = z3dk::SymbolsToJson(result);
        break;
      case EmitTarget::Kind::kLint: {
        bool lint_success = lint_result.has_value() && lint_result->success() &&
                            result.success;
        contents = z3dk::DiagnosticsListToJson(
            lint_result.has_value() ? lint_result->diagnostics
                                    : std::vector<z3dk::Diagnostic>{},
            lint_success);
        break;
      }
      case EmitTarget::Kind::kHooks: {
        // Identify the exact ROM bytes this run wrote, so consumers can
        // reject hooks that do not belong to a given patched ROM.
        std::string rom_sha256;
        uint64_t rom_size = 0;
        if (overall_success && !options.rom_path.empty()) {
          rom_sha256 = z3dk::Sha256Hex(result.rom_data);
          rom_size = result.rom_data.size();
        }
        contents = z3dk::HooksToJson(result, options.rom_path, rom_sha256,
                                     rom_size);
        break;
      }
      case EmitTarget::Kind::kAnnotations:
        contents = z3dk::AnnotationsToJson(result);
        break;
      case EmitTarget::Kind::kTables: {
        std::string rom_sha256;
        uint64_t rom_size = 0;
        if (result.success && !options.rom_path.empty()) {
          rom_sha256 = z3dk::Sha256Hex(result.rom_data);
          rom_size = result.rom_data.size();
        }
        contents = z3dk::TablesToJson(result, options.rom_path, rom_sha256,
                                      rom_size);
        break;
      }
    }
    if (!z3dk::WriteTextFile(emit.path, contents, &error)) {
      std::cerr << error << "\n";
      return 1;
    }
  }

  if (interactive_mode && overall_success) {
    std::cout << "Assembling completed without problems.\n";
  }

  if (options.show_summary) {
    // CLI Summary
    bool out_tty = isatty(fileno(stdout));
    if (out_tty) {
      std::cout << "\n" << (overall_success ? kColorGreen : kColorRed) << "Result: "
                << (overall_success ? "SUCCESS" : "FAILURE") << kColorReset << "\n";
    } else {
      std::cout << "\nResult: " << (overall_success ? "SUCCESS" : "FAILURE") << "\n";
    }

    int total_bytes = 0;
    for (const auto& block : result.written_blocks) {
      total_bytes += block.num_bytes;
    }

    std::cout << "Summary: " << total_errors << " errors, " << total_warnings << " warnings, "
              << (out_tty ? kColorCyan : "") << total_bytes << (out_tty ? kColorReset : "")
              << " bytes written.\n";
  }

  return overall_success ? 0 : 1;
}
