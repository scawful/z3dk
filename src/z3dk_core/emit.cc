#include "z3dk_core/emit.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <sstream>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "interface-lib.h"

namespace z3dk {
namespace {

struct HookDirective {
  bool present = false;
  std::string name;
  std::string kind;
  std::string target;
  std::string note;
  std::string module;
  std::string abi_class;
  std::optional<int> expected_m;
  std::optional<int> expected_x;
  std::optional<int> expected_exit_m;
  std::optional<int> expected_exit_x;
  std::optional<int> protected_size;
  std::optional<bool> skip_abi;
};

std::string EscapeJson(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    switch (c) {
      case '\\':
        out += "\\\\";
        break;
      case '"':
        out += "\\\"";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

std::string Trim(std::string_view text) {
  size_t start = 0;
  while (start < text.size() && std::isspace(static_cast<unsigned char>(text[start]))) {
    ++start;
  }
  size_t end = text.size();
  while (end > start &&
         std::isspace(static_cast<unsigned char>(text[end - 1]))) {
    --end;
  }
  return std::string(text.substr(start, end - start));
}

std::optional<int> ParseInt(std::string_view text) {
  std::string token = Trim(text);
  if (token.empty()) {
    return std::nullopt;
  }
  if (token.front() == '"' || token.front() == '\'') {
    if (token.size() >= 2) {
      token = token.substr(1, token.size() - 2);
    }
  }
  if (!token.empty() && token.front() == '$') {
    token = "0x" + token.substr(1);
  }
  try {
    return std::stoi(token, nullptr, 0);
  } catch (...) {
    return std::nullopt;
  }
}

std::optional<bool> ParseBool(std::string_view text) {
  std::string token = Trim(text);
  if (token.empty()) {
    return std::nullopt;
  }
  for (auto& c : token) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (token == "1" || token == "true" || token == "yes" || token == "y") {
    return true;
  }
  if (token == "0" || token == "false" || token == "no" || token == "n") {
    return false;
  }
  return std::nullopt;
}

HookDirective ParseHookDirective(std::string_view line) {
  HookDirective directive;
  auto semicolon = line.find(';');
  if (semicolon == std::string_view::npos) {
    return directive;
  }
  std::string_view comment = line.substr(semicolon + 1);
  auto hook_pos = comment.find("@hook");
  if (hook_pos == std::string_view::npos) {
    return directive;
  }
  directive.present = true;
  std::string_view tail = comment.substr(hook_pos + 5);

  size_t i = 0;
  while (i < tail.size()) {
    while (i < tail.size() &&
           std::isspace(static_cast<unsigned char>(tail[i]))) {
      ++i;
    }
    if (i >= tail.size()) {
      break;
    }
    size_t key_start = i;
    while (i < tail.size() && tail[i] != '=' &&
           !std::isspace(static_cast<unsigned char>(tail[i]))) {
      ++i;
    }
    if (i >= tail.size() || tail[i] != '=') {
      while (i < tail.size() &&
             !std::isspace(static_cast<unsigned char>(tail[i]))) {
        ++i;
      }
      continue;
    }
    std::string key = std::string(tail.substr(key_start, i - key_start));
    ++i;
    while (i < tail.size() &&
           std::isspace(static_cast<unsigned char>(tail[i]))) {
      ++i;
    }
    if (i >= tail.size()) {
      break;
    }
    char quote = 0;
    if (tail[i] == '"' || tail[i] == '\'') {
      quote = tail[i];
      ++i;
    }
    size_t value_start = i;
    if (quote) {
      while (i < tail.size() && tail[i] != quote) {
        ++i;
      }
    } else {
      while (i < tail.size() &&
             !std::isspace(static_cast<unsigned char>(tail[i]))) {
        ++i;
      }
    }
    std::string value = std::string(tail.substr(value_start, i - value_start));
    if (quote && i < tail.size()) {
      ++i;
    }

    for (auto& c : key) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (key == "name") {
      directive.name = value;
    } else if (key == "kind") {
      directive.kind = value;
    } else if (key == "target") {
      directive.target = value;
    } else if (key == "note") {
      directive.note = value;
    } else if (key == "module") {
      directive.module = value;
    } else if (key == "abi" || key == "abi_class") {
      directive.abi_class = value;
    } else if (key == "expected_m") {
      directive.expected_m = ParseInt(value);
    } else if (key == "expected_x") {
      directive.expected_x = ParseInt(value);
    } else if (key == "expected_exit_m") {
      directive.expected_exit_m = ParseInt(value);
    } else if (key == "expected_exit_x") {
      directive.expected_exit_x = ParseInt(value);
    } else if (key == "protected_size") {
      directive.protected_size = ParseInt(value);
    } else if (key == "skip_abi") {
      directive.skip_abi = ParseBool(value);
    }
  }
  return directive;
}

std::optional<uint32_t> ParseOrgAddress(std::string_view line) {
  std::string text = Trim(line);
  if (text.rfind("org", 0) != 0) {
    return std::nullopt;
  }
  size_t pos = text.find('$');
  if (pos == std::string::npos) {
    return std::nullopt;
  }
  size_t end = pos + 1;
  while (end < text.size() && std::isxdigit(static_cast<unsigned char>(text[end]))) {
    ++end;
  }
  if (end == pos + 1) {
    return std::nullopt;
  }
  auto value = ParseInt(text.substr(pos, end - pos));
  if (!value.has_value()) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(*value);
}

HookDirective FindHookDirectiveForAddress(const std::vector<std::string>& lines,
                                          int line_index,
                                          uint32_t address) {
  if (line_index < 0 || static_cast<size_t>(line_index) >= lines.size()) {
    return {};
  }
  HookDirective directive = ParseHookDirective(lines[line_index]);
  if (directive.present) {
    return directive;
  }

  const int max_scan = 40;
  int start = line_index;
  int end = std::max(0, line_index - max_scan);
  for (int i = start; i >= end; --i) {
    const std::string& line = lines[i];
    auto org_addr = ParseOrgAddress(line);
    if (org_addr.has_value()) {
      uint32_t org_value = *org_addr;
      bool matches = (org_value == address) || ((org_value ^ 0x800000) == address);
      if (matches) {
        return ParseHookDirective(line);
      }
      break;
    }
  }
  return {};
}

void AppendDiagnosticJson(const Diagnostic& diag, std::ostringstream* out) {
  const std::string rule_id = DiagnosticRuleId(diag);
  *out << "{\"rule_id\":\"" << EscapeJson(rule_id) << "\"";
  *out << ",\"message\":\"" << EscapeJson(diag.message) << "\"";
  if (!diag.filename.empty()) {
    *out << ",\"file\":\"" << EscapeJson(diag.filename) << "\"";
  }
  if (diag.line > 0) {
    *out << ",\"line\":" << diag.line;
  }
  if (diag.column > 0) {
    *out << ",\"column\":" << diag.column;
  }
  if (!diag.raw.empty()) {
    *out << ",\"raw\":\"" << EscapeJson(diag.raw) << "\"";
  }
  *out << "}";
}

}  // namespace

std::string DiagnosticRuleId(const Diagnostic& diag) {
  const std::string& msg = diag.message;
  // 1. Explicit bracketed rule prefix (e.g. "[unindexed-slot-table] ...").
  if (msg.size() >= 3 && msg[0] == '[') {
    size_t close = msg.find(']');
    if (close != std::string::npos && close > 1) {
      bool valid = true;
      std::string id;
      id.reserve(close - 1);
      for (size_t i = 1; i < close; ++i) {
        unsigned char c = static_cast<unsigned char>(msg[i]);
        if (std::isalnum(c) || c == '-' || c == '_') {
          id.push_back(c == '_' ? '-'
                                : static_cast<char>(std::tolower(c)));
        } else {
          valid = false;
          break;
        }
      }
      if (valid && !id.empty()) {
        return id;
      }
    }
  }

  // 2. Stable IDs for z3dk lint rules emitted without a bracket prefix.
  if (msg.rfind("Unauthorized hook at ", 0) == 0) {
    return "unauthorized-hook";
  }
  if (msg.rfind("Bank $", 0) == 0 && msg.find(" full (") != std::string::npos) {
    return "bank-capacity";
  }
  if (msg.rfind("ORG collision:", 0) == 0) {
    return "org-collision";
  }
  if (msg.rfind("Write to prohibited memory range", 0) == 0) {
    return "prohibited-memory-write";
  }
  if (msg.find("exceeding protected_size=") != std::string::npos) {
    return "hook-protected-size";
  }
  if (msg.rfind("Immediate size depends on ", 0) == 0) {
    return "unknown-register-width";
  }
  if (msg.rfind("Immediate width mismatch ", 0) == 0) {
    return "immediate-width-mismatch";
  }
  if (msg.rfind("Branch target leaves current bank", 0) == 0) {
    return "branch-outside-bank";
  }
  if (msg.rfind("Stack underflow:", 0) == 0) {
    return "stack-underflow";
  }
  if (msg.rfind("Stack width mismatch ", 0) == 0) {
    return "stack-width-mismatch";
  }
  if (msg.rfind("Hook at ", 0) == 0 &&
      msg.find("returns with RTS instead of RTL") != std::string::npos) {
    return "hook-return-mismatch";
  }
  if (msg.rfind("PHB/PLB imbalance ", 0) == 0) {
    return "phb-plb-imbalance";
  }
  if (msg.rfind("Stack imbalance ", 0) == 0) {
    return "stack-imbalance";
  }
  if (msg.rfind("Hook '", 0) == 0 &&
      msg.find(" exited at ") != std::string::npos) {
    return "hook-exit-width";
  }
  if (msg.rfind("Call/return mismatch ", 0) == 0) {
    return "call-return-mismatch";
  }
  if (msg.rfind("Unused label: ", 0) == 0) {
    return "unused-symbol";
  }
  if (msg == "ROM size returned out of range") {
    return "rom-size-out-of-range";
  }

  // 3. Asar error/warning code from raw or message text, e.g. "(E5001):" or
  //    "(Eunknown_command):".
  static const std::regex kAsarCode(R"(\(([EW][A-Za-z0-9_]+)\)\s*:)");
  std::smatch match;
  const std::string& source_text = !diag.raw.empty() ? diag.raw : msg;
  if (std::regex_search(source_text, match, kAsarCode) && match.size() >= 2) {
    std::string code = match[1].str();
    for (auto& ch : code) {
      unsigned char uc = static_cast<unsigned char>(ch);
      ch = (uc == '_') ? '-' : static_cast<char>(std::tolower(uc));
    }
    return "asar-" + code;
  }

  return diag.severity == DiagnosticSeverity::kError ? "asar-error"
                                                     : "asar-warning";
}

std::string DiagnosticsToJson(const AssembleResult& result) {
  std::ostringstream out;
  out << "{\"version\":1,\"success\":" << (result.success ? "true" : "false");

  out << ",\"errors\":[";
  bool first = true;
  for (const auto& diag : result.diagnostics) {
    if (diag.severity != DiagnosticSeverity::kError) {
      continue;
    }
    if (!first) {
      out << ',';
    }
    AppendDiagnosticJson(diag, &out);
    first = false;
  }
  out << "]";

  out << ",\"warnings\":[";
  first = true;
  for (const auto& diag : result.diagnostics) {
    if (diag.severity != DiagnosticSeverity::kWarning) {
      continue;
    }
    if (!first) {
      out << ',';
    }
    AppendDiagnosticJson(diag, &out);
    first = false;
  }
  out << "]";

  out << "}";
  return out.str();
}

std::string DiagnosticsListToJson(const std::vector<Diagnostic>& diagnostics,
                                  bool success) {
  std::ostringstream out;
  out << "{\"version\":1,\"success\":" << (success ? "true" : "false");

  out << ",\"errors\":[";
  bool first = true;
  for (const auto& diag : diagnostics) {
    if (diag.severity != DiagnosticSeverity::kError) {
      continue;
    }
    if (!first) {
      out << ',';
    }
    AppendDiagnosticJson(diag, &out);
    first = false;
  }
  out << "]";

  out << ",\"warnings\":[";
  first = true;
  for (const auto& diag : diagnostics) {
    if (diag.severity != DiagnosticSeverity::kWarning) {
      continue;
    }
    if (!first) {
      out << ',';
    }
    AppendDiagnosticJson(diag, &out);
    first = false;
  }
  out << "]";

  out << "}";
  return out.str();
}

std::string AnnotationsToJson(const AssembleResult& result) {
  std::unordered_map<std::string, uint32_t> label_index;
  label_index.reserve(result.labels.size());
  for (const auto& label : result.labels) {
    if (label.name.empty()) {
      continue;
    }
    if (label_index.find(label.name) == label_index.end()) {
      label_index[label.name] = label.address;
    }
  }

  std::unordered_map<int, std::vector<std::string>> file_lines;
  for (const auto& file : result.source_map.files) {
    std::ifstream in(file.path);
    if (!in.is_open()) {
      continue;
    }
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
      lines.push_back(line);
    }
    file_lines[file.id] = std::move(lines);
  }

  const std::regex define_re(R"(^\s*([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(\$[0-9A-Fa-f]{4,6}))");
  const std::regex label_re(R"(^\s*([A-Za-z_][A-Za-z0-9_.]*)\s*:)");
  const std::regex fmt_re(R"(fmt=([a-zA-Z]+))");

  std::ostringstream out;
  out << "{\"version\":1,\"annotations\":[";
  bool first = true;

  for (const auto& file : result.source_map.files) {
    auto it = file_lines.find(file.id);
    if (it == file_lines.end()) {
      continue;
    }
    const auto& lines = it->second;
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string& line = lines[i];
      auto semicolon = line.find(';');
      if (semicolon == std::string::npos) {
        continue;
      }
      std::string comment = Trim(line.substr(semicolon + 1));
      if (comment.empty()) {
        continue;
      }

      bool has_watch = comment.find("@watch") != std::string::npos;
      bool has_assert = comment.find("@assert") != std::string::npos;
      bool has_abi = comment.find("@abi") != std::string::npos ||
                     comment.find("@no_return") != std::string::npos;

      auto emit_entry = [&](std::string_view type,
                            const std::string& label,
                            std::optional<uint32_t> addr,
                            const std::string& format,
                            const std::string& note,
                            const std::string& expr) {
        if (!first) {
          out << ',';
        }
        first = false;
        out << "{\"type\":\"" << EscapeJson(type) << "\"";
        if (!label.empty()) {
          out << ",\"label\":\"" << EscapeJson(label) << "\"";
        }
        if (addr.has_value()) {
          out << ",\"address\":\"0x";
          out << std::hex << std::uppercase;
          out.width(6);
          out.fill('0');
          out << *addr;
          out << std::dec << "\"";
        } else if (type == "watch") {
          out << ",\"address\":null";
        }
        if (!format.empty()) {
          out << ",\"format\":\"" << EscapeJson(format) << "\"";
        }
        out << ",\"source\":\"" << EscapeJson(file.path) << ":" << (i + 1) << "\"";
        if (!note.empty()) {
          out << ",\"note\":\"" << EscapeJson(note) << "\"";
        }
        if (!expr.empty()) {
          out << ",\"expr\":\"" << EscapeJson(expr) << "\"";
        }
        out << "}";
      };

      if (has_watch) {
        std::string label;
        std::optional<uint32_t> addr;
        std::smatch match;
        if (std::regex_search(line, match, define_re) && match.size() >= 3) {
          label = match[1].str();
          auto parsed = ParseInt(match[2].str());
          if (parsed.has_value()) {
            addr = static_cast<uint32_t>(*parsed);
          }
        } else if (std::regex_search(line, match, label_re) && match.size() >= 2) {
          label = match[1].str();
          auto label_it = label_index.find(label);
          if (label_it != label_index.end()) {
            addr = label_it->second;
          }
        }

        std::string format;
        if (std::regex_search(comment, match, fmt_re) && match.size() >= 2) {
          format = match[1].str();
        }
        emit_entry("watch", label, addr, format, comment, "");
      }

      if (has_assert) {
        auto pos = comment.find("@assert");
        std::string expr;
        if (pos != std::string::npos) {
          expr = Trim(comment.substr(pos + 7));
        }
        emit_entry("assert", "", std::nullopt, "", "", expr);
      }

      if (has_abi) {
        emit_entry("abi", "", std::nullopt, "", comment, "");
      }
    }
  }

  out << "]}";
  return out.str();
}

namespace {

// LoROM/FastROM mirrors: $80-$FF banks mirror $00-$7F. Written blocks carry
// the mirrored address; the source map carries the address as written.
uint32_t RomKey(uint32_t address) { return address & 0x7FFFFF; }

std::string StripComment(std::string_view line) {
  auto pos = line.find(';');
  return Trim(pos == std::string_view::npos ? line : line.substr(0, pos));
}

bool IsLabelOnly(const std::string& text) {
  // "Label:", ".sublabel", or "+"/"-" anonymous labels.
  static const std::regex kLabelOnly(
      R"(^(#?[A-Za-z0-9_.+\-]+:|\.[A-Za-z0-9_.]+|[+\-]+)\s*$)");
  return std::regex_match(text, kLabelOnly);
}

// Lines that can sit between an org and its first write.
bool IsFillerLine(const std::string& text) {
  if (text.empty() || text == "{" || text == "}") {
    return true;
  }
  if (IsLabelOnly(text)) {
    return true;
  }
  std::string lower = text;
  for (auto& c : lower) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  static const char* kPrefixes[] = {"pushpc", "namespace", "if ", "if(",
                                    "elseif", "else", "endif", "!",
                                    "assert", "warnpc", "print"};
  for (const char* prefix : kPrefixes) {
    if (lower.rfind(prefix, 0) == 0) {
      return true;
    }
  }
  return false;
}

bool IsOrgLine(const std::string& text) {
  return text.size() > 3 && (text[0] == 'o' || text[0] == 'O') &&
         (text[1] == 'r' || text[1] == 'R') && (text[2] == 'g' || text[2] == 'G') &&
         std::isspace(static_cast<unsigned char>(text[3]));
}

bool HasOrgStatement(std::string_view code) {
  bool in_single = false;
  bool in_double = false;
  size_t start = 0;
  for (size_t i = 0; i <= code.size(); ++i) {
    char c = i < code.size() ? code[i] : ':';
    if (i < code.size()) {
      if (c == '\'' && !in_double) {
        in_single = !in_single;
        continue;
      }
      if (c == '"' && !in_single) {
        in_double = !in_double;
        continue;
      }
      if (in_single || in_double) {
        continue;
      }
    }
    if (c == ':') {
      std::string segment = Trim(code.substr(start, i - start));
      if (IsOrgLine(segment)) {
        return true;
      }
      start = i + 1;
    }
  }
  return false;
}

// Parses "org <expr>" where expr is numbers joined by + or -
// (e.g. "org $0DB266+$22"). Returns nullopt for defines or labels.
std::optional<uint32_t> OrgValue(const std::string& text) {
  if (!IsOrgLine(text)) {
    return std::nullopt;
  }
  std::string expr = text.substr(4);
  auto colon = expr.find(':');
  if (colon != std::string::npos) {
    expr = expr.substr(0, colon);
  }
  int64_t total = 0;
  int sign = 1;
  size_t i = 0;
  bool any = false;
  while (i < expr.size()) {
    char c = expr[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      ++i;
      continue;
    }
    if (c == '+' || c == '-') {
      sign = c == '+' ? 1 : -1;
      ++i;
      continue;
    }
    size_t j = i;
    while (j < expr.size() && (std::isalnum(static_cast<unsigned char>(expr[j])) ||
                               expr[j] == '$')) {
      ++j;
    }
    auto value = ParseInt(expr.substr(i, j - i));
    if (j == i || !value.has_value()) {
      return std::nullopt;
    }
    total += sign * static_cast<int64_t>(*value);
    sign = 1;
    any = true;
    i = j;
  }
  if (!any || total < 0) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(total);
}

// Returns the 0-based line index of the org that starts the write at
// `line_index`, when that write is the first statement after the org.
std::optional<int> FindOwningOrg(const std::vector<std::string>& lines,
                                 int line_index, uint32_t address) {
  if (line_index < 0 || static_cast<size_t>(line_index) >= lines.size()) {
    return std::nullopt;
  }
  auto own = OrgValue(StripComment(lines[line_index]));
  if (own.has_value()) {
    if (RomKey(*own) == RomKey(address)) {
      return line_index;
    }
    return std::nullopt;
  }
  for (int i = line_index - 1; i >= 0 && i >= line_index - 40; --i) {
    std::string text = StripComment(lines[i]);
    if (IsFillerLine(text)) {
      continue;
    }
    auto org = OrgValue(text);
    if (org.has_value() && RomKey(*org) == RomKey(address)) {
      return i;
    }
    return std::nullopt;
  }
  return std::nullopt;
}

// First statement on a source line: drops comments, "org $X :" prefixes, and
// leading labels. Returns {mnemonic (lowercase, no .b/.w/.l), operand}.
std::pair<std::string, std::string> FirstStatement(std::string_view line) {
  std::string text = StripComment(line);
  if (IsOrgLine(text)) {
    auto colon = text.find(':');
    if (colon == std::string::npos) {
      return {};
    }
    text = Trim(text.substr(colon + 1));
  }
  // "Label:" or asar "#_0CF260:" address-style labels.
  static const std::regex kLeadingLabel(R"(^#?[A-Za-z0-9_.+\-]+:\s*)");
  std::smatch match;
  while (std::regex_search(text, match, kLeadingLabel)) {
    text = match.suffix().str();
  }
  std::istringstream stream(text);
  std::string op;
  std::string operand;
  stream >> op >> operand;
  for (auto& c : op) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  auto dot = op.find('.');
  if (dot != std::string::npos) {
    op = op.substr(0, dot);
  }
  return {op, operand};
}

bool IsDataMnemonic(const std::string& op) {
  static const char* kData[] = {"db", "dw", "dl", "dd", "incbin",
                                "fill", "fillbyte", "pad", "skip"};
  for (const char* d : kData) {
    if (op == d) {
      return true;
    }
  }
  return false;
}

bool IsDataLabel(const std::string& label) {
  if (label.empty() || label[0] == '$') {
    return false;
  }
  static const std::regex kDataPrefix(
      R"(^(Pool_|RoomData|RoomDataTiles|RoomDataObjects|OverworldMap|DungeonMap|)"
      R"(Map16|Map32|Tile16|Tile32|Gfx|GFX|Pal|Palette|BG|OAM|Msg|Text|Font|)"
      R"(Sfx|Sound|Table|Tables|Data|Buffer|Lookup|LUT|Offset|Offsets|Index|)"
      R"(Indices|Pointer|Pointers|Ptrs|Ptr|List|Lists|Array|Arrays|Tiles|Tilemap|)"
      R"(TileMap|Map|Maps))");
  if (std::regex_search(label, kDataPrefix,
                        std::regex_constants::match_continuous)) {
    return true;
  }
  std::string lower = label;
  for (auto& c : lower) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  static const std::regex kOraclePos(R"(pos\d_)");
  if (lower.rfind("oracle_pos", 0) == 0 && std::regex_search(lower, kOraclePos)) {
    return true;
  }
  static const char* kSuffixes[] = {"_data", "_table", "_tables", "_tiles",
                                    "_tilemap", "_map", "_maps", "_gfx", "_pal",
                                    "_palettes", "_pointers", "_ptrs", "_ptr",
                                    "_lut"};
  for (const char* s : kSuffixes) {
    std::string suffix(s);
    if (lower.size() >= suffix.size() &&
        lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0) {
      return true;
    }
  }
  return false;
}

struct AbiNotes {
  std::string abi_class;
  bool no_return = false;
  std::optional<int> expected_m;
  std::optional<int> expected_x;
};

// Reads @hook, @abi, and @no_return comments from the org line through the
// next 19 lines, stopping at the next org.
void ScanOrgAnnotations(const std::vector<std::string>& lines, int org_index,
                        HookDirective* directive, AbiNotes* notes) {
  static const std::regex kAbi(R"(@abi\s+([A-Za-z0-9_]+))", std::regex::icase);
  static const std::regex kMx(R"(^m(8|16)x(8|16)$)", std::regex::icase);
  static const std::regex kNoReturn(R"(@no_return\b)", std::regex::icase);
  int end = std::min<int>(org_index + 20, static_cast<int>(lines.size()));
  for (int j = org_index; j < end; ++j) {
    const std::string& line = lines[j];
    if (j != org_index && IsOrgLine(StripComment(line))) {
      break;
    }
    if (line.find(';') == std::string::npos) {
      continue;
    }
    HookDirective found = ParseHookDirective(line);
    if (found.present) {
      directive->present = true;
      if (!found.name.empty()) directive->name = found.name;
      if (!found.kind.empty()) directive->kind = found.kind;
      if (!found.target.empty()) directive->target = found.target;
      if (!found.note.empty()) directive->note = found.note;
      if (!found.module.empty()) directive->module = found.module;
      if (!found.abi_class.empty()) directive->abi_class = found.abi_class;
      if (found.expected_m) directive->expected_m = found.expected_m;
      if (found.expected_x) directive->expected_x = found.expected_x;
      if (found.expected_exit_m) directive->expected_exit_m = found.expected_exit_m;
      if (found.expected_exit_x) directive->expected_exit_x = found.expected_exit_x;
      if (found.skip_abi) directive->skip_abi = found.skip_abi;
      if (found.protected_size) directive->protected_size = found.protected_size;
    }
    std::smatch match;
    if (std::regex_search(line, match, kAbi)) {
      std::string token = match[1].str();
      for (auto& c : token) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      if (token == "long" || token == "long_entry" || token == "fulllongentry" ||
          token == "full_long_entry") {
        notes->abi_class = "long_entry";
      } else {
        std::smatch mx;
        if (std::regex_match(token, mx, kMx)) {
          notes->expected_m = std::stoi(mx[1].str());
          notes->expected_x = std::stoi(mx[2].str());
        }
      }
    }
    if (std::regex_search(line, kNoReturn)) {
      notes->no_return = true;
    }
  }
}

std::string DisplayPath(const std::string& path) {
  std::error_code ec;
  std::filesystem::path p(path);
  if (!p.is_absolute()) {
    return p.generic_string();
  }
  auto rel = std::filesystem::relative(p, std::filesystem::current_path(ec), ec);
  if (ec || rel.empty() || *rel.begin() == "..") {
    return p.generic_string();
  }
  return rel.generic_string();
}

std::string HexAddress(uint32_t address) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "0x%06X", address & 0xFFFFFF);
  return buf;
}

int KindPriority(const std::string& kind) {
  if (kind == "jsl" || kind == "jml" || kind == "jsr" || kind == "jmp") return 3;
  if (kind == "patch") return 2;
  if (kind == "data") return 1;
  return 0;
}

struct HookRecord {
  uint32_t address = 0;
  uint32_t size = 0;
  std::string name;
  std::string kind;
  std::string target;
  std::string source;
  std::string module;
  std::string note;
  std::string abi_class;
  bool skip_abi = false;
  std::optional<int> expected_m;
  std::optional<int> expected_x;
  std::optional<int> expected_exit_m;
  std::optional<int> expected_exit_x;
  std::optional<int> protected_size;
};

}  // namespace

std::vector<HookContract> ExtractHookContracts(const AssembleResult& result) {
  std::vector<HookContract> contracts;

  std::unordered_map<int, std::vector<SourceMapEntry>> entries_by_file;
  for (const auto& entry : result.source_map.entries) {
    entries_by_file[entry.file_id].push_back(entry);
  }
  for (auto& kv : entries_by_file) {
    std::sort(kv.second.begin(), kv.second.end(),
              [](const SourceMapEntry& a, const SourceMapEntry& b) {
                if (a.line != b.line) {
                  return a.line < b.line;
                }
                return a.address < b.address;
              });
  }

  // Also index per-org write_regions by file and line so hooks whose first
  // emitted byte comes from a macro invocation still resolve to their
  // assembled address.
  std::unordered_map<std::string, std::unordered_map<int, uint32_t>>
      region_line_addrs;
  for (const auto& region : result.write_regions) {
    if (region.num_bytes <= 0 || region.pc_offset < 0) {
      continue;
    }
    if (!region.filename.empty() && region.line > 0) {
      region_line_addrs[region.filename].try_emplace(region.line,
                                                     region.snes_offset);
    }
    if (!region.macro_body_filename.empty() && region.macro_body_line > 0) {
      region_line_addrs[region.macro_body_filename].try_emplace(
          region.macro_body_line, region.snes_offset);
    }
  }

  // Index pass-2 executed org directives by file and 1-based line so org-backed
  // hooks (incsrc bodies, if/else-selected orgs, label-only hooks, expression
  // orgs) resolve directly from executed orgs instead of scanning for bytes.
  std::unordered_map<std::string, std::unordered_map<int, uint32_t>>
      org_line_addrs;
  for (const auto& org : result.executed_orgs) {
    if (!org.filename.empty() && org.line > 0) {
      org_line_addrs[org.filename].try_emplace(org.line, org.snes_offset);
    }
    if (!org.macro_body_filename.empty() && org.macro_body_line > 0) {
      org_line_addrs[org.macro_body_filename].try_emplace(
          org.macro_body_line, org.snes_offset);
    }
  }

  struct ScanFile {
    std::string path;
    int file_id = -1;
  };
  std::vector<ScanFile> files_to_scan;
  std::unordered_set<std::string> seen_paths;
  for (const auto& file : result.source_map.files) {
    if (!file.path.empty() && seen_paths.insert(file.path).second) {
      files_to_scan.push_back({file.path, file.id});
    }
  }
  for (const auto& kv : region_line_addrs) {
    if (!kv.first.empty() && seen_paths.insert(kv.first).second) {
      files_to_scan.push_back({kv.first, -1});
    }
  }
  for (const auto& kv : org_line_addrs) {
    if (!kv.first.empty() && seen_paths.insert(kv.first).second) {
      files_to_scan.push_back({kv.first, -1});
    }
  }

  auto leading_keyword = [](std::string_view code) -> std::string {
    size_t k = 0;
    while (k < code.size() &&
           (std::isalnum(static_cast<unsigned char>(code[k])) ||
            code[k] == '_')) {
      ++k;
    }
    if (k == 0 || (k < code.size() && code[k] == ':')) {
      return {};
    }
    std::string kw(code.substr(0, k));
    for (auto& c : kw) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return kw;
  };

  for (const auto& file : files_to_scan) {
    std::unordered_map<int, uint32_t> line_to_addr;
    if (file.file_id >= 0) {
      auto entries_it = entries_by_file.find(file.file_id);
      if (entries_it != entries_by_file.end()) {
        for (const auto& entry : entries_it->second) {
          line_to_addr.try_emplace(entry.line, entry.address);
        }
      }
    }
    auto reg_it = region_line_addrs.find(file.path);
    if (reg_it != region_line_addrs.end()) {
      for (const auto& kv : reg_it->second) {
        line_to_addr.try_emplace(kv.first, kv.second);
      }
    }
    const std::unordered_map<int, uint32_t>* file_org_addrs = nullptr;
    auto org_file_it = org_line_addrs.find(file.path);
    if (org_file_it != org_line_addrs.end()) {
      file_org_addrs = &org_file_it->second;
    }
    if (line_to_addr.empty() &&
        (file_org_addrs == nullptr || file_org_addrs->empty())) {
      continue;
    }

    std::ifstream in(file.path);
    if (!in.is_open()) {
      continue;
    }
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
      lines.push_back(line);
    }

    for (size_t i = 0; i < lines.size(); ++i) {
      HookDirective directive = ParseHookDirective(lines[i]);
      if (!directive.present) {
        continue;
      }

      // Resolve org-backed hooks directly from pass-2 executed org records so
      // incsrc-bodied hooks, if/else-selected orgs with bodies after endif,
      // label-only hooks, and expression orgs keep their contracts while dead
      // branches (e.g. `if 0`) are dropped without scanning for later bytes.
      std::optional<uint32_t> resolved_addr;
      const int hook_line = static_cast<int>(i + 1);
      std::string own_code = StripComment(lines[i]);
      auto lookup_executed_org = [&](int target_line) -> std::optional<uint32_t> {
        if (file_org_addrs == nullptr) {
          return std::nullopt;
        }
        auto org_it = file_org_addrs->find(target_line);
        if (org_it == file_org_addrs->end()) {
          return std::nullopt;
        }
        return org_it->second;
      };
      if (HasOrgStatement(own_code)) {
        resolved_addr = lookup_executed_org(hook_line);
      } else if (auto org_addr = lookup_executed_org(hook_line);
                 org_addr.has_value()) {
        resolved_addr = *org_addr;
      } else {
        auto own_it = line_to_addr.find(hook_line);
        if (own_it != line_to_addr.end()) {
          resolved_addr = own_it->second;
        } else {
          int if_depth = 0;
          bool saw_org_in_conditional = false;
          const size_t max_scan = std::min(lines.size(), i + 128);
          for (size_t j = i + 1; j < max_scan; ++j) {
            if (ParseHookDirective(lines[j]).present) {
              break;
            }
            std::string code = StripComment(lines[j]);
            if (code.empty()) {
              continue;
            }
            std::string kw = leading_keyword(code);
            if (kw == "if") {
              ++if_depth;
              continue;
            }
            if (kw == "elseif" || kw == "else") {
              if (if_depth == 0) {
                break;
              }
              continue;
            }
            if (kw == "endif") {
              if (if_depth == 0) {
                break;
              }
              --if_depth;
              if (if_depth == 0 && saw_org_in_conditional) {
                break;
              }
              continue;
            }
            if (kw == "macro" || kw == "endmacro" || kw == "pullpc" ||
                kw == "freecode" || kw == "freedata" || kw == "freespace" ||
                kw == "freespace_noram" || kw == "bank" || kw == "base") {
              break;
            }
            const int scan_line = static_cast<int>(j + 1);
            if (HasOrgStatement(code)) {
              if (auto org_addr = lookup_executed_org(scan_line);
                  org_addr.has_value()) {
                resolved_addr = *org_addr;
                break;
              }
              if (if_depth == 0) {
                break;
              }
              saw_org_in_conditional = true;
              continue;
            }
            if (auto org_addr = lookup_executed_org(scan_line);
                org_addr.has_value()) {
              resolved_addr = *org_addr;
              break;
            }
            auto line_it = line_to_addr.find(scan_line);
            if (line_it != line_to_addr.end()) {
              resolved_addr = line_it->second;
              break;
            }
          }
        }
      }
      if (!resolved_addr.has_value()) {
        continue;
      }

      HookContract contract;
      contract.address = *resolved_addr;
      contract.name = !directive.name.empty() ? directive.name : directive.target;
      contract.kind = directive.kind;
      for (auto& c : contract.kind) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      contract.filename = file.path;
      contract.line = static_cast<int>(i + 1);
      if (directive.protected_size.has_value() && *directive.protected_size > 0) {
        contract.protected_size = *directive.protected_size;
      }
      contract.expected_m = directive.expected_m;
      contract.expected_x = directive.expected_x;
      contract.expected_exit_m = directive.expected_exit_m;
      contract.expected_exit_x = directive.expected_exit_x;
      contract.skip_abi = directive.skip_abi;
      contracts.push_back(std::move(contract));
    }
  }

  return contracts;
}

// One hook per org: a written block is split wherever a source line is the
// first write after an org. Kind and target come from the first statement
// (or the first opcode byte); ABI data comes from @hook/@abi comments.
std::string HooksToJson(const AssembleResult& result,
                        const std::string& rom_path,
                        const std::string& rom_sha256,
                        uint64_t rom_size) {
  std::unordered_map<uint32_t, std::string> label_index;
  label_index.reserve(result.labels.size());
  for (const auto& label : result.labels) {
    if (label.name.empty() || label.name[0] == ':') {
      continue;
    }
    label_index.emplace(RomKey(label.address), label.name);
  }
  auto label_at = [&](uint32_t address) -> std::string {
    auto it = label_index.find(RomKey(address));
    return it == label_index.end() ? std::string() : it->second;
  };

  std::unordered_map<int, std::string> file_index;
  std::unordered_map<int, std::vector<std::string>> file_lines;
  for (const auto& file : result.source_map.files) {
    file_index[file.id] = file.path;
    std::ifstream in(file.path);
    if (!in.is_open()) {
      continue;
    }
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
      lines.push_back(line);
    }
    file_lines[file.id] = std::move(lines);
  }
  auto lines_for = [&](int file_id) -> const std::vector<std::string>* {
    auto it = file_lines.find(file_id);
    return it == file_lines.end() ? nullptr : &it->second;
  };

  std::vector<SourceMapEntry> entries = result.source_map.entries;
  for (auto& entry : entries) {
    entry.address = RomKey(entry.address);
  }
  std::stable_sort(entries.begin(), entries.end(),
                   [](const SourceMapEntry& a, const SourceMapEntry& b) {
                     return a.address < b.address;
                   });

  // Every org with a numeric address, for writes whose org sits in another
  // file (org followed by incsrc).
  struct OrgLoc {
    int file_id = -1;
    int line_index = -1;
  };
  std::unordered_map<uint32_t, OrgLoc> org_by_address;
  std::vector<int> file_ids;
  for (const auto& file : result.source_map.files) {
    file_ids.push_back(file.id);
  }
  std::sort(file_ids.begin(), file_ids.end());
  for (int file_id : file_ids) {
    const auto* file = lines_for(file_id);
    if (file == nullptr) {
      continue;
    }
    const auto& lines = *file;
    for (size_t i = 0; i < lines.size(); ++i) {
      auto value = OrgValue(StripComment(lines[i]));
      if (value.has_value()) {
        org_by_address.emplace(RomKey(*value), OrgLoc{file_id, static_cast<int>(i)});
      }
    }
  }
  auto owning_org = [&](const SourceMapEntry& entry,
                        uint32_t address) -> std::optional<OrgLoc> {
    if (const auto* lines = lines_for(entry.file_id)) {
      auto index = FindOwningOrg(*lines, entry.line - 1, address);
      if (index.has_value()) {
        return OrgLoc{entry.file_id, *index};
      }
    }
    if (entry.address == address) {
      auto it = org_by_address.find(address);
      if (it != org_by_address.end()) {
        return it->second;
      }
    }
    return std::nullopt;
  };

  std::vector<HookRecord> records;
  for (const auto& block : result.written_blocks) {
    if (block.num_bytes <= 0) {
      continue;
    }
    uint32_t start = RomKey(static_cast<uint32_t>(block.snes_offset));
    uint32_t end = start + static_cast<uint32_t>(block.num_bytes);

    // Segment starts: the block start plus every org-owned write inside it.
    struct Start {
      uint32_t key;
      const SourceMapEntry* entry;
      std::optional<OrgLoc> org;
    };
    std::vector<Start> starts;
    auto first = std::lower_bound(entries.begin(), entries.end(), start,
                                  [](const SourceMapEntry& e, uint32_t a) {
                                    return e.address < a;
                                  });
    const SourceMapEntry* start_entry = nullptr;
    if (first != entries.end() && first->address == start) {
      start_entry = &*first;
    } else if (first != entries.begin()) {
      start_entry = &*(first - 1);
    }
    std::optional<OrgLoc> start_org;
    if (start_entry != nullptr) {
      start_org = owning_org(*start_entry, start);
    }
    starts.push_back({start, start_entry, start_org});
    for (auto it = first; it != entries.end() && it->address < end; ++it) {
      if (it->address == start || it->address == starts.back().key) {
        continue;
      }
      auto org = owning_org(*it, it->address);
      if (org.has_value()) {
        starts.push_back({it->address, &*it, org});
      }
    }

    for (size_t s = 0; s < starts.size(); ++s) {
      const Start& seg = starts[s];
      uint32_t seg_end = (s + 1 < starts.size()) ? starts[s + 1].key : end;
      HookRecord rec;
      rec.size = seg_end - seg.key;
      rec.address = seg.key;

      const std::vector<std::string>* lines = nullptr;
      std::string path;
      int stmt_line = 0;
      if (seg.entry != nullptr) {
        lines = lines_for(seg.entry->file_id);
        auto path_it = file_index.find(seg.entry->file_id);
        if (path_it != file_index.end()) {
          path = DisplayPath(path_it->second);
        }
        stmt_line = seg.entry->line;
      }

      HookDirective directive;
      AbiNotes notes;
      int source_line = stmt_line;
      const std::vector<std::string>* org_lines =
          seg.org.has_value() ? lines_for(seg.org->file_id) : nullptr;
      if (org_lines != nullptr) {
        auto literal = OrgValue(StripComment((*org_lines)[seg.org->line_index]));
        if (literal.has_value()) {
          rec.address = *literal & 0xFFFFFF;
        }
        ScanOrgAnnotations(*org_lines, seg.org->line_index, &directive, &notes);
        source_line = seg.org->line_index + 1;
        auto path_it = file_index.find(seg.org->file_id);
        if (path_it != file_index.end()) {
          path = DisplayPath(path_it->second);
        }
      } else if (lines != nullptr && stmt_line > 0) {
        directive = FindHookDirectiveForAddress(*lines, stmt_line - 1,
                                                seg.key);
      }

      // Kind and target from the source statement, then the opcode byte.
      std::string op;
      std::string operand;
      if (lines != nullptr && stmt_line > 0 &&
          static_cast<size_t>(stmt_line - 1) < lines->size() &&
          seg.entry != nullptr && seg.entry->address == seg.key) {
        std::tie(op, operand) = FirstStatement((*lines)[stmt_line - 1]);
      }
      rec.kind = "patch";
      if (IsDataMnemonic(op)) {
        rec.kind = "data";
      } else if (op == "jsl" || op == "jml" || op == "jsr" || op == "jmp") {
        rec.kind = op;
        rec.target = operand;
      } else {
        size_t pc = static_cast<size_t>(block.pc_offset) + (seg.key - start);
        if (pc < result.rom_data.size()) {
          uint8_t opcode = result.rom_data[pc];
          auto byte_at = [&](size_t i) -> uint32_t {
            return pc + i < result.rom_data.size() ? result.rom_data[pc + i] : 0;
          };
          uint32_t operand16 = byte_at(1) | (byte_at(2) << 8);
          if (opcode == 0x22 || opcode == 0x5C) {
            rec.kind = opcode == 0x22 ? "jsl" : "jml";
            uint32_t dest = operand16 | (byte_at(3) << 16);
            rec.target = label_at(dest);
            if (rec.target.empty()) rec.target = "$" + HexAddress(dest).substr(2);
          } else if (opcode == 0x20 || opcode == 0x4C) {
            rec.kind = opcode == 0x20 ? "jsr" : "jmp";
            uint32_t dest = (seg.key & 0xFF0000) | operand16;
            rec.target = label_at(dest);
            if (rec.target.empty()) rec.target = "$" + HexAddress(dest).substr(4);
          }
        }
      }
      if (!directive.kind.empty()) {
        rec.kind = directive.kind;
        for (auto& c : rec.kind) {
          c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
      }
      if (!directive.target.empty()) {
        rec.target = directive.target;
      }

      bool unnamed = directive.name.empty() && rec.target.empty();
      rec.name = !directive.name.empty() ? directive.name
                 : !rec.target.empty()   ? rec.target
                                         : label_at(seg.key);
      if (rec.name.empty()) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "hook_%06X", rec.address);
        rec.name = buf;
      }

      rec.skip_abi = rec.kind == "data" || rec.kind == "jmp" ||
                     rec.kind == "jml" || IsDataLabel(rec.name) ||
                     IsDataLabel(rec.target) ||
                     (rec.kind == "patch" && unnamed) ||
                     rec.name[0] == '.' || rec.name[0] == '$';
      rec.expected_m = directive.expected_m ? directive.expected_m : notes.expected_m;
      rec.expected_x = directive.expected_x ? directive.expected_x : notes.expected_x;
      rec.expected_exit_m = directive.expected_exit_m;
      rec.expected_exit_x = directive.expected_exit_x;
      // jsl/jml hooks return to vanilla code, so they must restore the
      // caller's widths unless @hook says otherwise.
      if (rec.kind == "jsl" || rec.kind == "jml") {
        if (!rec.expected_exit_m) rec.expected_exit_m = rec.expected_m;
        if (!rec.expected_exit_x) rec.expected_exit_x = rec.expected_x;
      }
      if (rec.expected_m || rec.expected_x) {
        rec.skip_abi = false;  // Explicit entry widths mean: check this hook.
      }
      if (notes.no_return) {
        rec.skip_abi = true;
      }
      if (directive.skip_abi.has_value()) {
        rec.skip_abi = *directive.skip_abi;
      }

      static const std::regex kLongEntry(R"((FullLongEntry|_LongEntry|_Long)$)");
      if (!directive.abi_class.empty()) {
        rec.abi_class = directive.abi_class;
      } else if (!notes.abi_class.empty()) {
        rec.abi_class = notes.abi_class;
      } else if (std::regex_search(rec.name, kLongEntry)) {
        rec.abi_class = "long_entry";
      }

      if (!path.empty()) {
        rec.source = path;
        if (source_line > 0) {
          rec.source += ":" + std::to_string(source_line);
        }
        auto slash = path.find('/');
        rec.module = slash == std::string::npos ? "root" : path.substr(0, slash);
      }
      if (!directive.module.empty()) {
        rec.module = directive.module;
      }
      rec.note = directive.note;
      rec.protected_size = directive.protected_size;
      records.push_back(std::move(rec));
    }
  }

  // One entry per address; keep the most specific kind.
  std::stable_sort(records.begin(), records.end(),
                   [](const HookRecord& a, const HookRecord& b) {
                     return a.address < b.address;
                   });
  std::vector<HookRecord> unique;
  for (auto& rec : records) {
    if (!unique.empty() && unique.back().address == rec.address) {
      if (KindPriority(rec.kind) > KindPriority(unique.back().kind)) {
        rec.size = std::max(rec.size, unique.back().size);
        unique.back() = std::move(rec);
      } else {
        unique.back().size = std::max(rec.size, unique.back().size);
      }
      continue;
    }
    unique.push_back(std::move(rec));
  }

  std::ostringstream out;
  out << "{\"version\":1";
  if (!rom_path.empty()) {
    out << ",\"rom\":{\"path\":\"" << EscapeJson(rom_path) << "\"";
    if (!rom_sha256.empty()) {
      out << ",\"sha256\":\"" << rom_sha256 << "\",\"size\":" << rom_size;
    }
    out << "}";
  }
  out << ",\"hooks\":[";
  bool first_hook = true;
  for (const auto& rec : unique) {
    if (!first_hook) {
      out << ',';
    }
    first_hook = false;
    out << "{\"address\":\"" << HexAddress(rec.address) << "\"";
    out << ",\"size\":" << rec.size;
    out << ",\"kind\":\"" << EscapeJson(rec.kind) << "\"";
    out << ",\"name\":\"" << EscapeJson(rec.name) << "\"";
    if (!rec.target.empty()) {
      out << ",\"target\":\"" << EscapeJson(rec.target) << "\"";
    }
    if (rec.expected_m) out << ",\"expected_m\":" << *rec.expected_m;
    if (rec.expected_x) out << ",\"expected_x\":" << *rec.expected_x;
    if (rec.expected_exit_m) out << ",\"expected_exit_m\":" << *rec.expected_exit_m;
    if (rec.expected_exit_x) out << ",\"expected_exit_x\":" << *rec.expected_exit_x;
    out << ",\"skip_abi\":" << (rec.skip_abi ? "true" : "false");
    if (!rec.abi_class.empty()) {
      out << ",\"abi_class\":\"" << EscapeJson(rec.abi_class) << "\"";
    }
    if (!rec.module.empty()) {
      out << ",\"module\":\"" << EscapeJson(rec.module) << "\"";
    }
    if (rec.protected_size.has_value()) {
      out << ",\"protected_size\":" << *rec.protected_size;
    }
    if (!rec.note.empty()) {
      out << ",\"note\":\"" << EscapeJson(rec.note) << "\"";
    }
    if (!rec.source.empty()) {
      out << ",\"source\":\"" << EscapeJson(rec.source) << "\"";
    }
    out << "}";
  }
  out << "]}";
  return out.str();
}

std::string SourceMapToJson(const SourceMap& map) {
  std::ostringstream out;
  out << "{\"version\":1";

  out << ",\"files\":[";
  bool first = true;
  for (const auto& file : map.files) {
    if (!first) {
      out << ',';
    }
    out << "{\"id\":" << file.id
        << ",\"crc\":\"0x";
    out << std::hex << std::uppercase << file.crc << std::dec;
    out << "\",\"path\":\"" << EscapeJson(file.path) << "\"}";
    first = false;
  }
  out << "]";

  out << ",\"entries\":[";
  first = true;
  for (const auto& entry : map.entries) {
    if (!first) {
      out << ',';
    }
    out << "{\"address\":\"0x";
    out << std::hex << std::uppercase << entry.address << std::dec;
    out << "\",\"file_id\":" << entry.file_id
        << ",\"line\":" << entry.line << "}";
    first = false;
  }
  out << "]";

  auto append_hex6 = [&](uint32_t value) {
    out << "\"0x" << std::hex << std::uppercase;
    out.width(6);
    out.fill('0');
    out << value;
    out << std::dec << "\"";
  };

  out << ",\"spans\":[";
  first = true;
  for (const auto& span : map.spans) {
    if (span.num_bytes <= 0) {
      continue;
    }
    if (!first) {
      out << ',';
    }
    uint32_t start = span.snes_offset;
    uint32_t end = start + static_cast<uint32_t>(span.num_bytes);
    out << "{\"start\":";
    append_hex6(start);
    out << ",\"end\":";
    append_hex6(end);
    out << ",\"pc_start\":";
    append_hex6(static_cast<uint32_t>(span.pc_offset));
    out << ",\"size\":" << span.num_bytes
        << ",\"kind\":\""
        << (span.kind == SpanKind::kCode ? "code" : "data") << "\"}";
    first = false;
  }
  out << "]";

  out << ",\"code_ranges\":[";
  first = true;
  for (const auto& span : map.spans) {
    if (span.num_bytes <= 0 || span.kind != SpanKind::kCode) {
      continue;
    }
    if (!first) {
      out << ',';
    }
    uint32_t start = span.snes_offset;
    uint32_t end = start + static_cast<uint32_t>(span.num_bytes);
    out << "{\"start\":";
    append_hex6(start);
    out << ",\"end\":";
    append_hex6(end);
    out << ",\"pc_start\":";
    append_hex6(static_cast<uint32_t>(span.pc_offset));
    out << ",\"size\":" << span.num_bytes << "}";
    first = false;
  }
  out << "]";

  out << ",\"data_ranges\":[";
  first = true;
  for (const auto& span : map.spans) {
    if (span.num_bytes <= 0 || span.kind != SpanKind::kData) {
      continue;
    }
    if (!first) {
      out << ',';
    }
    uint32_t start = span.snes_offset;
    uint32_t end = start + static_cast<uint32_t>(span.num_bytes);
    out << "{\"start\":";
    append_hex6(start);
    out << ",\"end\":";
    append_hex6(end);
    out << ",\"pc_start\":";
    append_hex6(static_cast<uint32_t>(span.pc_offset));
    out << ",\"size\":" << span.num_bytes << "}";
    first = false;
  }
  out << "]";

  out << "}";
  return out.str();
}

std::string SymbolsToMlb(const std::vector<Label>& labels) {
  std::vector<Label> sorted = labels;
  std::sort(sorted.begin(), sorted.end(), [](const Label& a, const Label& b) {
    if (a.address != b.address) {
      return a.address < b.address;
    }
    return a.name < b.name;
  });

  std::ostringstream out;
  for (const auto& label : sorted) {
    out << "PRG:" << std::hex << std::uppercase << label.address << std::dec
        << ":" << label.name << "\n";
  }
  return out.str();
}

namespace {

const char* MapperName(int mapper_value) {
  switch (static_cast<mappertype>(mapper_value)) {
    case lorom:
      return "lorom";
    case hirom:
      return "hirom";
    case sa1rom:
      return "sa1rom";
    case bigsa1rom:
      return "bigsa1rom";
    case sfxrom:
      return "sfxrom";
    case exlorom:
      return "exlorom";
    case exhirom:
      return "exhirom";
    case norom:
      return "norom";
    default:
      return "unknown";
  }
}

std::optional<uint32_t> SnesToPcForMapper(uint32_t addr, int mapper_value) {
  if (addr > 0xFFFFFFu) {
    return std::nullopt;
  }
  switch (static_cast<mappertype>(mapper_value)) {
    case lorom:
      if ((addr & 0xFE0000u) == 0x7E0000u ||
          (addr & 0x408000u) == 0x000000u ||
          (addr & 0x708000u) == 0x700000u) {
        return std::nullopt;
      }
      return ((addr & 0x7F0000u) >> 1) | (addr & 0x7FFFu);
    case hirom:
      if ((addr & 0xFE0000u) == 0x7E0000u ||
          (addr & 0x408000u) == 0x000000u) {
        return std::nullopt;
      }
      return addr & 0x3FFFFFu;
    case exlorom: {
      if ((addr & 0xF00000u) == 0x700000u ||
          (addr & 0x408000u) == 0x000000u) {
        return std::nullopt;
      }
      uint32_t pc = ((addr & 0x7F0000u) >> 1) | (addr & 0x7FFFu);
      if ((addr & 0x800000u) == 0u) {
        pc += 0x400000u;
      }
      return pc;
    }
    case exhirom:
      if ((addr & 0xFE0000u) == 0x7E0000u ||
          (addr & 0x408000u) == 0x000000u) {
        return std::nullopt;
      }
      if ((addr & 0x800000u) == 0u) {
        return (addr & 0x3FFFFFu) | 0x400000u;
      }
      return addr & 0x3FFFFFu;
    case sfxrom:
      if ((addr & 0x600000u) == 0x600000u ||
          (addr & 0x408000u) == 0x000000u ||
          (addr & 0x800000u) == 0x800000u) {
        return std::nullopt;
      }
      if ((addr & 0x400000u) != 0u) {
        return addr & 0x3FFFFFu;
      }
      return ((addr & 0x7F0000u) >> 1) | (addr & 0x7FFFu);
    case sa1rom: {
      constexpr int kDefaultSa1Banks[8] = {
          0 << 20, 1 << 20, -1, -1, 2 << 20, 3 << 20, -1, -1};
      if ((addr & 0x408000u) == 0x008000u) {
        int bank_base = kDefaultSa1Banks[(addr & 0xE00000u) >> 21];
        if (bank_base < 0) {
          return std::nullopt;
        }
        return static_cast<uint32_t>(bank_base) | ((addr & 0x1F0000u) >> 1) |
               (addr & 0x007FFFu);
      }
      if ((addr & 0xC00000u) == 0xC00000u) {
        int idx = static_cast<int>(((addr & 0x100000u) >> 20) |
                                   ((addr & 0x200000u) >> 19));
        int bank_base = kDefaultSa1Banks[idx];
        if (bank_base < 0) {
          return std::nullopt;
        }
        return static_cast<uint32_t>(bank_base) | (addr & 0x0FFFFFu);
      }
      return std::nullopt;
    }
    case bigsa1rom:
      if ((addr & 0xC00000u) == 0xC00000u) {
        return (addr & 0x3FFFFFu) | 0x400000u;
      }
      if ((addr & 0xC00000u) == 0x000000u ||
          (addr & 0xC00000u) == 0x800000u) {
        if ((addr & 0x008000u) == 0u) {
          return std::nullopt;
        }
        return ((addr & 0x800000u) >> 2) | ((addr & 0x3F0000u) >> 1) |
               (addr & 0x7FFFu);
      }
      return std::nullopt;
    case norom:
      return addr;
    default:
      return std::nullopt;
  }
}

void AppendHexWidth(std::ostringstream* out, uint32_t value, int width) {
  *out << std::hex << std::uppercase;
  out->width(width);
  out->fill('0');
  *out << value;
  *out << std::dec;
}

void AppendSymbolFields(std::ostringstream* out, const Label& label,
                        int mapper_value) {
  *out << "\"address\":\"0x";
  AppendHexWidth(out, label.address, 6);
  *out << "\",\"snes\":\"$";
  AppendHexWidth(out, (label.address >> 16) & 0xFFu, 2);
  *out << ":";
  AppendHexWidth(out, label.address & 0xFFFFu, 4);
  *out << "\",\"pc\":";
  auto pc = SnesToPcForMapper(label.address, mapper_value);
  if (pc.has_value()) {
    *out << "\"0x";
    AppendHexWidth(out, *pc, 6);
    *out << "\"";
  } else {
    *out << "null";
  }
  *out << ",\"used\":" << (label.used ? "true" : "false");
}

}  // namespace

std::string SymbolsToJson(const AssembleResult& result) {
  std::vector<Label> by_addr;
  by_addr.reserve(result.labels.size());
  for (const auto& label : result.labels) {
    if (!label.name.empty()) {
      by_addr.push_back(label);
    }
  }
  std::sort(by_addr.begin(), by_addr.end(), [](const Label& a, const Label& b) {
    if (a.address != b.address) {
      return a.address < b.address;
    }
    return a.name < b.name;
  });

  std::vector<Label> by_name = by_addr;
  std::sort(by_name.begin(), by_name.end(), [](const Label& a, const Label& b) {
    if (a.name != b.name) {
      return a.name < b.name;
    }
    return a.address < b.address;
  });

  std::ostringstream out;
  out << "{\"version\":1,\"mapper\":\"" << MapperName(result.mapper) << "\"";

  out << ",\"symbols\":[";
  bool first = true;
  for (const auto& label : by_addr) {
    if (!first) {
      out << ',';
    }
    first = false;
    out << "{\"name\":\"" << EscapeJson(label.name) << "\",";
    AppendSymbolFields(&out, label, result.mapper);
    out << "}";
  }
  out << "]";

  out << ",\"by_name\":{";
  first = true;
  std::unordered_set<std::string> emitted_names;
  emitted_names.reserve(by_name.size());
  for (const auto& label : by_name) {
    if (!emitted_names.insert(label.name).second) {
      continue;
    }
    if (!first) {
      out << ',';
    }
    first = false;
    out << "\"" << EscapeJson(label.name) << "\":{";
    AppendSymbolFields(&out, label, result.mapper);
    out << "}";
  }
  out << "}";

  out << "}";
  return out.str();
}

namespace {

struct TableDirective {
  bool present = false;
  std::string name;
  std::string symbol;
  std::optional<int> stride;
  std::optional<int> count;
  std::optional<uint32_t> terminator;
  std::optional<int> terminator_width;
  int inferred_term_width = 0;
  std::string fields_raw;
  std::string note;
  std::string parse_error;
};

std::optional<uint32_t> ParseUint32Token(std::string_view text,
                                         int* inferred_width_out) {
  std::string token = Trim(text);
  if (token.empty()) {
    return std::nullopt;
  }
  if (token.front() == '"' || token.front() == '\'') {
    if (token.size() >= 2) {
      token = token.substr(1, token.size() - 2);
    }
  }
  bool is_hex = false;
  size_t hex_digits = 0;
  if (!token.empty() && token.front() == '$') {
    is_hex = true;
    hex_digits = token.size() - 1;
    token = "0x" + token.substr(1);
  } else if (token.size() > 2 && token[0] == '0' &&
             (token[1] == 'x' || token[1] == 'X')) {
    is_hex = true;
    hex_digits = token.size() - 2;
  }
  try {
    size_t consumed = 0;
    unsigned long val = std::stoul(token, &consumed, 0);
    if (consumed != token.size() || val > 0xFFFFFFFFul) {
      return std::nullopt;
    }
    uint32_t uval = static_cast<uint32_t>(val);
    if (inferred_width_out != nullptr) {
      int width = 1;
      if (uval > 0xFFFFFFu) {
        width = 4;
      } else if (uval > 0xFFFFu) {
        width = 3;
      } else if (uval > 0xFFu) {
        width = 2;
      }
      if (is_hex && hex_digits > 0) {
        int hex_width = static_cast<int>((hex_digits + 1) / 2);
        if (hex_width > width) {
          width = std::min(hex_width, 4);
        }
      }
      *inferred_width_out = width;
    }
    return uval;
  } catch (...) {
    return std::nullopt;
  }
}

bool ParseFieldTypeSpec(std::string_view raw, std::string* canonical_type,
                        int* width_bytes) {
  std::string tok = Trim(raw);
  for (auto& c : tok) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (tok == "u8" || tok == "db" || tok == "byte" || tok == "1") {
    *canonical_type = "u8";
    *width_bytes = 1;
    return true;
  }
  if (tok == "i8" || tok == "s8") {
    *canonical_type = "i8";
    *width_bytes = 1;
    return true;
  }
  if (tok == "u16" || tok == "dw" || tok == "word" || tok == "2") {
    *canonical_type = "u16";
    *width_bytes = 2;
    return true;
  }
  if (tok == "i16" || tok == "s16") {
    *canonical_type = "i16";
    *width_bytes = 2;
    return true;
  }
  if (tok == "u24" || tok == "dl" || tok == "long" || tok == "ptr24" ||
      tok == "3") {
    *canonical_type = "u24";
    *width_bytes = 3;
    return true;
  }
  if (tok == "i24" || tok == "s24") {
    *canonical_type = "i24";
    *width_bytes = 3;
    return true;
  }
  if (tok == "u32" || tok == "dd" || tok == "dword" || tok == "4") {
    *canonical_type = "u32";
    *width_bytes = 4;
    return true;
  }
  if (tok == "i32" || tok == "s32") {
    *canonical_type = "i32";
    *width_bytes = 4;
    return true;
  }
  auto width = ParseInt(tok);
  if (width.has_value() && *width > 0) {
    *canonical_type = "bytes";
    *width_bytes = *width;
    return true;
  }
  return false;
}

bool ParseFieldsList(std::string_view spec, std::vector<TableField>* fields_out,
                     std::string* error_out) {
  fields_out->clear();
  std::string trimmed = Trim(spec);
  if (trimmed.empty()) {
    return true;
  }
  int offset = 0;
  size_t pos = 0;
  while (pos <= trimmed.size()) {
    size_t comma = trimmed.find(',', pos);
    std::string_view item =
        (comma == std::string::npos)
            ? std::string_view(trimmed).substr(pos)
            : std::string_view(trimmed).substr(pos, comma - pos);
    std::string item_str = Trim(item);
    if (item_str.empty()) {
      if (error_out) {
        *error_out = "empty field entry in fields list";
      }
      return false;
    }
    size_t colon = item_str.find(':');
    if (colon == std::string::npos) {
      if (error_out) {
        *error_out = "field '" + item_str + "' missing :width/type";
      }
      return false;
    }
    TableField field;
    field.name = Trim(std::string_view(item_str).substr(0, colon));
    std::string type_raw = Trim(std::string_view(item_str).substr(colon + 1));
    if (field.name.empty()) {
      if (error_out) {
        *error_out = "field missing name before ':'";
      }
      return false;
    }
    if (!ParseFieldTypeSpec(type_raw, &field.type, &field.width)) {
      if (error_out) {
        *error_out = "invalid field type/width '" + type_raw + "' for field '" +
                     field.name + "'";
      }
      return false;
    }
    field.offset = offset;
    offset += field.width;
    fields_out->push_back(std::move(field));
    if (comma == std::string::npos) {
      break;
    }
    pos = comma + 1;
  }
  return true;
}

TableDirective ParseTableDirective(std::string_view line) {
  TableDirective directive;
  auto semicolon = line.find(';');
  if (semicolon == std::string_view::npos) {
    return directive;
  }
  std::string_view comment = line.substr(semicolon + 1);
  size_t search_from = 0;
  size_t table_pos = std::string_view::npos;
  while (search_from < comment.size()) {
    size_t pos = comment.find("@table", search_from);
    if (pos == std::string_view::npos) {
      break;
    }
    bool left_ok = (pos == 0) ||
                   std::isspace(static_cast<unsigned char>(comment[pos - 1]));
    bool right_ok =
        (pos + 6 == comment.size()) ||
        std::isspace(static_cast<unsigned char>(comment[pos + 6]));
    if (left_ok && right_ok) {
      table_pos = pos;
      break;
    }
    search_from = pos + 6;
  }
  if (table_pos == std::string_view::npos) {
    return directive;
  }
  directive.present = true;
  std::string_view tail = comment.substr(table_pos + 6);

  size_t i = 0;
  while (i < tail.size()) {
    while (i < tail.size() &&
           std::isspace(static_cast<unsigned char>(tail[i]))) {
      ++i;
    }
    if (i >= tail.size()) {
      break;
    }
    size_t key_start = i;
    while (i < tail.size() && tail[i] != '=' &&
           !std::isspace(static_cast<unsigned char>(tail[i]))) {
      ++i;
    }
    if (i >= tail.size() || tail[i] != '=') {
      while (i < tail.size() &&
             !std::isspace(static_cast<unsigned char>(tail[i]))) {
        ++i;
      }
      continue;
    }
    std::string key = std::string(tail.substr(key_start, i - key_start));
    ++i;
    while (i < tail.size() &&
           std::isspace(static_cast<unsigned char>(tail[i]))) {
      ++i;
    }
    if (i >= tail.size()) {
      break;
    }
    char quote = 0;
    if (tail[i] == '"' || tail[i] == '\'') {
      quote = tail[i];
      ++i;
    }
    size_t value_start = i;
    if (quote) {
      while (i < tail.size() && tail[i] != quote) {
        ++i;
      }
    } else {
      while (i < tail.size() &&
             !std::isspace(static_cast<unsigned char>(tail[i]))) {
        ++i;
      }
    }
    std::string value = std::string(tail.substr(value_start, i - value_start));
    if (quote && i < tail.size()) {
      ++i;
    }

    for (auto& c : key) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (key == "name") {
      directive.name = value;
    } else if (key == "symbol" || key == "label") {
      directive.symbol = value;
    } else if (key == "stride") {
      directive.stride = ParseInt(value);
      if (!directive.stride.has_value() && directive.parse_error.empty()) {
        directive.parse_error = "invalid stride value '" + value + "'";
      }
    } else if (key == "count") {
      directive.count = ParseInt(value);
      if (!directive.count.has_value() && directive.parse_error.empty()) {
        directive.parse_error = "invalid count value '" + value + "'";
      }
    } else if (key == "terminator" || key == "term") {
      directive.terminator =
          ParseUint32Token(value, &directive.inferred_term_width);
      if (!directive.terminator.has_value() && directive.parse_error.empty()) {
        directive.parse_error = "invalid terminator value '" + value + "'";
      }
    } else if (key == "term_width" || key == "terminator_width") {
      directive.terminator_width = ParseInt(value);
      if (!directive.terminator_width.has_value() &&
          directive.parse_error.empty()) {
        directive.parse_error = "invalid term_width value '" + value + "'";
      }
    } else if (key == "fields") {
      directive.fields_raw = value;
    } else if (key == "note") {
      directive.note = value;
    }
  }
  return directive;
}

std::string ExtractLineLabel(const std::string& code) {
  static const std::regex kLabelRe(R"(^#?([A-Za-z_][A-Za-z0-9_]*)\s*:)");
  std::smatch match;
  if (std::regex_search(code, match, kLabelRe) && match.size() >= 2) {
    return match[1].str();
  }
  return {};
}

bool ExtractLineDefine(const std::string& code, std::string* name_out,
                       uint32_t* addr_out) {
  static const std::regex kDefineRe(
      R"(^([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(\$[0-9A-Fa-f]+|0[xX][0-9A-Fa-f]+|[0-9]+)\b)");
  std::smatch match;
  if (!std::regex_search(code, match, kDefineRe) || match.size() < 3) {
    return false;
  }
  auto val = ParseUint32Token(match[2].str(), nullptr);
  if (!val.has_value()) {
    return false;
  }
  *name_out = match[1].str();
  *addr_out = *val;
  return true;
}

std::optional<int> MeasureTerminatedEntries(const std::vector<uint8_t>& rom,
                                            uint32_t pc, int stride,
                                            uint32_t terminator,
                                            int term_width) {
  if (rom.empty() || stride <= 0 || term_width <= 0 || term_width > 4) {
    return std::nullopt;
  }
  const size_t rom_size = rom.size();
  const uint32_t mask =
      (term_width >= 4) ? 0xFFFFFFFFu : ((1u << (term_width * 8)) - 1u);
  const uint32_t expected = terminator & mask;
  constexpr int kMaxEntries = 65536;
  for (int count = 0; count < kMaxEntries; ++count) {
    size_t pos = static_cast<size_t>(pc) +
                 static_cast<size_t>(count) * static_cast<size_t>(stride);
    if (pos + static_cast<size_t>(term_width) > rom_size) {
      return std::nullopt;
    }
    uint32_t actual = 0;
    for (int b = 0; b < term_width; ++b) {
      actual |= static_cast<uint32_t>(rom[pos + static_cast<size_t>(b)])
                << (b * 8);
    }
    if (actual == expected) {
      return count;
    }
  }
  return std::nullopt;
}

}  // namespace

std::vector<TableRecord> ExtractTables(const AssembleResult& result) {
  std::vector<TableRecord> records;

  std::unordered_map<std::string, uint32_t> exact_labels;
  exact_labels.reserve(result.labels.size());
  for (const auto& label : result.labels) {
    if (!label.name.empty()) {
      exact_labels.emplace(label.name, label.address);
    }
  }

  std::unordered_map<int, std::vector<SourceMapEntry>> entries_by_file;
  for (const auto& entry : result.source_map.entries) {
    entries_by_file[entry.file_id].push_back(entry);
  }
  for (auto& kv : entries_by_file) {
    std::sort(kv.second.begin(), kv.second.end(),
              [](const SourceMapEntry& a, const SourceMapEntry& b) {
                if (a.line != b.line) {
                  return a.line < b.line;
                }
                return a.address < b.address;
              });
  }

  auto source_map_addr = [&](int file_id,
                             int target_line) -> std::optional<uint32_t> {
    auto it = entries_by_file.find(file_id);
    if (it == entries_by_file.end()) {
      return std::nullopt;
    }
    for (const auto& entry : it->second) {
      if (entry.line >= target_line && entry.line <= target_line + 16) {
        return entry.address;
      }
    }
    return std::nullopt;
  };

  auto resolve_symbol =
      [&](const std::string& candidate, int file_id,
          int target_line) -> std::optional<std::pair<std::string, uint32_t>> {
    if (candidate.empty()) {
      return std::nullopt;
    }
    auto exact = exact_labels.find(candidate);
    if (exact != exact_labels.end()) {
      return std::make_pair(exact->first, exact->second);
    }
    std::vector<std::pair<std::string, uint32_t>> matches;
    const size_t suffix_len = candidate.size();
    for (const auto& label : result.labels) {
      if (label.name.size() > suffix_len + 1 &&
          label.name[label.name.size() - suffix_len - 1] == '_' &&
          label.name.compare(label.name.size() - suffix_len, suffix_len,
                             candidate) == 0) {
        matches.emplace_back(label.name, label.address);
      }
    }
    if (matches.empty()) {
      return std::nullopt;
    }
    if (matches.size() == 1) {
      return matches.front();
    }
    auto sm_addr = source_map_addr(file_id, target_line);
    if (sm_addr.has_value()) {
      uint32_t key = RomKey(*sm_addr);
      for (const auto& match : matches) {
        if (RomKey(match.second) == key) {
          return match;
        }
      }
    }
    return matches.front();
  };

  std::vector<SourceFile> files = result.source_map.files;
  std::sort(files.begin(), files.end(),
            [](const SourceFile& a, const SourceFile& b) {
              return a.id < b.id;
            });

  for (const auto& file : files) {
    std::ifstream in(file.path);
    if (!in.is_open()) {
      continue;
    }
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
      lines.push_back(line);
    }
    const std::string display_path = DisplayPath(file.path);

    for (size_t i = 0; i < lines.size(); ++i) {
      TableDirective directive = ParseTableDirective(lines[i]);
      if (!directive.present) {
        continue;
      }

      TableRecord rec;
      rec.filename = file.path;
      rec.line = static_cast<int>(i) + 1;
      rec.note = directive.note;

      std::string source_label = directive.symbol;
      std::optional<uint32_t> inline_addr;
      int target_line = rec.line;

      if (source_label.empty()) {
        std::string code = StripComment(lines[i]);
        if (!code.empty()) {
          std::string def_name;
          uint32_t def_addr = 0;
          if (ExtractLineDefine(code, &def_name, &def_addr)) {
            source_label = def_name;
            inline_addr = def_addr;
          } else {
            std::string lbl = ExtractLineLabel(code);
            if (!lbl.empty()) {
              source_label = lbl;
            } else if (auto org_val = OrgValue(code); org_val.has_value()) {
              inline_addr = *org_val;
            }
          }
        }
        if (source_label.empty()) {
          size_t limit = std::min(lines.size(), i + 9);
          for (size_t j = i + 1; j < limit; ++j) {
            if (ParseTableDirective(lines[j]).present) {
              break;
            }
            std::string next_code = StripComment(lines[j]);
            if (next_code.empty()) {
              continue;
            }
            std::string def_name;
            uint32_t def_addr = 0;
            if (ExtractLineDefine(next_code, &def_name, &def_addr)) {
              source_label = def_name;
              inline_addr = def_addr;
              target_line = static_cast<int>(j) + 1;
              break;
            }
            std::string lbl = ExtractLineLabel(next_code);
            if (!lbl.empty()) {
              source_label = lbl;
              target_line = static_cast<int>(j) + 1;
              break;
            }
            if (auto org_val = OrgValue(next_code); org_val.has_value()) {
              inline_addr = *org_val;
              target_line = static_cast<int>(j) + 1;
              continue;
            }
            target_line = static_cast<int>(j) + 1;
            break;
          }
        }
      }

      auto resolved = resolve_symbol(source_label, file.id, target_line);
      if (!resolved.has_value() && !directive.name.empty() &&
          directive.name != source_label) {
        resolved = resolve_symbol(directive.name, file.id, target_line);
      }
      if (resolved.has_value()) {
        rec.symbol = resolved->first;
        rec.address = resolved->second;
      } else if (inline_addr.has_value()) {
        rec.address = *inline_addr;
      } else if (auto sm_addr = source_map_addr(file.id, target_line);
                 sm_addr.has_value()) {
        rec.address = *sm_addr;
      }

      if (!directive.name.empty()) {
        rec.name = directive.name;
      } else if (!source_label.empty()) {
        rec.name = source_label;
      } else if (!rec.symbol.empty()) {
        rec.name = rec.symbol;
      } else if (rec.address.has_value()) {
        rec.name = HexAddress(*rec.address);
      } else {
        rec.name = "unnamed";
      }

      if (rec.address.has_value()) {
        rec.pc = SnesToPcForMapper(*rec.address, result.mapper);
      }
      rec.source = display_path + ":" + std::to_string(target_line);
      rec.stride = directive.stride.value_or(0);
      rec.count = directive.count;
      rec.terminator = directive.terminator;
      if (rec.terminator.has_value()) {
        rec.terminator_width =
            directive.terminator_width.value_or(directive.inferred_term_width);
        if (rec.terminator_width <= 0) {
          rec.terminator_width = 1;
        }
      }

      std::string fields_err;
      bool fields_ok =
          ParseFieldsList(directive.fields_raw, &rec.fields, &fields_err);

      if (!directive.parse_error.empty()) {
        rec.validation_rule = "table-annotation-invalid";
        rec.validation_error =
            "Table '" + rec.name + "': " + directive.parse_error;
      } else if (!fields_ok) {
        rec.validation_rule = "table-annotation-invalid";
        rec.validation_error = "Table '" + rec.name + "': " + fields_err;
      } else if (rec.stride <= 0) {
        rec.validation_rule = "table-annotation-invalid";
        rec.validation_error =
            "Table '" + rec.name + "' missing positive stride";
      } else if (!rec.count.has_value() && !rec.terminator.has_value()) {
        rec.validation_rule = "table-annotation-invalid";
        rec.validation_error =
            "Table '" + rec.name + "' must specify count or terminator";
      } else if (rec.count.has_value() && *rec.count < 0) {
        rec.validation_rule = "table-annotation-invalid";
        rec.validation_error =
            "Table '" + rec.name + "' count must be non-negative";
      } else if (rec.terminator.has_value() &&
                 (rec.terminator_width < 1 || rec.terminator_width > 4)) {
        rec.validation_rule = "table-annotation-invalid";
        rec.validation_error =
            "Table '" + rec.name + "' term_width must be between 1 and 4";
      } else if (!rec.fields.empty()) {
        int field_sum = 0;
        for (const auto& f : rec.fields) {
          field_sum += f.width;
        }
        if (field_sum != rec.stride) {
          rec.validation_rule = "table-stride-mismatch";
          rec.validation_error = "Table '" + rec.name +
                                 "' field widths sum to " +
                                 std::to_string(field_sum) +
                                 " bytes, but stride=" +
                                 std::to_string(rec.stride);
        }
      }

      records.push_back(std::move(rec));
    }
  }

  std::stable_sort(records.begin(), records.end(),
                   [](const TableRecord& a, const TableRecord& b) {
                     uint32_t addr_a = a.address.value_or(0xFFFFFFFFu);
                     uint32_t addr_b = b.address.value_or(0xFFFFFFFFu);
                     if (addr_a != addr_b) {
                       return addr_a < addr_b;
                     }
                     if (a.name != b.name) {
                       return a.name < b.name;
                     }
                     return a.source < b.source;
                   });
  return records;
}

std::string TablesToJson(const AssembleResult& result,
                         const std::string& rom_path,
                         const std::string& rom_sha256, uint64_t rom_size) {
  const auto records = ExtractTables(result);

  std::ostringstream out;
  out << "{\"version\":1,\"mapper\":\"" << MapperName(result.mapper) << "\"";
  if (!rom_path.empty()) {
    out << ",\"rom\":{\"path\":\"" << EscapeJson(rom_path) << "\"";
    if (!rom_sha256.empty()) {
      out << ",\"sha256\":\"" << rom_sha256 << "\",\"size\":" << rom_size;
    }
    out << "}";
  }
  out << ",\"tables\":[";
  bool first_table = true;
  for (const auto& rec : records) {
    if (!first_table) {
      out << ',';
    }
    first_table = false;
    out << "{\"name\":\"" << EscapeJson(rec.name) << "\"";
    if (!rec.symbol.empty()) {
      out << ",\"symbol\":\"" << EscapeJson(rec.symbol) << "\"";
    }
    if (rec.address.has_value()) {
      out << ",\"address\":\"" << HexAddress(*rec.address) << "\"";
      out << ",\"snes\":\"$";
      AppendHexWidth(&out, (*rec.address >> 16) & 0xFFu, 2);
      out << ":";
      AppendHexWidth(&out, *rec.address & 0xFFFFu, 4);
      out << "\"";
    } else {
      out << ",\"address\":null,\"snes\":null";
    }
    if (rec.pc.has_value()) {
      out << ",\"pc\":\"0x";
      AppendHexWidth(&out, *rec.pc, 6);
      out << "\"";
    } else {
      out << ",\"pc\":null";
    }
    out << ",\"stride\":" << rec.stride;
    if (rec.count.has_value()) {
      out << ",\"count\":" << *rec.count;
    }
    std::optional<int> measured_count;
    if (rec.terminator.has_value()) {
      out << ",\"terminator\":\"0x";
      AppendHexWidth(&out, *rec.terminator,
                     std::max(1, std::min(rec.terminator_width, 4)) * 2);
      out << "\",\"terminator_width\":" << rec.terminator_width;
      if (!rec.count.has_value() && rec.pc.has_value() &&
          !result.rom_data.empty()) {
        measured_count = MeasureTerminatedEntries(
            result.rom_data, *rec.pc, rec.stride, *rec.terminator,
            rec.terminator_width);
        if (measured_count.has_value()) {
          out << ",\"measured_count\":" << *measured_count;
        }
      }
    }
    if (rec.count.has_value() && rec.stride > 0) {
      out << ",\"total_bytes\":"
          << (static_cast<uint64_t>(*rec.count) *
              static_cast<uint64_t>(rec.stride));
    } else if (measured_count.has_value() && rec.stride > 0) {
      out << ",\"total_bytes\":"
          << (static_cast<uint64_t>(*measured_count) *
                  static_cast<uint64_t>(rec.stride) +
              static_cast<uint64_t>(rec.terminator_width));
    }
    out << ",\"fields\":[";
    bool first_field = true;
    for (const auto& field : rec.fields) {
      if (!first_field) {
        out << ',';
      }
      first_field = false;
      out << "{\"name\":\"" << EscapeJson(field.name) << "\",\"type\":\""
          << EscapeJson(field.type) << "\",\"width\":" << field.width
          << ",\"offset\":" << field.offset << "}";
    }
    out << "]";
    if (!rec.note.empty()) {
      out << ",\"note\":\"" << EscapeJson(rec.note) << "\"";
    }
    if (!rec.source.empty()) {
      out << ",\"source\":\"" << EscapeJson(rec.source) << "\"";
    }
    out << "}";
  }
  out << "]}";
  return out.str();
}

bool WriteTextFile(const std::string& path, std::string_view contents,
                   std::string* error) {
  std::ofstream file(path, std::ios::binary);
  if (!file.is_open()) {
    if (error) {
      *error = "Unable to write file: " + path;
    }
    return false;
  }
  file.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  if (!file.good()) {
    if (error) {
      *error = "Failed to write file: " + path;
    }
    return false;
  }
  return true;
}

}  // namespace z3dk
