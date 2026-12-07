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
#include <vector>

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
  *out << "{\"message\":\"" << EscapeJson(diag.message) << "\"";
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
};

}  // namespace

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
