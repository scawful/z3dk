#include "hazard_diagnostics.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string_view>
#include <unordered_set>

#include "parser.h"
#include "utils.h"

namespace fs = std::filesystem;

namespace z3lsp {
namespace {

constexpr int kMaxIncludeScanDepth = 4;

struct LineSegment {
  std::string text;
  size_t start_col = 0;  // 0-based column in original line
};

// Strip `;` comments while respecting both double-quoted strings and single-quoted chars.
std::string StripCommentRespectingQuotes(std::string_view line) {
  bool in_double = false;
  bool in_single = false;
  bool escape = false;
  for (size_t i = 0; i < line.size(); ++i) {
    char c = line[i];
    if (escape) {
      escape = false;
      continue;
    }
    if ((in_double || in_single) && c == '\\') {
      escape = true;
      continue;
    }
    if (!in_single && c == '"') {
      in_double = !in_double;
      continue;
    }
    if (!in_double && c == '\'') {
      in_single = !in_single;
      continue;
    }
    if (!in_double && !in_single && c == ';') {
      return std::string(line.substr(0, i));
    }
  }
  return std::string(line);
}

// Split a comment-stripped line on top-level `:` separators (outside quotes/parens/brackets).
std::vector<LineSegment> SplitStatements(std::string_view code) {
  std::vector<LineSegment> segments;
  bool in_double = false;
  bool in_single = false;
  bool escape = false;
  int paren_depth = 0;
  int bracket_depth = 0;
  size_t seg_start = 0;

  for (size_t i = 0; i < code.size(); ++i) {
    char c = code[i];
    if (escape) {
      escape = false;
      continue;
    }
    if ((in_double || in_single) && c == '\\') {
      escape = true;
      continue;
    }
    if (!in_single && c == '"') {
      in_double = !in_double;
      continue;
    }
    if (!in_double && c == '\'') {
      in_single = !in_single;
      continue;
    }
    if (in_double || in_single) {
      continue;
    }
    if (c == '(') {
      ++paren_depth;
    } else if (c == ')' && paren_depth > 0) {
      --paren_depth;
    } else if (c == '[') {
      ++bracket_depth;
    } else if (c == ']' && bracket_depth > 0) {
      --bracket_depth;
    } else if (c == ':' && paren_depth == 0 && bracket_depth == 0) {
      segments.push_back({std::string(code.substr(seg_start, i - seg_start)), seg_start});
      seg_start = i + 1;
    }
  }
  if (seg_start <= code.size()) {
    segments.push_back({std::string(code.substr(seg_start)), seg_start});
  }
  return segments;
}

std::string ToUpperAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (char c : sv) {
    out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
  }
  return out;
}

bool IsIdentStart(char c) {
  return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '.';
}

bool IsIdentChar(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '.';
}

struct ParsedIntLiteral {
  uint32_t value = 0;
  int hex_digits = 0;  // >0 if hex ($xxxx or 0x...)
  bool is_hex = false;
};

// Parse a single unsigned integer literal ($hex, 0xhex, or decimal).
std::optional<ParsedIntLiteral> ParseUnsignedLiteral(std::string_view raw) {
  std::string s = Trim(raw);
  if (s.empty()) return std::nullopt;

  // Strip optional surrounding quotes (common in Asar defines like `!Foo = "$7F5AE0"`).
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
    s = Trim(std::string_view(s).substr(1, s.size() - 2));
    if (s.empty()) return std::nullopt;
  }

  if (s[0] == '$') {
    if (s.size() == 1) return std::nullopt;
    uint64_t val = 0;
    int digits = 0;
    for (size_t i = 1; i < s.size(); ++i) {
      char c = s[i];
      if (c == '_') continue;  // Asar allows digit separators in some versions
      if (!std::isxdigit(static_cast<unsigned char>(c))) return std::nullopt;
      int d = 0;
      if (c >= '0' && c <= '9') d = c - '0';
      else if (c >= 'a' && c <= 'f') d = 10 + (c - 'a');
      else d = 10 + (c - 'A');
      val = (val << 4) | static_cast<uint64_t>(d);
      if (val > 0xFFFFFFFFULL) return std::nullopt;
      ++digits;
    }
    if (digits == 0) return std::nullopt;
    return ParsedIntLiteral{static_cast<uint32_t>(val), digits, true};
  }

  if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    uint64_t val = 0;
    int digits = 0;
    for (size_t i = 2; i < s.size(); ++i) {
      char c = s[i];
      if (!std::isxdigit(static_cast<unsigned char>(c))) return std::nullopt;
      int d = 0;
      if (c >= '0' && c <= '9') d = c - '0';
      else if (c >= 'a' && c <= 'f') d = 10 + (c - 'a');
      else d = 10 + (c - 'A');
      val = (val << 4) | static_cast<uint64_t>(d);
      if (val > 0xFFFFFFFFULL) return std::nullopt;
      ++digits;
    }
    if (digits == 0) return std::nullopt;
    return ParsedIntLiteral{static_cast<uint32_t>(val), digits, true};
  }

  // Decimal literal
  uint64_t val = 0;
  for (char c : s) {
    if (!std::isdigit(static_cast<unsigned char>(c))) return std::nullopt;
    val = val * 10 + static_cast<uint64_t>(c - '0');
    if (val > 0xFFFFFFFFULL) return std::nullopt;
  }
  return ParsedIntLiteral{static_cast<uint32_t>(val), 0, false};
}

struct ResolvedAddress {
  uint32_t address = 0;
  bool is_literal = false;
  bool is_label_only = false;
  std::string display_symbol;
};

// Parse a simple term (literal, !Define, !{Define}, or Identifier) starting at `pos`.
std::optional<ResolvedAddress> ParseAddressTerm(
    std::string_view expr,
    size_t* pos,
    const std::unordered_map<std::string, uint32_t>& define_addresses,
    const std::unordered_map<std::string, uint32_t>& constant_addresses,
    const std::unordered_map<std::string, uint32_t>& label_addresses) {
  while (*pos < expr.size() && std::isspace(static_cast<unsigned char>(expr[*pos]))) {
    ++(*pos);
  }
  if (*pos >= expr.size()) return std::nullopt;

  char c = expr[*pos];
  // Hex literal `$xxxx`
  if (c == '$') {
    size_t start = *pos;
    ++(*pos);
    while (*pos < expr.size() &&
           (std::isxdigit(static_cast<unsigned char>(expr[*pos])) || expr[*pos] == '_')) {
      ++(*pos);
    }
    auto lit = ParseUnsignedLiteral(expr.substr(start, *pos - start));
    if (!lit.has_value()) return std::nullopt;
    return ResolvedAddress{lit->value, true, false, std::string(expr.substr(start, *pos - start))};
  }

  // `0x...` or decimal literal
  if (std::isdigit(static_cast<unsigned char>(c))) {
    size_t start = *pos;
    if (*pos + 1 < expr.size() && c == '0' && (expr[*pos + 1] == 'x' || expr[*pos + 1] == 'X')) {
      *pos += 2;
      while (*pos < expr.size() && std::isxdigit(static_cast<unsigned char>(expr[*pos]))) {
        ++(*pos);
      }
    } else {
      while (*pos < expr.size() && std::isdigit(static_cast<unsigned char>(expr[*pos]))) {
        ++(*pos);
      }
    }
    auto lit = ParseUnsignedLiteral(expr.substr(start, *pos - start));
    if (!lit.has_value()) return std::nullopt;
    return ResolvedAddress{lit->value, true, false, std::string(expr.substr(start, *pos - start))};
  }

  // Asar define `!Name` or `!{Name}`
  if (c == '!') {
    size_t start = *pos;
    ++(*pos);
    std::string name;
    if (*pos < expr.size() && expr[*pos] == '{') {
      ++(*pos);
      size_t name_start = *pos;
      while (*pos < expr.size() && expr[*pos] != '}') {
        ++(*pos);
      }
      if (*pos >= expr.size() || expr[*pos] != '}') return std::nullopt;
      name = std::string(expr.substr(name_start, *pos - name_start));
      ++(*pos);
    } else {
      size_t name_start = *pos;
      while (*pos < expr.size() &&
             (std::isalnum(static_cast<unsigned char>(expr[*pos])) || expr[*pos] == '_')) {
        ++(*pos);
      }
      name = std::string(expr.substr(name_start, *pos - name_start));
    }
    if (name.empty()) return std::nullopt;
    auto it = define_addresses.find(name);
    if (it == define_addresses.end()) return std::nullopt;
    return ResolvedAddress{it->second, false, false, std::string(expr.substr(start, *pos - start))};
  }

  // Identifier (constant equate or label)
  if (IsIdentStart(c)) {
    size_t start = *pos;
    while (*pos < expr.size() && IsIdentChar(expr[*pos])) {
      ++(*pos);
    }
    std::string name(expr.substr(start, *pos - start));
    auto cit = constant_addresses.find(name);
    if (cit != constant_addresses.end()) {
      return ResolvedAddress{cit->second, false, false, name};
    }
    auto lit = label_addresses.find(name);
    if (lit != label_addresses.end()) {
      return ResolvedAddress{lit->second, false, true, name};
    }
    return std::nullopt;
  }

  return std::nullopt;
}

// Resolve a simple additive/subtractive address expression (e.g. `$7F5AE0`, `!Buf+$10`, `Sym-2`).
// Returns std::nullopt for complex expressions (bitwise ops, shifts, parens, etc.) to avoid
// false positives on intentional bank masking like `!Buf&$FFFF`.
std::optional<ResolvedAddress> ResolveSimpleAddressExpr(
    std::string_view expr,
    const std::unordered_map<std::string, uint32_t>& define_addresses,
    const std::unordered_map<std::string, uint32_t>& constant_addresses,
    const std::unordered_map<std::string, uint32_t>& label_addresses) {
  std::string trimmed = Trim(expr);
  if (trimmed.empty()) return std::nullopt;

  // Strip optional surrounding quotes in define RHS like `!Foo = "$7F5AE0"`.
  if (trimmed.size() >= 2 && trimmed.front() == '"' && trimmed.back() == '"') {
    trimmed = Trim(std::string_view(trimmed).substr(1, trimmed.size() - 2));
    if (trimmed.empty()) return std::nullopt;
  }

  size_t pos = 0;
  auto first = ParseAddressTerm(trimmed, &pos, define_addresses, constant_addresses, label_addresses);
  if (!first.has_value()) return std::nullopt;

  int64_t total = static_cast<int64_t>(first->address);
  while (pos < trimmed.size()) {
    while (pos < trimmed.size() && std::isspace(static_cast<unsigned char>(trimmed[pos]))) {
      ++pos;
    }
    if (pos >= trimmed.size()) break;

    char op = trimmed[pos];
    if (op != '+' && op != '-') {
      return std::nullopt;
    }
    ++pos;
    auto rhs = ParseAddressTerm(trimmed, &pos, define_addresses, constant_addresses, label_addresses);
    if (!rhs.has_value()) return std::nullopt;
    if (op == '+') total += static_cast<int64_t>(rhs->address);
    else total -= static_cast<int64_t>(rhs->address);
    if (total < 0 || total > 0xFFFFFF) return std::nullopt;
  }

  ResolvedAddress out = *first;
  out.address = static_cast<uint32_t>(total);
  return out;
}

// Extract defines/equates/structs from raw ASM text into the symbol maps.
void ExtractSymbolDefinitionsFromText(
    const std::string& text,
    std::unordered_map<std::string, uint32_t>* define_addresses,
    std::unordered_map<std::string, uint32_t>* constant_addresses,
    std::unordered_map<std::string, uint32_t>* label_addresses) {
  std::istringstream ss(text);
  std::string line;
  std::string current_struct;
  uint32_t current_struct_base = 0;
  bool in_struct = false;

  while (std::getline(ss, line)) {
    std::string code = StripCommentRespectingQuotes(line);
    std::string trimmed = Trim(code);
    if (trimmed.empty()) continue;

    // `struct Name $7F5000`
    if (HasPrefixIgnoreCase(trimmed, "struct ")) {
      std::string rest = Trim(trimmed.substr(7));
      size_t ws = rest.find_first_of(" \t");
      if (ws != std::string::npos) {
        std::string name = rest.substr(0, ws);
        std::string addr_expr = Trim(rest.substr(ws + 1));
        auto resolved = ResolveSimpleAddressExpr(
            addr_expr, *define_addresses, *constant_addresses, *label_addresses);
        if (resolved.has_value()) {
          (*label_addresses)[name] = resolved->address;
          current_struct = name;
          current_struct_base = resolved->address;
          in_struct = true;
        }
      }
      continue;
    }
    if (HasPrefixIgnoreCase(trimmed, "endstruct")) {
      current_struct.clear();
      in_struct = false;
      continue;
    }
    if (in_struct && !current_struct.empty() && trimmed.size() > 1 && trimmed[0] == '.') {
      size_t colon = trimmed.find(':');
      if (colon != std::string::npos) {
        std::string field = Trim(trimmed.substr(1, colon - 1));
        if (!field.empty()) {
          (*label_addresses)[current_struct + "." + field] = current_struct_base;
        }
      }
      continue;
    }

    // `!Name = expr`, `!Name := expr`, `!Name ?= expr`
    if (trimmed[0] == '!') {
      size_t i = 1;
      while (i < trimmed.size() &&
             (std::isalnum(static_cast<unsigned char>(trimmed[i])) || trimmed[i] == '_')) {
        ++i;
      }
      std::string name = trimmed.substr(1, i - 1);
      std::string rest = Trim(trimmed.substr(i));
      if (!name.empty() && !rest.empty()) {
        std::string rhs;
        if (rest.rfind(":=", 0) == 0 || rest.rfind("?=", 0) == 0 || rest.rfind("+=", 0) == 0) {
          rhs = Trim(rest.substr(2));
        } else if (rest[0] == '=') {
          rhs = Trim(rest.substr(1));
        }
        if (!rhs.empty()) {
          auto resolved = ResolveSimpleAddressExpr(
              rhs, *define_addresses, *constant_addresses, *label_addresses);
          if (resolved.has_value()) {
            (*define_addresses)[name] = resolved->address;
          }
        }
      }
      continue;
    }

    // `define Name expr`
    if (HasPrefixIgnoreCase(trimmed, "define ")) {
      std::string rest = Trim(trimmed.substr(7));
      size_t ws = rest.find_first_of(" \t");
      if (ws != std::string::npos) {
        std::string name = rest.substr(0, ws);
        std::string rhs = Trim(rest.substr(ws + 1));
        auto resolved = ResolveSimpleAddressExpr(
            rhs, *define_addresses, *constant_addresses, *label_addresses);
        if (resolved.has_value()) {
          (*define_addresses)[name] = resolved->address;
        }
      }
      continue;
    }

    // `Name = expr`
    size_t eq_pos = trimmed.find('=');
    if (eq_pos != std::string::npos) {
      std::string lhs = Trim(trimmed.substr(0, eq_pos));
      std::string rhs = Trim(trimmed.substr(eq_pos + 1));
      if (!lhs.empty() && !rhs.empty() && IsIdentStart(lhs[0])) {
        bool valid = true;
        for (char c : lhs) {
          if (!IsIdentChar(c)) {
            valid = false;
            break;
          }
        }
        if (valid) {
          auto resolved = ResolveSimpleAddressExpr(
              rhs, *define_addresses, *constant_addresses, *label_addresses);
          if (resolved.has_value()) {
            (*constant_addresses)[lhs] = resolved->address;
          }
          continue;
        }
      }
    }

    // `Name equ expr`
    size_t ws = trimmed.find_first_of(" \t");
    if (ws != std::string::npos) {
      std::string lhs = trimmed.substr(0, ws);
      std::string rest = Trim(trimmed.substr(ws + 1));
      if (!lhs.empty() && IsIdentStart(lhs[0]) && HasPrefixIgnoreCase(rest, "equ") &&
          rest.size() > 3 && std::isspace(static_cast<unsigned char>(rest[3]))) {
        bool valid = true;
        for (char c : lhs) {
          if (!IsIdentChar(c)) {
            valid = false;
            break;
          }
        }
        if (valid) {
          std::string rhs = Trim(rest.substr(3));
          auto resolved = ResolveSimpleAddressExpr(
              rhs, *define_addresses, *constant_addresses, *label_addresses);
          if (resolved.has_value()) {
            (*constant_addresses)[lhs] = resolved->address;
          }
        }
      }
    }
  }
}

std::optional<std::string> ReadFileOrMemory(
    const fs::path& path,
    const std::unordered_map<std::string, std::string>* memory_files) {
  if (memory_files) {
    auto it = memory_files->find(path.string());
    if (it != memory_files->end()) return it->second;
    std::string norm = NormalizePath(path).string();
    auto it2 = memory_files->find(norm);
    if (it2 != memory_files->end()) return it2->second;
  }
  std::ifstream f(path);
  if (!f.is_open()) return std::nullopt;
  std::stringstream buf;
  buf << f.rdbuf();
  return buf.str();
}

void ScanIncludedSymbolDefinitions(
    const std::string& text,
    const fs::path& current_file,
    const std::vector<std::string>& base_include_paths,
    const std::unordered_map<std::string, std::string>* memory_files,
    int depth,
    std::unordered_set<std::string>* visited,
    std::unordered_map<std::string, uint32_t>* define_addresses,
    std::unordered_map<std::string, uint32_t>* constant_addresses,
    std::unordered_map<std::string, uint32_t>* label_addresses) {
  if (depth > kMaxIncludeScanDepth) return;

  fs::path base_dir = current_file.empty() ? fs::path() : current_file.parent_path();
  std::vector<std::string> include_paths = base_include_paths;

  std::istringstream ss(text);
  std::string line;
  while (std::getline(ss, line)) {
    std::string trimmed = Trim(StripCommentRespectingQuotes(line));
    if (trimmed.empty()) continue;

    std::string incdir_raw;
    if (ParseIncdirDirective(trimmed, &incdir_raw)) {
      auto resolved_dir = ResolveIncdirPath(incdir_raw, base_dir);
      if (resolved_dir.has_value() &&
          std::find(include_paths.begin(), include_paths.end(), *resolved_dir) ==
              include_paths.end()) {
        include_paths.push_back(*resolved_dir);
      }
      continue;
    }

    std::string inc_raw;
    if (!ParseIncludeDirective(trimmed, &inc_raw)) continue;

    fs::path resolved;
    bool found = ResolveIncludePath(inc_raw, base_dir, include_paths, &resolved);
    if (!found && memory_files && !base_dir.empty()) {
      fs::path candidate = (base_dir / inc_raw).lexically_normal();
      if (memory_files->count(candidate.string()) ||
          memory_files->count(NormalizePath(candidate).string())) {
        resolved = candidate;
        found = true;
      }
    }
    if (!found) continue;

    std::string key = NormalizePath(resolved).string();
    if (!visited->insert(key).second) continue;

    auto content = ReadFileOrMemory(resolved, memory_files);
    if (!content.has_value()) continue;

    ScanIncludedSymbolDefinitions(*content, resolved, include_paths, memory_files, depth + 1,
                                  visited, define_addresses, constant_addresses, label_addresses);
    ExtractSymbolDefinitionsFromText(*content, define_addresses, constant_addresses,
                                     label_addresses);
  }
}

bool IsBranchMnemonic(std::string_view upper_op) {
  return upper_op == "BNE" || upper_op == "BEQ" || upper_op == "BCC" || upper_op == "BCS" ||
         upper_op == "BMI" || upper_op == "BPL" || upper_op == "BVC" || upper_op == "BVS" ||
         upper_op == "BRA" || upper_op == "BRL";
}

bool IsWramHazardMnemonic(std::string_view upper_op) {
  return upper_op == "LDA" || upper_op == "STA" || upper_op == "CMP" || upper_op == "ADC" ||
         upper_op == "SBC" || upper_op == "ORA" || upper_op == "AND" || upper_op == "EOR" ||
         upper_op == "STZ" || upper_op == "INC" || upper_op == "DEC" || upper_op == "BIT" ||
         upper_op == "LDX" || upper_op == "LDY" || upper_op == "STX" || upper_op == "STY";
}

bool OpcodeSupportsLongMode(std::string_view upper_op) {
  return upper_op == "LDA" || upper_op == "STA" || upper_op == "CMP" || upper_op == "ADC" ||
         upper_op == "SBC" || upper_op == "ORA" || upper_op == "AND" || upper_op == "EOR";
}

bool IsParenthesizedIndexedHazardMnemonic(std::string_view upper_op) {
  return IsWramHazardMnemonic(upper_op) || upper_op == "ASL" || upper_op == "LSR" ||
         upper_op == "ROL" || upper_op == "ROR" || upper_op == "TSB" || upper_op == "TRB" ||
         upper_op == "CPX" || upper_op == "CPY" || upper_op == "JMP" || upper_op == "JSR" ||
         upper_op == "JML" || upper_op == "JSL";
}

// Check if `operand` has the outer-parenthesized `(...), X` shape (matching W65816_yy_x_does_not_exist).
// Does NOT match `($00, X)` (comma inside parens), `($00), Y` (indexed by Y), `JMP ($xxxx, X)`,
// or `(!Bank)*$10000, X` (outer paren closes before `*$10000`).
bool IsOuterParenthesizedIndexedX(std::string_view operand) {
  std::string s = Trim(operand);
  if (s.size() < 4 || s.front() != '(') return false;

  int depth = 0;
  bool in_double = false;
  bool in_single = false;
  bool escape = false;
  size_t close_pos = std::string::npos;

  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (escape) {
      escape = false;
      continue;
    }
    if ((in_double || in_single) && c == '\\') {
      escape = true;
      continue;
    }
    if (!in_single && c == '"') {
      in_double = !in_double;
      continue;
    }
    if (!in_double && c == '\'') {
      in_single = !in_single;
      continue;
    }
    if (in_double || in_single) continue;

    if (c == '(') {
      ++depth;
    } else if (c == ')') {
      --depth;
      if (depth == 0) {
        close_pos = i;
        break;
      }
    }
  }

  if (close_pos == std::string::npos || close_pos <= 1) return false;

  // Check what follows the matching `)`: must be `, X` (case-insensitive, whitespace allowed).
  std::string tail = Trim(std::string_view(s).substr(close_pos + 1));
  if (tail.empty() || tail[0] != ',') return false;
  std::string index_reg = Trim(std::string_view(tail).substr(1));
  return index_reg.size() == 1 && (index_reg[0] == 'X' || index_reg[0] == 'x');
}

struct StrippedIndex {
  std::string base_operand;
  char index_reg = '\0';  // 'X', 'Y', 'S', or '\0'
};

// Strip a trailing top-level `, X`, `, Y`, or `, S` index suffix from an operand.
StrippedIndex StripTrailingIndex(std::string_view operand) {
  std::string s = Trim(operand);
  int paren_depth = 0;
  int bracket_depth = 0;
  bool in_double = false;
  bool in_single = false;
  bool escape = false;
  size_t last_top_comma = std::string::npos;

  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (escape) {
      escape = false;
      continue;
    }
    if ((in_double || in_single) && c == '\\') {
      escape = true;
      continue;
    }
    if (!in_single && c == '"') {
      in_double = !in_double;
      continue;
    }
    if (!in_double && c == '\'') {
      in_single = !in_single;
      continue;
    }
    if (in_double || in_single) continue;

    if (c == '(') ++paren_depth;
    else if (c == ')' && paren_depth > 0) --paren_depth;
    else if (c == '[') ++bracket_depth;
    else if (c == ']' && bracket_depth > 0) --bracket_depth;
    else if (c == ',' && paren_depth == 0 && bracket_depth == 0) {
      last_top_comma = i;
    }
  }

  if (last_top_comma != std::string::npos) {
    std::string reg = Trim(std::string_view(s).substr(last_top_comma + 1));
    if (reg.size() == 1) {
      char u = static_cast<char>(std::toupper(static_cast<unsigned char>(reg[0])));
      if (u == 'X' || u == 'Y' || u == 'S') {
        return {Trim(std::string_view(s).substr(0, last_top_comma)), u};
      }
    }
  }
  return {s, '\0'};
}

bool IsAnonymousLabelToken(std::string_view token) {
  if (token.empty()) return false;
  char first = token[0];
  if (first != '+' && first != '-') return false;
  for (char c : token) {
    if (c != first) return false;
  }
  return true;
}

std::string FormatAddr24(uint32_t addr) {
  return "$" + ToHexString(addr & 0xFFFFFFu, 6);
}

std::string FormatBank(uint32_t addr) {
  return "$" + ToHexString((addr >> 16) & 0xFFu, 2);
}

}  // namespace

HazardOptions BuildHazardOptions(
    const std::vector<z3dk::Define>& defines,
    const std::vector<z3dk::Label>& labels,
    const std::vector<std::string>& include_paths,
    const std::unordered_map<std::string, std::string>* memory_files) {
  HazardOptions opts;
  opts.include_paths = include_paths;
  opts.memory_files = memory_files;

  for (const auto& label : labels) {
    if (!label.name.empty()) {
      opts.label_addresses[label.name] = label.address;
    }
  }

  // First pass: direct literal defines.
  for (const auto& def : defines) {
    if (def.name.empty() || def.value.empty()) continue;
    auto lit = ParseUnsignedLiteral(def.value);
    if (lit.has_value()) {
      opts.define_addresses[def.name] = lit->value;
    }
  }

  // Second pass: defines referencing other defines or simple offsets.
  for (const auto& def : defines) {
    if (def.name.empty() || def.value.empty()) continue;
    if (opts.define_addresses.count(def.name)) continue;
    auto resolved = ResolveSimpleAddressExpr(
        def.value, opts.define_addresses, opts.constant_addresses, opts.label_addresses);
    if (resolved.has_value()) {
      opts.define_addresses[def.name] = resolved->address;
    }
  }

  return opts;
}

std::vector<z3dk::Diagnostic> DiagnoseSourceHazards(
    const std::string& text,
    const std::string& filename,
    const HazardOptions& options) {
  std::vector<z3dk::Diagnostic> diags;

  auto define_addresses = options.define_addresses;
  auto constant_addresses = options.constant_addresses;
  auto label_addresses = options.label_addresses;

  // Resolve definitions from included files first, then overlay local definitions from `text`.
  if (!filename.empty() || !options.include_paths.empty()) {
    std::unordered_set<std::string> visited;
    fs::path cur_path = filename.empty() ? fs::path() : fs::path(filename);
    if (!cur_path.empty()) {
      visited.insert(NormalizePath(cur_path).string());
    }
    ScanIncludedSymbolDefinitions(text, cur_path, options.include_paths, options.memory_files, 0,
                                  &visited, &define_addresses, &constant_addresses,
                                  &label_addresses);
  }
  ExtractSymbolDefinitionsFromText(text, &define_addresses, &constant_addresses, &label_addresses);

  size_t line_start = 0;
  int line_number = 1;  // 1-indexed matching z3dk::Diagnostic

  while (line_start <= text.size()) {
    size_t line_end = text.find('\n', line_start);
    if (line_end == std::string::npos) {
      line_end = text.size();
    }
    std::string_view raw_line(text.data() + line_start, line_end - line_start);
    if (!raw_line.empty() && raw_line.back() == '\r') {
      raw_line.remove_suffix(1);
    }

    std::string code = StripCommentRespectingQuotes(raw_line);
    auto segments = SplitStatements(code);

    for (const auto& seg : segments) {
      size_t pos = 0;
      const std::string& s = seg.text;
      while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) {
        ++pos;
      }
      if (pos >= s.size()) continue;

      // Read first token; if it's an anonymous label (`+`, `-`, `++`, `--`), skip it.
      size_t tok_start = pos;
      while (pos < s.size() && !std::isspace(static_cast<unsigned char>(s[pos]))) {
        ++pos;
      }
      std::string_view first_tok(s.data() + tok_start, pos - tok_start);
      if (IsAnonymousLabelToken(first_tok)) {
        while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) {
          ++pos;
        }
        if (pos >= s.size()) continue;
        tok_start = pos;
        while (pos < s.size() && !std::isspace(static_cast<unsigned char>(s[pos]))) {
          ++pos;
        }
        first_tok = std::string_view(s.data() + tok_start, pos - tok_start);
      }

      // Skip whitespace between mnemonic and operand.
      size_t op_col_1based = seg.start_col + tok_start + 1;
      while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) {
        ++pos;
      }
      if (pos >= s.size()) continue;

      std::string operand = Trim(std::string_view(s).substr(pos));
      if (operand.empty()) continue;

      // Skip assignments (`FOO = ...`, `FOO := ...`, `FOO equ ...`).
      if (operand[0] == '=' || operand.rfind(":=", 0) == 0 || operand.rfind("?=", 0) == 0 ||
          (HasPrefixIgnoreCase(operand, "equ") && operand.size() > 3 &&
           std::isspace(static_cast<unsigned char>(operand[3])))) {
        continue;
      }

      // Split mnemonic and optional width/mode suffix (e.g. `LDA.w`, `BNE.a`).
      std::string_view base_tok = first_tok;
      char modifier = '\0';
      size_t dot = first_tok.find('.');
      if (dot != std::string_view::npos) {
        if (dot == 0 || dot + 2 != first_tok.size()) {
          // Local label (`.loop`) or multi-char dotted identifier — not an opcode.
          continue;
        }
        base_tok = first_tok.substr(0, dot);
        modifier = static_cast<char>(std::tolower(static_cast<unsigned char>(first_tok[dot + 1])));
      }

      // Opcode mnemonics are strictly 3 ASCII letters.
      if (base_tok.size() != 3 ||
          !std::isalpha(static_cast<unsigned char>(base_tok[0])) ||
          !std::isalpha(static_cast<unsigned char>(base_tok[1])) ||
          !std::isalpha(static_cast<unsigned char>(base_tok[2]))) {
        continue;
      }

      std::string upper_op = ToUpperAscii(base_tok);

      // -----------------------------------------------------------------------
      // Rule (c): Literal-address branch error before assembly
      // Matches z3asm's Ebranch_literal_address for BNE/BEQ/BCC/BCS/BMI/BPL/BVC/BVS/BRA/BRL.
      // -----------------------------------------------------------------------
      if (IsBranchMnemonic(upper_op)) {
        if (modifier == '\0') {
          auto lit = ParseUnsignedLiteral(operand);
          if (lit.has_value()) {
            bool is_multi_byte =
                (lit->is_hex && lit->hex_digits >= 3) || (!lit->is_hex && lit->value > 0xFFu);
            if (is_multi_byte) {
              z3dk::Diagnostic d;
              d.severity = z3dk::DiagnosticSeverity::kError;
              d.message =
                  "Ebranch_literal_address: Relative branch cannot take literal address '" +
                  operand + "' without a label or explicit .a/.r modifier.";
              d.filename = filename;
              d.line = line_number;
              d.column = static_cast<int>(op_col_1based);
              diags.push_back(std::move(d));
            }
          }
        }
        continue;
      }

      // Immediate mode (`#...`) is never a memory addressing hazard.
      if (operand[0] == '#') {
        continue;
      }

      // -----------------------------------------------------------------------
      // Rule (b): Parenthesized addressing-mode typo (`OP[.l] (expr), X`)
      // Matches W65816_yy_x_does_not_exist hazard.
      // -----------------------------------------------------------------------
      if (IsParenthesizedIndexedHazardMnemonic(upper_op) &&
          IsOuterParenthesizedIndexedX(operand)) {
        z3dk::Diagnostic d;
        d.severity = z3dk::DiagnosticSeverity::kWarning;
        d.message =
            "Parenthesized addressing mode '(expr), X' does not exist on 65816 "
            "(W65816_yy_x_does_not_exist): remove outer parentheses or rewrite without wrapping "
            "the full operand (e.g. '(!Bank)*$10000, X'); if indexed-indirect was intended, "
            "write '(dp, X)'.";
        d.filename = filename;
        d.line = line_number;
        d.column = static_cast<int>(op_col_1based);
        diags.push_back(std::move(d));
        continue;
      }

      // -----------------------------------------------------------------------
      // Rule (a): Implicit WRAM / long-bank hazards
      // -----------------------------------------------------------------------
      if (!IsWramHazardMnemonic(upper_op)) {
        continue;
      }

      // Skip indirect (`(...)`, `[...]`) and stack-relative (`, S`) addressing modes.
      if (operand[0] == '(' || operand[0] == '[') {
        continue;
      }

      StrippedIndex stripped = StripTrailingIndex(operand);
      if (stripped.index_reg == 'S') {
        continue;
      }

      auto resolved = ResolveSimpleAddressExpr(
          stripped.base_operand, define_addresses, constant_addresses, label_addresses);
      if (!resolved.has_value()) {
        continue;
      }

      const uint32_t addr = resolved->address;
      const uint8_t bank = static_cast<uint8_t>((addr >> 16) & 0xFFu);
      const bool is_wram_7e = (bank == 0x7Eu);
      const bool is_wram_7f = (bank == 0x7Fu);
      const bool is_high_wram = (addr >= 0x7E2000u && addr <= 0x7EFFFFu) ||
                                (addr >= 0x7F0000u && addr <= 0x7FFFFFu);
      const bool is_24bit = (addr >= 0x010000u);
      const bool supports_long = OpcodeSupportsLongMode(upper_op) && stripped.index_reg != 'Y';

      // Case (a)(i): Explicit `.w` forced on `$7E`/`$7F` or `>= $010000` 24-bit constant/symbol.
      if (modifier == 'w' && is_24bit) {
        // For assembler-resolved code/data labels (not explicit constants/defines/literals),
        // only flag WRAM banks `$7E`/`$7F` to avoid false positives on bank-local ROM tables.
        if (resolved->is_label_only && !is_wram_7e && !is_wram_7f) {
          continue;
        }

        std::string target_desc = resolved->is_literal
                                      ? FormatAddr24(addr)
                                      : (resolved->display_symbol + " (" + FormatAddr24(addr) + ")");
        std::string suggestion =
            supports_long
                ? ("Use '" + upper_op + ".l' for 24-bit long addressing.")
                : ("'" + upper_op + "' has no 24-bit long mode here; ensure DBR=" +
                   FormatBank(addr) + " or use LDA.l/STA.l.");

        z3dk::Diagnostic d;
        d.severity = z3dk::DiagnosticSeverity::kWarning;
        if (is_wram_7f) {
          d.message = "Implicit bank hazard: '" + upper_op + ".w' on bank $7F address " +
                      target_desc +
                      " truncates the bank byte (bank $7F is never mirrored in $0000..$1FFF). " +
                      suggestion;
        } else if (is_high_wram) {
          d.message = "Implicit bank hazard: '" + upper_op + ".w' on high WRAM address " +
                      target_desc +
                      " truncates bank $7E ($7E2000..$7EFFFF is not mirrored in $0000..$1FFF; "
                      "relies on DBR=$7E). " +
                      suggestion;
        } else if (is_wram_7e) {
          d.message = "Implicit bank hazard: '" + upper_op + ".w' on 24-bit WRAM address " +
                      target_desc +
                      " truncates bank $7E (relies on low-WRAM mirror $0000..$1FFF / DBR). " +
                      suggestion;
        } else {
          d.message = "Implicit bank hazard: '" + upper_op + ".w' on 24-bit address " +
                      target_desc + " truncates bank " + FormatBank(addr) +
                      " and relies on DBR. " + suggestion;
        }
        d.filename = filename;
        d.line = line_number;
        d.column = static_cast<int>(op_col_1based);
        diags.push_back(std::move(d));
        continue;
      }

      // Case (a)(ii): Bare access (without explicit `.l`) to high WRAM `$7E2000..$7EFFFF` or
      // `$7F0000..$7FFFFF`.
      if (modifier == '\0' && is_high_wram) {
        std::string target_desc = resolved->is_literal
                                      ? FormatAddr24(addr)
                                      : (resolved->display_symbol + " (" + FormatAddr24(addr) + ")");
        std::string bank_note =
            is_wram_7f ? "bank $7F is never mirrored in $0000..$1FFF"
                       : "high WRAM $7E2000..$7EFFFF is not mirrored in $0000..$1FFF";
        std::string suggestion =
            supports_long
                ? ("Use explicit '" + upper_op + ".l' for 24-bit long addressing.")
                : ("'" + upper_op + (stripped.index_reg == 'Y' ? " ..., Y" : "") +
                   "' has no 24-bit long addressing mode and will rely on DBR=" +
                   FormatBank(addr) + "; use LDA.l/STA.l or set DBR explicitly.");

        z3dk::Diagnostic d;
        d.severity = z3dk::DiagnosticSeverity::kWarning;
        d.message = "Implicit WRAM bank hazard: bare '" + upper_op + "' access to " +
                    target_desc + " without '.l' (" + bank_note + "). " + suggestion;
        d.filename = filename;
        d.line = line_number;
        d.column = static_cast<int>(op_col_1based);
        diags.push_back(std::move(d));
      }
    }

    if (line_end == text.size()) break;
    line_start = line_end + 1;
    ++line_number;
  }

  return diags;
}

std::vector<z3dk::Diagnostic> MergeDiagnosticsWithHazards(
    const std::vector<z3dk::Diagnostic>& base_diagnostics,
    const std::vector<z3dk::Diagnostic>& hazard_diagnostics,
    bool replace_stale_branch_literals) {
  std::unordered_set<int> hazard_branch_lines;
  for (const auto& h : hazard_diagnostics) {
    if (h.message.find("Ebranch_literal_address") != std::string::npos) {
      hazard_branch_lines.insert(h.line);
    }
  }

  std::vector<z3dk::Diagnostic> merged;
  merged.reserve(base_diagnostics.size() + hazard_diagnostics.size());
  for (const auto& d : base_diagnostics) {
    bool is_branch_literal =
        d.message.find("Relative branch cannot take literal address") != std::string::npos ||
        d.message.find("Ebranch_literal_address") != std::string::npos;
    if (is_branch_literal) {
      if (replace_stale_branch_literals ||
          hazard_branch_lines.count(d.line) > 0 ||
          hazard_branch_lines.count(d.line + 1) > 0) {
        continue;
      }
    }
    merged.push_back(d);
  }

  for (const auto& h : hazard_diagnostics) {
    merged.push_back(h);
  }
  return merged;
}

}  // namespace z3lsp
