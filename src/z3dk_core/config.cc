#include "z3dk_core/config.h"

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string_view>

namespace z3dk {
namespace {

std::string Trim(std::string_view text) {
  size_t start = 0;
  while (start < text.size() &&
         std::isspace(static_cast<unsigned char>(text[start])) != 0) {
    ++start;
  }
  size_t end = text.size();
  while (end > start &&
         std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
    --end;
  }
  return std::string(text.substr(start, end - start));
}

std::string StripComments(const std::string& line) {
  bool in_double = false;
  bool in_single = false;
  bool escape = false;
  for (size_t i = 0; i < line.size(); ++i) {
    char c = line[i];
    if (in_double) {
      if (escape) {
        escape = false;
        continue;
      }
      if (c == '\\') {
        escape = true;
        continue;
      }
      if (c == '"') {
        in_double = false;
      }
      continue;
    }
    if (in_single) {
      if (c == '\'') {
        in_single = false;
      }
      continue;
    }
    if (c == '"') {
      in_double = true;
      continue;
    }
    if (c == '\'') {
      in_single = true;
      continue;
    }
    if (c == '#') {
      return line.substr(0, i);
    }
  }
  return line;
}

std::string UnescapeString(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  bool escape = false;
  for (char c : text) {
    if (escape) {
      switch (c) {
        case 'n':
          out.push_back('\n');
          break;
        case 't':
          out.push_back('\t');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case '\\':
        case '"':
          out.push_back(c);
          break;
        default:
          out.push_back(c);
          break;
      }
      escape = false;
    } else if (c == '\\') {
      escape = true;
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string ParseStringValue(std::string_view value) {
  std::string trimmed = Trim(value);
  if (trimmed.size() >= 2 && trimmed.front() == '"' && trimmed.back() == '"') {
    return UnescapeString(
        std::string_view(trimmed).substr(1, trimmed.size() - 2));
  }
  if (trimmed.size() >= 2 && trimmed.front() == '\'' &&
      trimmed.back() == '\'') {
    return trimmed.substr(1, trimmed.size() - 2);
  }
  return trimmed;
}

std::vector<std::string> ParseStringArray(std::string_view value) {
  std::vector<std::string> out;
  std::string trimmed = Trim(value);
  if (trimmed.size() < 2 || trimmed.front() != '[' || trimmed.back() != ']') {
    if (!trimmed.empty()) {
      out.push_back(ParseStringValue(trimmed));
    }
    return out;
  }
  std::string inner = trimmed.substr(1, trimmed.size() - 2);
  std::string current;
  bool in_double = false;
  bool in_single = false;
  bool escape = false;
  for (char c : inner) {
    if (in_double) {
      current.push_back(c);
      if (escape) {
        escape = false;
      } else if (c == '\\') {
        escape = true;
      } else if (c == '"') {
        in_double = false;
      }
      continue;
    }
    if (in_single) {
      current.push_back(c);
      if (c == '\'') {
        in_single = false;
      }
      continue;
    }
    if (c == '"') {
      in_double = true;
      current.push_back(c);
      continue;
    }
    if (c == '\'') {
      in_single = true;
      current.push_back(c);
      continue;
    }
    if (c == ',') {
      std::string token = Trim(current);
      if (!token.empty()) {
        out.push_back(ParseStringValue(token));
      }
      current.clear();
      continue;
    }
    current.push_back(c);
  }
  std::string token = Trim(current);
  if (!token.empty()) {
    out.push_back(ParseStringValue(token));
  }
  return out;
}

std::optional<int> ParseInt(std::string_view value) {
  std::string trimmed = Trim(value);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  char* end = nullptr;
  long parsed = std::strtol(trimmed.c_str(), &end, 0);
  if (end == trimmed.c_str() || *end != '\0') {
    return std::nullopt;
  }
  return static_cast<int>(parsed);
}

std::optional<int> ParseWidthBytes(std::string_view value) {
  auto parsed = ParseInt(value);
  if (!parsed.has_value()) {
    return std::nullopt;
  }
  if (*parsed == 8 || *parsed == 1) {
    return 1;
  }
  if (*parsed == 16 || *parsed == 2) {
    return 2;
  }
  return std::nullopt;
}

std::optional<bool> ParseBool(std::string_view value) {
  std::string trimmed = Trim(value);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  std::string lower;
  lower.reserve(trimmed.size());
  for (char c : trimmed) {
    lower.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (lower == "true" || lower == "1" || lower == "yes" || lower == "on") {
    return true;
  }
  if (lower == "false" || lower == "0" || lower == "no" || lower == "off") {
    return false;
  }
  return std::nullopt;
}

bool ContainsArrayStart(std::string_view value) {
  bool in_double = false;
  bool in_single = false;
  bool escape = false;
  for (char c : value) {
    if (in_double) {
      if (escape) {
        escape = false;
      } else if (c == '\\') {
        escape = true;
      } else if (c == '"') {
        in_double = false;
      }
      continue;
    }
    if (in_single) {
      if (c == '\'') {
        in_single = false;
      }
      continue;
    }
    if (c == '"') {
      in_double = true;
      continue;
    }
    if (c == '\'') {
      in_single = true;
      continue;
    }
    if (c == '[') {
      return true;
    }
  }
  return false;
}

int ArrayBracketDelta(std::string_view value) {
  bool in_double = false;
  bool in_single = false;
  bool escape = false;
  int delta = 0;
  for (char c : value) {
    if (in_double) {
      if (escape) {
        escape = false;
      } else if (c == '\\') {
        escape = true;
      } else if (c == '"') {
        in_double = false;
      }
      continue;
    }
    if (in_single) {
      if (c == '\'') {
        in_single = false;
      }
      continue;
    }
    if (c == '"') {
      in_double = true;
      continue;
    }
    if (c == '\'') {
      in_single = true;
      continue;
    }
    if (c == '[') {
      ++delta;
    } else if (c == ']') {
      --delta;
    }
  }
  return delta;
}

size_t FindEqualsOutsideQuotes(std::string_view text) {
  bool in_double = false;
  bool in_single = false;
  bool escape = false;
  for (size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (in_double) {
      if (escape) {
        escape = false;
      } else if (c == '\\') {
        escape = true;
      } else if (c == '"') {
        in_double = false;
      }
      continue;
    }
    if (in_single) {
      if (c == '\'') {
        in_single = false;
      }
      continue;
    }
    if (c == '"') {
      in_double = true;
      continue;
    }
    if (c == '\'') {
      in_single = true;
      continue;
    }
    if (c == '=') {
      return i;
    }
  }
  return std::string_view::npos;
}

bool SplitDottedPath(std::string_view text, std::vector<std::string>* parts) {
  parts->clear();
  std::string current;
  bool in_double = false;
  bool in_single = false;
  bool escape = false;
  for (size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (in_double) {
      current.push_back(c);
      if (escape) {
        escape = false;
      } else if (c == '\\') {
        escape = true;
      } else if (c == '"') {
        in_double = false;
      }
      continue;
    }
    if (in_single) {
      current.push_back(c);
      if (c == '\'') {
        in_single = false;
      }
      continue;
    }
    if (c == '"') {
      in_double = true;
      current.push_back(c);
      continue;
    }
    if (c == '\'') {
      in_single = true;
      current.push_back(c);
      continue;
    }
    if (c == '.') {
      std::string seg = ParseStringValue(current);
      if (seg.empty()) {
        return false;
      }
      parts->push_back(std::move(seg));
      current.clear();
      continue;
    }
    current.push_back(c);
  }
  if (in_double || in_single) {
    return false;
  }
  std::string seg = ParseStringValue(current);
  if (seg.empty()) {
    return false;
  }
  parts->push_back(std::move(seg));
  return true;
}

bool ParseTableHeader(std::string_view trimmed, std::string* out_section) {
  if (trimmed.size() < 3 || trimmed.front() != '[' || trimmed.back() != ']') {
    return false;
  }
  // Reject array-of-tables headers [[...]] here; only standard [table] headers.
  if (trimmed.size() >= 4 && trimmed[1] == '[' &&
      trimmed[trimmed.size() - 2] == ']') {
    return false;
  }
  if (FindEqualsOutsideQuotes(trimmed) != std::string_view::npos) {
    return false;
  }
  std::string_view inner = trimmed.substr(1, trimmed.size() - 2);
  std::vector<std::string> segments;
  if (!SplitDottedPath(inner, &segments) || segments.empty()) {
    return false;
  }
  std::string joined;
  for (size_t i = 0; i < segments.size(); ++i) {
    if (i > 0) {
      joined.push_back('.');
    }
    joined += segments[i];
  }
  *out_section = std::move(joined);
  return true;
}

bool ParseAddress(std::string_view value, uint32_t* out) {
  std::string trimmed = Trim(value);
  if (trimmed.empty()) {
    return false;
  }
  int base = 0;
  if (trimmed.front() == '$') {
    // `$` always means hex; base 0 would read "$7EF300" as decimal 7.
    trimmed.erase(0, 1);
    base = 16;
  }
  char* end_ptr = nullptr;
  unsigned long parsed = std::strtoul(trimmed.c_str(), &end_ptr, base);
  if (end_ptr == trimmed.c_str() || *end_ptr != '\0') {
    return false;
  }
  *out = static_cast<uint32_t>(parsed);
  return true;
}

MemoryRange ParseMemoryRange(std::string_view value) {
  std::string s = ParseStringValue(value);
  MemoryRange range{0, 0, ""};
  auto dash = s.find('-');
  if (dash == std::string::npos) return range;
  auto colon = s.find(':', dash);

  std::string start_str = s.substr(0, dash);
  std::string end_str = s.substr(
      dash + 1, colon != std::string::npos ? colon - dash - 1 : std::string::npos);

  uint32_t start = 0;
  uint32_t end = 0;
  if (!ParseAddress(start_str, &start) || !ParseAddress(end_str, &end) ||
      end < start) {
    return range;
  }
  range.start = start;
  range.end = (end == UINT32_MAX) ? end : end + 1;
  if (colon != std::string::npos) {
    range.reason = Trim(s.substr(colon + 1));
  }
  return range;
}

// Like ParseMemoryRange, but a single address ("$0FA5") is a 1-byte range.
MemoryRange ParseAddressOrRange(std::string_view value) {
  std::string s = ParseStringValue(value);
  auto colon = s.find(':');
  std::string head = Trim(s.substr(0, colon));
  if (head.find('-') != std::string::npos) {
    return ParseMemoryRange(value);
  }
  MemoryRange range{0, 0, ""};
  uint32_t start = 0;
  if (!ParseAddress(head, &start)) {
    return range;
  }
  range.start = start;
  range.end = start + 1;
  if (colon != std::string::npos) {
    range.reason = Trim(s.substr(colon + 1));
  }
  return range;
}

void AppendMemoryRanges(std::vector<MemoryRange>* target,
                        std::string_view value) {
  for (const auto& item : ParseStringArray(value)) {
    MemoryRange range = ParseMemoryRange(item);
    if (range.end > range.start) {
      target->push_back(std::move(range));
    }
  }
}

void AppendAddressOrRanges(std::vector<MemoryRange>* target,
                           std::string_view value) {
  for (const auto& item : ParseStringArray(value)) {
    MemoryRange range = ParseAddressOrRange(item);
    if (range.end > range.start) {
      target->push_back(std::move(range));
    }
  }
}

bool ApplyProjectKey(Config* config, const std::string& key,
                     std::string_view value) {
  if (key == "preset") {
    config->preset = ParseStringValue(value);
  } else if (key == "include_paths") {
    config->include_paths = ParseStringArray(value);
  } else if (key == "defines") {
    config->defines = ParseStringArray(value);
  } else if (key == "emit" || key == "emits") {
    config->emits = ParseStringArray(value);
  } else if (key == "main" || key == "main_file" || key == "main_files" ||
             key == "entry" || key == "entry_files") {
    config->main_files = ParseStringArray(value);
  } else if (key == "std_includes") {
    config->std_includes_path = ParseStringValue(value);
  } else if (key == "std_defines") {
    config->std_defines_path = ParseStringValue(value);
  } else if (key == "mapper") {
    config->mapper = ParseStringValue(value);
  } else if (key == "rom" || key == "rom_path") {
    config->rom_path = ParseStringValue(value);
  } else if (key == "rom_size") {
    config->rom_size = ParseInt(value);
  } else if (key == "symbols") {
    config->symbols_format = ParseStringValue(value);
  } else if (key == "symbols_path") {
    config->symbols_path = ParseStringValue(value);
  } else {
    return false;
  }
  return true;
}

bool ApplyLintKey(Config* config, const std::string& raw_key,
                  std::string_view value, bool allow_shorthand) {
  std::string key = raw_key;
  if (allow_shorthand) {
    if (key == "strict") {
      key = "lint_strict";
    } else if (key == "m_width" || key == "default_m_width") {
      key = "lint_m_width";
    } else if (key == "x_width" || key == "default_x_width") {
      key = "lint_x_width";
    } else if (key == "unused_symbols" || key == "branch_outside_bank" ||
               key == "unknown_width" || key == "org_collision" ||
               key == "unauthorized_hook" || key == "stack_balance" ||
               key == "hook_return" || key == "unindexed_slot_table" ||
               key == "forced_width_truncation" || key == "spawn_unchecked" ||
               key == "poof_guard_missing" || key == "cross_file_pushpc" ||
               key == "bank_full_percent") {
      key = "warn_" + key;
    } else if (key == "prohibited_ranges") {
      key = "prohibited_memory_ranges";
    }
  }

  if (key == "lint_strict") {
    config->lint_strict = ParseBool(value);
  } else if (key == "lint_m_width") {
    config->lint_m_width_bytes = ParseWidthBytes(value);
  } else if (key == "lint_x_width") {
    config->lint_x_width_bytes = ParseWidthBytes(value);
  } else if (key == "warn_unused_symbols") {
    config->warn_unused_symbols = ParseBool(value);
  } else if (key == "warn_branch_outside_bank") {
    config->warn_branch_outside_bank = ParseBool(value);
  } else if (key == "warn_unknown_width") {
    config->warn_unknown_width = ParseBool(value);
  } else if (key == "warn_org_collision") {
    config->warn_org_collision = ParseBool(value);
  } else if (key == "warn_unauthorized_hook") {
    config->warn_unauthorized_hook = ParseBool(value);
  } else if (key == "warn_stack_balance") {
    config->warn_stack_balance = ParseBool(value);
  } else if (key == "warn_hook_return") {
    config->warn_hook_return = ParseBool(value);
  } else if (key == "warn_unindexed_slot_table") {
    config->warn_unindexed_slot_table = ParseBool(value);
  } else if (key == "warn_forced_width_truncation") {
    config->warn_forced_width_truncation = ParseBool(value);
  } else if (key == "warn_spawn_unchecked") {
    config->warn_spawn_unchecked = ParseBool(value);
  } else if (key == "warn_poof_guard_missing") {
    config->warn_poof_guard_missing = ParseBool(value);
  } else if (key == "warn_cross_file_pushpc") {
    config->warn_cross_file_pushpc = ParseBool(value);
  } else if (key == "warn_bank_full_percent") {
    config->warn_bank_full_percent = ParseInt(value);
  } else if (key == "prohibited_memory_ranges") {
    AppendMemoryRanges(&config->prohibited_memory_ranges, value);
  } else if (key == "slot_table_ranges") {
    AppendAddressOrRanges(&config->slot_table_ranges, value);
  } else if (key == "slot_table_exempt") {
    AppendAddressOrRanges(&config->slot_table_exempt, value);
  } else if (key == "spawn_routines") {
    config->spawn_routines = ParseStringArray(value);
  } else {
    return false;
  }
  return true;
}

bool ApplyMemoryKey(Config* config, const std::string& key,
                    std::string_view value) {
  if (key == "mapper") {
    config->mapper = ParseStringValue(value);
  } else if (key == "rom" || key == "rom_path") {
    config->rom_path = ParseStringValue(value);
  } else if (key == "rom_size") {
    config->rom_size = ParseInt(value);
  } else if (key == "prohibited_memory_ranges" || key == "prohibited_ranges") {
    AppendMemoryRanges(&config->prohibited_memory_ranges, value);
  } else if (key == "slot_table_ranges") {
    AppendAddressOrRanges(&config->slot_table_ranges, value);
  } else if (key == "slot_table_exempt") {
    AppendAddressOrRanges(&config->slot_table_exempt, value);
  } else if (key == "warn_bank_full_percent" || key == "bank_full_percent") {
    config->warn_bank_full_percent = ParseInt(value);
  } else {
    return false;
  }
  return true;
}

bool ApplyLspKey(Config* config, const std::string& key, std::string_view value,
                 bool allow_shorthand) {
  if (key == "lsp_log_enabled" || (allow_shorthand && key == "log_enabled")) {
    config->lsp_log_enabled = ParseBool(value);
  } else if (key == "lsp_log_path" || (allow_shorthand && key == "log_path")) {
    config->lsp_log_path = ParseStringValue(value);
  } else {
    return false;
  }
  return true;
}

bool ApplyEmitTableKey(Config* config, const std::string& key,
                       std::string_view value) {
  std::string kind;
  if (key == "diagnostics") {
    kind = "diagnostics";
  } else if (key == "sourcemap" || key == "source_map") {
    kind = "sourcemap";
  } else if (key == "symbols") {
    kind = "symbols";
  } else if (key == "symbols_wla") {
    kind = "symbols-wla";
  } else if (key == "symbols_mlb") {
    kind = "symbols-mlb";
  } else if (key == "lint") {
    kind = "lint";
  } else if (key == "hooks") {
    kind = "hooks";
  } else if (key == "annotations") {
    kind = "annotations";
  } else {
    return false;
  }
  std::string path = ParseStringValue(value);
  if (!path.empty()) {
    config->emits.push_back(kind + ":" + path);
  }
  return true;
}

bool IsProhibitedRangeMapSection(const std::string& section) {
  return section == "prohibited_memory_ranges" ||
         section == "lint.prohibited_memory_ranges" ||
         section == "project.lint.prohibited_memory_ranges" ||
         section == "memory.prohibited_memory_ranges" ||
         section == "memory.prohibited_ranges" ||
         section == "project.memory.prohibited_memory_ranges" ||
         section == "project.memory.prohibited_ranges";
}

void ApplyConfigEntry(Config* config, const std::string& section,
                      const std::string& key, std::string_view value,
                      int line) {
  if (!config) {
    return;
  }

  bool matched = false;
  if (section.empty()) {
    matched = ApplyProjectKey(config, key, value) ||
              ApplyLintKey(config, key, value, /*allow_shorthand=*/false) ||
              ApplyLspKey(config, key, value, /*allow_shorthand=*/false);
  } else if (section == "project") {
    matched = ApplyProjectKey(config, key, value);
  } else if (section == "defines" || section == "project.defines") {
    if (!key.empty()) {
      std::string parsed = ParseStringValue(value);
      config->defines.push_back(parsed.empty() ? key : (key + "=" + parsed));
      matched = true;
    }
  } else if (section == "project.include_paths") {
    if (key == "paths") {
      config->include_paths = ParseStringArray(value);
      matched = true;
    }
  } else if (section == "emit" || section == "project.emit") {
    matched = ApplyEmitTableKey(config, key, value);
  } else if (section == "lint" || section == "project.lint") {
    matched = ApplyLintKey(config, key, value, /*allow_shorthand=*/true);
  } else if (section == "memory" || section == "project.memory") {
    matched = ApplyMemoryKey(config, key, value);
  } else if (section == "lsp" || section == "project.lsp") {
    matched = ApplyLspKey(config, key, value, /*allow_shorthand=*/true);
  } else if (IsProhibitedRangeMapSection(section)) {
    MemoryRange range = ParseMemoryRange(key);
    if (range.end > range.start) {
      std::string reason = ParseStringValue(value);
      if (!reason.empty()) {
        range.reason = std::move(reason);
      }
      config->prohibited_memory_ranges.push_back(std::move(range));
      matched = true;
    }
  }

  if (!matched) {
    config->unknown_keys.push_back(UnknownConfigKey{section, key, line});
  }
}

void ResolveKeyPath(const std::string& current_section,
                    const std::string& raw_key, std::string* effective_section,
                    std::string* leaf_key) {
  std::string trimmed = Trim(raw_key);
  bool is_quoted =
      trimmed.size() >= 2 &&
      ((trimmed.front() == '"' && trimmed.back() == '"') ||
       (trimmed.front() == '\'' && trimmed.back() == '\''));
  if (is_quoted) {
    *effective_section = current_section;
    *leaf_key = ParseStringValue(trimmed);
    return;
  }

  std::vector<std::string> parts;
  if (SplitDottedPath(trimmed, &parts) && parts.size() > 1) {
    std::string sec = current_section;
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
      if (!sec.empty()) {
        sec.push_back('.');
      }
      sec += parts[i];
    }
    *effective_section = std::move(sec);
    *leaf_key = std::move(parts.back());
    return;
  }

  *effective_section = current_section;
  *leaf_key = ParseStringValue(trimmed);
}

}  // namespace

Config LoadConfigFile(const std::string& path, std::string* error) {
  Config config;
  std::ifstream file(path);
  if (!file.is_open()) {
    if (error) {
      *error = "Unable to open config: " + path;
    }
    return config;
  }

  std::string line;
  int line_number = 0;
  std::string current_section;
  std::string pending_section;
  std::string pending_key;
  std::string pending_value;
  int pending_line = 0;
  int pending_brackets = 0;

  while (std::getline(file, line)) {
    ++line_number;
    std::string stripped = StripComments(line);
    std::string trimmed = Trim(stripped);
    if (trimmed.empty()) {
      continue;
    }

    if (!pending_key.empty()) {
      if (!pending_value.empty()) {
        pending_value += " ";
      }
      pending_value += trimmed;
      pending_brackets += ArrayBracketDelta(trimmed);
      if (pending_brackets <= 0) {
        ApplyConfigEntry(&config, pending_section, pending_key, pending_value,
                         pending_line);
        pending_section.clear();
        pending_key.clear();
        pending_value.clear();
        pending_line = 0;
        pending_brackets = 0;
      }
      continue;
    }

    std::string header_section;
    if (ParseTableHeader(trimmed, &header_section)) {
      current_section = std::move(header_section);
      continue;
    }

    size_t equals = FindEqualsOutsideQuotes(trimmed);
    if (equals == std::string_view::npos) {
      continue;
    }

    std::string raw_key = Trim(trimmed.substr(0, equals));
    std::string value = Trim(trimmed.substr(equals + 1));
    std::string effective_section;
    std::string leaf_key;
    ResolveKeyPath(current_section, raw_key, &effective_section, &leaf_key);

    if (ContainsArrayStart(value)) {
      int delta = ArrayBracketDelta(value);
      if (delta > 0) {
        pending_section = std::move(effective_section);
        pending_key = std::move(leaf_key);
        pending_value = std::move(value);
        pending_line = line_number;
        pending_brackets = delta;
        continue;
      }
    }

    ApplyConfigEntry(&config, effective_section, leaf_key, value, line_number);
  }

  if (!pending_key.empty()) {
    ApplyConfigEntry(&config, pending_section, pending_key, pending_value,
                     pending_line);
  }

  return config;
}

Config LoadConfigIfExists(const std::string& path) {
  std::ifstream file(path);
  if (!file.good()) {
    return Config{};
  }
  file.close();
  return LoadConfigFile(path, nullptr);
}

}  // namespace z3dk
