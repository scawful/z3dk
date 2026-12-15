#include "z3dk_core/lint.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "z3dk_core/emit.h"
#include "z3dk_core/opcode_table.h"

namespace z3dk {
namespace {

struct WidthState {
  int m_width = 1;
  int x_width = 1;
  bool m_known = true;
  bool x_known = true;
};

struct SourceIndex {
  std::unordered_map<int, std::string> files;
  std::vector<SourceMapEntry> entries;
};

SourceIndex BuildSourceIndex(const SourceMap& map) {
  SourceIndex index;
  for (const auto& file : map.files) {
    index.files[file.id] = file.path;
  }
  index.entries = map.entries;
  std::sort(index.entries.begin(), index.entries.end(),
            [](const SourceMapEntry& a, const SourceMapEntry& b) {
              if (a.address != b.address) {
                return a.address < b.address;
              }
              return a.line < b.line;
            });
  return index;
}

const SourceMapEntry* FindEntryRaw(const SourceIndex& index, uint32_t address) {
  if (index.entries.empty()) {
    return nullptr;
  }
  auto it = std::upper_bound(index.entries.begin(), index.entries.end(), address,
                             [](uint32_t addr, const SourceMapEntry& entry) {
                               return addr < entry.address;
                             });
  if (it == index.entries.begin()) {
    return nullptr;
  }
  --it;
  return &(*it);
}

// Written blocks can report the $80-$FF mirror of a bank while the source map
// holds the $00-$7F address (or the reverse). Prefer an entry in the same bank
// so diagnostics land on the instruction's own line.
const SourceMapEntry* FindEntry(const SourceIndex& index, uint32_t address) {
  const SourceMapEntry* entry = FindEntryRaw(index, address);
  if (entry && (entry->address >> 16) == (address >> 16)) {
    return entry;
  }
  uint32_t mirror = address ^ 0x800000;
  const SourceMapEntry* mirrored = FindEntryRaw(index, mirror);
  if (mirrored && (mirrored->address >> 16) == (mirror >> 16)) {
    return mirrored;
  }
  return entry;
}

void AddDiagnostic(LintResult* out, DiagnosticSeverity severity,
                   const std::string& message, uint32_t address,
                   const SourceIndex& sources) {
  Diagnostic diag;
  diag.severity = severity;
  diag.message = message;
  const SourceMapEntry* entry = FindEntry(sources, address);
  if (entry) {
    auto it = sources.files.find(entry->file_id);
    if (it != sources.files.end()) {
      diag.filename = it->second;
    }
    diag.line = entry->line;
    diag.column = 1;
  }
  out->diagnostics.push_back(std::move(diag));
}

bool IsOrgCollisionEnabled(const LintOptions& options) {
  return options.warn_org_collision;
}

bool IsPushMnemonic(std::string_view mn) {
  return mn == "PHA" || mn == "PHX" || mn == "PHY" ||
         mn == "PHB" || mn == "PHK" || mn == "PHP" || mn == "PHD";
}

bool IsPullMnemonic(std::string_view mn) {
  return mn == "PLA" || mn == "PLX" || mn == "PLY" ||
         mn == "PLB" || mn == "PLP" || mn == "PLD";
}

bool IsReturnMnemonic(std::string_view mn) {
  return mn == "RTS" || mn == "RTL" || mn == "RTI";
}

bool IsValueLoadPeaOrPer(const std::vector<uint8_t>& rom, int pc,
                         int blk_end_pc) {
  // Model immediate value/address loads (`PEA $xxxx` / `PER label` followed by
  // `PLB [: PLB]`, `PLD`, `PLA`, `PLX`, or `PLY`) while leaving synthetic
  // return-address pushes (`PEA .ret-1` / `PER .ret-1 : ... : JML/JMP/RTL`)
  // untracked.
  if (pc + 3 >= blk_end_pc) {
    return false;
  }
  uint8_t next_op = rom[pc + 3];
  return next_op == 0xAB ||  // PLB
         next_op == 0x2B ||  // PLD
         next_op == 0x68 ||  // PLA
         next_op == 0xFA ||  // PLX
         next_op == 0x7A;    // PLY
}

bool IsDataPushPei(const std::vector<uint8_t>& rom, int pc, int blk_end_pc) {
  // `PEI ($dp)` always pushes 2 bytes; skip synthetic jump/return trampolines.
  if (pc + 2 < blk_end_pc) {
    uint8_t next_op = rom[pc + 2];
    if (next_op == 0x5C || next_op == 0x4C ||
        next_op == 0x6B || next_op == 0x60) {
      return false;  // JML, JMP, RTL, RTS
    }
  }
  return true;
}

bool OpcodeWritesX(uint8_t op) {
  switch (op) {
    case 0xA6: case 0xAE: case 0xB6: case 0xBE:  // LDX non-imm
    case 0xAA: case 0xBA: case 0xBB: case 0xFA:  // TAX, TSX, TYX, PLX
    case 0x44: case 0x54:                        // MVP, MVN
    case 0x20: case 0x22: case 0xFC:             // JSR, JSL, JSR (abs,X)
      return true;
    default:
      return false;
  }
}

bool OpcodeWritesY(uint8_t op) {
  switch (op) {
    case 0xA4: case 0xAC: case 0xB4: case 0xBC:  // LDY non-imm
    case 0xA8: case 0x9B: case 0x7A:             // TAY, TXY, PLY
    case 0x44: case 0x54:                        // MVP, MVN
    case 0x20: case 0x22: case 0xFC:             // JSR, JSL, JSR (abs,X)
      return true;
    default:
      return false;
  }
}

bool InstructionPreservesNZ(uint8_t op) {
  switch (op) {
    case 0x81: case 0x83: case 0x85: case 0x87: case 0x8D: case 0x8F:
    case 0x91: case 0x92: case 0x93: case 0x95: case 0x97: case 0x99:
    case 0x9D: case 0x9F:  // STA
    case 0x86: case 0x8E: case 0x96:             // STX
    case 0x84: case 0x8C: case 0x94:             // STY
    case 0x64: case 0x74: case 0x9C: case 0x9E:  // STZ
    case 0x48: case 0xDA: case 0x5A: case 0x0B:  // PHA, PHX, PHY, PHD
    case 0x08: case 0x8B: case 0x4B:             // PHP, PHB, PHK
    case 0xF4: case 0xD4: case 0x62:             // PEA, PEI, PER
    case 0x18: case 0x38: case 0x58: case 0x78:  // CLC, SEC, CLI, SEI
    case 0xB8: case 0xD8: case 0xF8:             // CLV, CLD, SED
    case 0xEA: case 0x9A: case 0x1B: case 0xCB:  // NOP, TXS, TCS, WAI
      return true;
    default:
      return false;
  }
}

bool InstructionModifiesC(uint8_t op) {
  switch (op) {
    case 0x18: case 0x38:                        // CLC, SEC
    case 0x61: case 0x63: case 0x65: case 0x67: case 0x69: case 0x6D:
    case 0x6F: case 0x71: case 0x72: case 0x73: case 0x75: case 0x77:
    case 0x79: case 0x7D: case 0x7F:             // ADC
    case 0xE1: case 0xE3: case 0xE5: case 0xE7: case 0xE9: case 0xED:
    case 0xEF: case 0xF1: case 0xF2: case 0xF3: case 0xF5: case 0xF7:
    case 0xF9: case 0xFD: case 0xFF:             // SBC
    case 0xC1: case 0xC3: case 0xC5: case 0xC7: case 0xC9: case 0xCD:
    case 0xCF: case 0xD1: case 0xD2: case 0xD3: case 0xD5: case 0xD7:
    case 0xD9: case 0xDD: case 0xDF:             // CMP
    case 0xE0: case 0xE4: case 0xEC:             // CPX
    case 0xC0: case 0xC4: case 0xCC:             // CPY
    case 0x06: case 0x0A: case 0x0E: case 0x16: case 0x1E:  // ASL
    case 0x46: case 0x4A: case 0x4E: case 0x56: case 0x5E:  // LSR
    case 0x26: case 0x2A: case 0x2E: case 0x36: case 0x3E:  // ROL
    case 0x66: case 0x6A: case 0x6E: case 0x76: case 0x7E:  // ROR
    case 0xC2: case 0xE2: case 0x28: case 0xFB:  // REP, SEP, PLP, XCE
      return true;
    default:
      return false;
  }
}

bool IsHookAddress(const std::vector<Hook>& hooks, uint32_t address) {
  // hooks.json uses the org address ($00 bank); written blocks use the
  // FastROM mirror ($80 bank). Compare without the mirror bit.
  address &= 0x7FFFFF;
  for (const auto& hook : hooks) {
    uint32_t start = hook.address & 0x7FFFFF;
    if (address >= start && address < start + std::max(1, hook.size)) {
      return true;
    }
  }
  return false;
}

// Per-routine M/X exit summary bitmask (relative to routine entry).
constexpr uint8_t kOutcomeNone = 0x00;
constexpr uint8_t kOutcomePreserved = 0x01;
constexpr uint8_t kOutcomeSet8 = 0x02;
constexpr uint8_t kOutcomeSet16 = 0x04;
constexpr uint8_t kOutcomeUnknown = 0x08;

struct RoutineMxSummary {
  uint8_t m_outcomes = kOutcomeNone;
  uint8_t x_outcomes = kOutcomeNone;
};

uint8_t NormalizeOutcome(uint8_t mask) {
  if ((mask & kOutcomeUnknown) != 0 ||
      ((mask & kOutcomeSet8) != 0 && (mask & kOutcomeSet16) != 0)) {
    return kOutcomeUnknown;
  }
  return static_cast<uint8_t>(
      mask & (kOutcomePreserved | kOutcomeSet8 | kOutcomeSet16));
}

// kOutcomeNone (unseen/external callee) and kOutcomePreserved have identical
// call-site behavior; normalize both when checking whether a routine's
// observable call-site effect changed.
uint8_t NormalizeForEffect(uint8_t mask) {
  uint8_t norm = NormalizeOutcome(mask);
  return norm == kOutcomeNone ? kOutcomePreserved : norm;
}

bool SummaryEffectChanged(const RoutineMxSummary& before,
                          const RoutineMxSummary& after) {
  return NormalizeForEffect(before.m_outcomes) !=
             NormalizeForEffect(after.m_outcomes) ||
         NormalizeForEffect(before.x_outcomes) !=
             NormalizeForEffect(after.x_outcomes);
}

// True when the routine's own return paths were seen and all agree
// (preserved, set 8 or set 16). A hook-site contract forwarded to a shared
// target must not override this for callers in other width contexts.
bool OutcomeIsDefinite(uint8_t mask) {
  uint8_t norm = NormalizeOutcome(mask);
  return norm == kOutcomePreserved || norm == kOutcomeSet8 ||
         norm == kOutcomeSet16;
}

uint8_t JoinOutcomes(uint8_t a, uint8_t b) {
  return NormalizeOutcome(static_cast<uint8_t>(a | b));
}

uint8_t ComposeOutcomes(uint8_t first, uint8_t second) {
  second = NormalizeOutcome(second);
  if (second == kOutcomeNone || second == kOutcomePreserved) {
    return NormalizeOutcome(first);
  }
  if (second == kOutcomeUnknown) {
    return kOutcomeUnknown;
  }
  uint8_t out = kOutcomeNone;
  if ((second & kOutcomePreserved) != 0) {
    out = static_cast<uint8_t>(out | first);
  }
  if ((second & kOutcomeSet8) != 0) {
    out = static_cast<uint8_t>(out | kOutcomeSet8);
  }
  if ((second & kOutcomeSet16) != 0) {
    out = static_cast<uint8_t>(out | kOutcomeSet16);
  }
  return NormalizeOutcome(out);
}

void ApplyFlagSummary(uint8_t summary_outcome, int* width, bool* known,
                      bool* is_explicit, uint8_t* path_outcomes) {
  uint8_t eff = NormalizeOutcome(summary_outcome);
  if (eff == kOutcomeNone || eff == kOutcomePreserved) {
    return;
  }
  *path_outcomes = ComposeOutcomes(*path_outcomes, eff);
  if (eff == kOutcomeSet8) {
    *width = 1;
    *known = true;
    *is_explicit = true;
  } else if (eff == kOutcomeSet16) {
    *width = 2;
    *known = true;
    *is_explicit = true;
  } else if (eff == (kOutcomePreserved | kOutcomeSet8)) {
    if (!(*known && *width == 1)) {
      *known = false;
      *is_explicit = false;
    }
  } else if (eff == (kOutcomePreserved | kOutcomeSet16)) {
    if (!(*known && *width == 2)) {
      *known = false;
      *is_explicit = false;
    }
  } else {
    *known = false;
    *is_explicit = false;
  }
}


// ---------------------------------------------------------------------------
// Peephole-rule helpers (unindexed-slot-table, forced-width-truncation,
// spawn-result-unchecked). These rules decode bytes for the operand and
// addressing mode, then read the source line to confirm the instruction is
// code (not data or a mis-decoded width) and to honour suppressions.
// ---------------------------------------------------------------------------

constexpr const char* kRuleUnindexedSlotTable = "unindexed-slot-table";
constexpr const char* kRuleForcedWidth = "forced-width-truncation";
constexpr const char* kRuleSpawnUnchecked = "spawn-result-unchecked";

constexpr const char* kRulePoofGuard = "poof-guard-missing";
constexpr const char* kRuleCrossFilePushPc = "cross-file-pushpc-pullpc";

class SourceText {
 public:
  explicit SourceText(const std::vector<MemoryFile>& overrides) {
    for (const auto& file : overrides) {
      Store(file.path, file.contents);
    }
  }

  // 1-based line; returns nullptr when the file or line is unavailable.
  const std::string* Line(const std::string& path, int line) {
    if (path.empty() || line <= 0) {
      return nullptr;
    }
    auto it = cache_.find(path);
    if (it == cache_.end()) {
      std::ifstream in(path, std::ios::binary);
      std::string contents;
      if (in.is_open()) {
        std::ostringstream ss;
        ss << in.rdbuf();
        contents = ss.str();
      }
      it = Store(path, contents);
    }
    const auto& lines = it->second;
    if (static_cast<size_t>(line) > lines.size()) {
      return nullptr;
    }
    return &lines[static_cast<size_t>(line) - 1];
  }

  // Every line of `path`, loading overrides or disk. Empty when unavailable.
  const std::vector<std::string>& Lines(const std::string& path) {
    static const std::vector<std::string> kEmpty;
    if (path.empty()) {
      return kEmpty;
    }
    Line(path, 1);
    auto it = cache_.find(path);
    if (it == cache_.end()) {
      return kEmpty;
    }
    return it->second;
  }

 private:
  std::unordered_map<std::string, std::vector<std::string>>::iterator Store(
      const std::string& path, const std::string& contents) {
    std::vector<std::string> lines;
    std::string current;
    for (char c : contents) {
      if (c == '\n') {
        if (!current.empty() && current.back() == '\r') {
          current.pop_back();
        }
        lines.push_back(std::move(current));
        current.clear();
      } else {
        current.push_back(c);
      }
    }
    if (!current.empty()) {
      lines.push_back(std::move(current));
    }
    return cache_.insert_or_assign(path, std::move(lines)).first;
  }

  std::unordered_map<std::string, std::vector<std::string>> cache_;
};

std::string ToUpper(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return out;
}

// Splits a source line into code and comment at the first ';' outside quotes.
void SplitComment(const std::string& line, std::string* code,
                  std::string* comment) {
  bool in_double = false;
  bool in_single = false;
  for (size_t i = 0; i < line.size(); ++i) {
    char c = line[i];
    if (c == '"' && !in_single) {
      in_double = !in_double;
    } else if (c == '\'' && !in_double) {
      in_single = !in_single;
    } else if (c == ';' && !in_double && !in_single) {
      if (code) *code = line.substr(0, i);
      if (comment) *comment = line.substr(i + 1);
      return;
    }
  }
  if (code) *code = line;
  if (comment) comment->clear();
}

// `; lint: allow <rule>` on the line suppresses that rule. The K3 spec name
// `spawn-unchecked` is accepted as an alias for spawn-result-unchecked.
bool IsSuppressed(const std::string& comment, std::string_view rule) {
  auto pos = comment.find("lint:");
  if (pos == std::string::npos) {
    return false;
  }
  std::string rest = comment.substr(pos + 5);
  auto allow = rest.find("allow");
  if (allow == std::string::npos) {
    return false;
  }
  rest = rest.substr(allow + 5);
  if (rest.find(rule) != std::string::npos) {
    return true;
  }
  if (rule == kRuleSpawnUnchecked &&
      rest.find("spawn-unchecked") != std::string::npos) {
    return true;
  }
  return false;
}

bool IsIdentChar(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

// True when `code` contains `mnemonic` as an instruction token (e.g. "STA",
// "sta.w", "STA.l"), which tells us the decoded bytes come from code.
bool LineHasMnemonic(const std::string& code, std::string_view mnemonic) {
  std::string upper = ToUpper(code);
  size_t pos = 0;
  while ((pos = upper.find(mnemonic, pos)) != std::string::npos) {
    bool left_ok = pos == 0 || !IsIdentChar(upper[pos - 1]);
    size_t after = pos + mnemonic.size();
    bool right_ok = after >= upper.size() || upper[after] == '.' ||
                    std::isspace(static_cast<unsigned char>(upper[after])) ||
                    upper[after] == ':';
    if (left_ok && right_ok) {
      return true;
    }
    pos = after;
  }
  return false;
}

bool InRanges(const std::vector<MemoryRange>& ranges, uint32_t address) {
  for (const auto& range : ranges) {
    if (address >= range.start && address < range.end) {
      return true;
    }
  }
  return false;
}

bool IsTableAccessMnemonic(std::string_view mn) {
  return mn != "JMP" && mn != "JML" && mn != "JSR" && mn != "JSL" &&
         mn != "PEA" && mn != "PEI";
}

bool IsYIndexedMode(AddrMode mode) {
  return mode == AddrMode::kAbsoluteY || mode == AddrMode::kDirectPageY ||
         mode == AddrMode::kDirectPageIndirectIndexedY ||
         mode == AddrMode::kDirectPageIndirectLongY ||
         mode == AddrMode::kStackRelativeIndirectY;
}

bool IsStoreMnemonic(std::string_view mn) {
  return mn == "STA" || mn == "STX" || mn == "STY" || mn == "STZ";
}

bool IsBranchMnemonic(std::string_view mn) {
  return mn == "BRA" || mn == "BRL" || mn == "BEQ" || mn == "BNE" ||
         mn == "BCC" || mn == "BCS" || mn == "BMI" || mn == "BPL" ||
         mn == "BVC" || mn == "BVS" || mn == "PER";
}

bool IsKnownMnemonic(std::string_view upper) {
  static const std::set<std::string, std::less<>> kMnemonics = [] {
    std::set<std::string, std::less<>> out;
    for (int op = 0; op < 256; ++op) {
      out.insert(GetOpcodeInfo(static_cast<uint8_t>(op)).mnemonic);
    }
    return out;
  }();
  return kMnemonics.find(upper) != kMnemonics.end();
}

// Splits code on ':' statement separators outside quotes ("A : B").
std::vector<std::string> SplitStatements(const std::string& code) {
  std::vector<std::string> out;
  std::string current;
  bool in_double = false;
  bool in_single = false;
  for (char c : code) {
    if (c == '"' && !in_single) in_double = !in_double;
    if (c == '\'' && !in_double) in_single = !in_single;
    if (c == ':' && !in_double && !in_single) {
      out.push_back(current);
      current.clear();
      continue;
    }
    current.push_back(c);
  }
  out.push_back(current);
  return out;
}

std::string TrimView(std::string_view text) {
  size_t start = 0;
  while (start < text.size() &&
         std::isspace(static_cast<unsigned char>(text[start]))) {
    ++start;
  }
  size_t end = text.size();
  while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
    --end;
  }
  return std::string(text.substr(start, end - start));
}

struct ForcedByteOperand {
  std::string mnemonic;
  std::string operand_text;  // symbol name or hex literal as written
  uint32_t value = 0;
};

// Finds `XXX.b <operand>` statements whose operand resolves above $FF.
std::vector<ForcedByteOperand> FindForcedByteTruncations(
    const std::string& code,
    const std::unordered_map<std::string, uint32_t>& label_values) {
  std::vector<ForcedByteOperand> out;
  for (const auto& raw : SplitStatements(code)) {
    std::string stmt = TrimView(raw);
    if (stmt.size() < 6 || stmt[3] != '.') {
      continue;
    }
    std::string mn = ToUpper(stmt.substr(0, 3));
    if (!IsKnownMnemonic(mn) || IsBranchMnemonic(mn)) {
      continue;
    }
    if (stmt[4] != 'b' && stmt[4] != 'B') {
      continue;
    }
    if (stmt.size() > 5 && !std::isspace(static_cast<unsigned char>(stmt[5]))) {
      continue;
    }
    std::string operand = TrimView(std::string_view(stmt).substr(5));
    if (operand.empty() || operand[0] == '#') {
      continue;
    }
    size_t i = 0;
    while (i < operand.size() && (operand[i] == '(' || operand[i] == '[')) {
      ++i;
    }
    if (i >= operand.size()) {
      continue;
    }
    ForcedByteOperand hit;
    hit.mnemonic = mn;
    if (operand[i] == '$') {
      size_t j = i + 1;
      while (j < operand.size() &&
             std::isxdigit(static_cast<unsigned char>(operand[j]))) {
        ++j;
      }
      if (j == i + 1) {
        continue;
      }
      hit.operand_text = operand.substr(i, j - i);
      hit.value = static_cast<uint32_t>(
          std::strtoul(operand.substr(i + 1, j - i - 1).c_str(), nullptr, 16));
    } else if (std::isalpha(static_cast<unsigned char>(operand[i])) ||
               operand[i] == '_') {
      size_t j = i;
      while (j < operand.size() &&
             (IsIdentChar(operand[j]) || operand[j] == '.')) {
        ++j;
      }
      hit.operand_text = operand.substr(i, j - i);
      auto it = label_values.find(hit.operand_text);
      if (it == label_values.end()) {
        continue;
      }
      hit.value = it->second;
    } else {
      continue;  // defines (!foo), anonymous labels, expressions
    }
    // Low 16 bits above $FF cannot be a direct-page address (D = $0000);
    // $7E00xx-style long addresses stay valid.
    if ((hit.value & 0xFFFF) > 0xFF) {
      out.push_back(std::move(hit));
    }
  }
  return out;
}

struct SourceLineRef {
  std::string path;
  int line = 0;
};

std::optional<SourceLineRef> LineForAddress(const SourceIndex& index,
                                            uint32_t address) {
  const SourceMapEntry* entry = FindEntry(index, address);
  if (!entry) {
    return std::nullopt;
  }
  auto it = index.files.find(entry->file_id);
  if (it == index.files.end()) {
    return std::nullopt;
  }
  return SourceLineRef{it->second, entry->line};
}

// Source line text (code part / comment part) for the instruction at
// `address`. Returns false when the source is unavailable.
bool CodeAndCommentAt(const SourceIndex& index, SourceText* text,
                      uint32_t address, std::string* code,
                      std::string* comment) {
  auto ref = LineForAddress(index, address);
  if (!ref) {
    return false;
  }
  const std::string* line = text->Line(ref->path, ref->line);
  if (!line) {
    return false;
  }
  SplitComment(*line, code, comment);
  return true;
}

void AddRuleDiagnostic(LintResult* out, const char* rule,
                       const std::string& message, uint32_t address,
                       const SourceIndex& sources) {
  AddDiagnostic(out, DiagnosticSeverity::kWarning,
                std::string("[") + rule + "] " + message, address, sources);
}

void AddFileRuleDiagnostic(LintResult* out, const char* rule,
                           const std::string& message, const std::string& path,
                           int line) {
  Diagnostic diag;
  diag.severity = DiagnosticSeverity::kWarning;
  diag.message = std::string("[") + rule + "] " + message;
  diag.filename = path;
  diag.line = line;
  diag.column = 1;
  out->diagnostics.push_back(std::move(diag));
}

bool StatementStartsWith(const std::string& upper, std::string_view mnemonic) {
  if (upper.size() < mnemonic.size() ||
      upper.compare(0, mnemonic.size(), mnemonic) != 0) {
    return false;
  }
  if (upper.size() == mnemonic.size()) {
    return true;
  }
  char next = upper[mnemonic.size()];
  return next == '.' || std::isspace(static_cast<unsigned char>(next));
}

// A column-0 style label (`Name:`), not a local `.name` or `+`/`-` label.
bool ParseGlobalLabel(const std::string& code, std::string* name,
                      std::string* trailing) {
  std::string trimmed = TrimView(code);
  if (trimmed.empty() || trimmed[0] == '.' || trimmed[0] == '+' ||
      trimmed[0] == '-') {
    return false;
  }
  if (!(std::isalpha(static_cast<unsigned char>(trimmed[0])) ||
        trimmed[0] == '_')) {
    return false;
  }
  size_t i = 0;
  while (i < trimmed.size() && IsIdentChar(trimmed[i])) {
    ++i;
  }
  if (i == 0 || i >= trimmed.size() || trimmed[i] != ':') {
    return false;
  }
  if (name) {
    *name = trimmed.substr(0, i);
  }
  if (trailing) {
    *trailing = TrimView(trimmed.substr(i + 1));
  }
  return true;
}

bool IsLongEntryName(const std::string& name) {
  return name.size() >= 5 && name.compare(name.size() - 5, 5, "_Long") == 0;
}

bool IsDrawStatement(const std::string& upper) {
  if (!(StatementStartsWith(upper, "JSR") ||
        StatementStartsWith(upper, "JSL"))) {
    return false;
  }
  return upper.find("DRAW") != std::string::npos;
}

bool IsCheckActiveStatement(const std::string& upper) {
  if (!(StatementStartsWith(upper, "JSR") ||
        StatementStartsWith(upper, "JSL"))) {
    return false;
  }
  return upper.find("SPRITE_CHECKACTIVE") != std::string::npos ||
         upper.find("SPRITE_CHECKIFACTIVE") != std::string::npos;
}

bool MentionsSprState(const std::string& upper) {
  auto pos = upper.find("SPRSTATE");
  if (pos == std::string::npos) {
    return false;
  }
  bool left = pos == 0 || !IsIdentChar(upper[pos - 1]);
  size_t after = pos + 8;
  bool right = after >= upper.size() || !IsIdentChar(upper[after]);
  return left && right;
}

bool IsCmp06Statement(const std::string& upper) {
  if (!StatementStartsWith(upper, "CMP")) {
    return false;
  }
  auto hash = upper.find('#');
  if (hash == std::string::npos) {
    return false;
  }
  size_t i = hash + 1;
  if (i < upper.size() && upper[i] == '$') {
    ++i;
  }
  if (i >= upper.size() ||
      !std::isxdigit(static_cast<unsigned char>(upper[i]))) {
    return false;
  }
  char* end = nullptr;
  unsigned long value = std::strtoul(upper.c_str() + i, &end, 16);
  return end != upper.c_str() + i && value == 0x06;
}

// Closest `!DeathAnimation = N` above this line, without crossing another
// `_Long` entry. 1 means the sprite opts out of the vanilla death poof.
int DeathAnimationBefore(const std::vector<std::string>& lines, int label_index) {
  for (int i = label_index - 1; i >= 0 && label_index - i <= 80; --i) {
    std::string code;
    std::string comment;
    SplitComment(lines[static_cast<size_t>(i)], &code, &comment);
    std::string name;
    if (ParseGlobalLabel(code, &name, nullptr) && IsLongEntryName(name)) {
      break;
    }
    std::string upper = ToUpper(code);
    auto pos = upper.find("!DEATHANIMATION");
    if (pos == std::string::npos) {
      continue;
    }
    auto eq = upper.find('=', pos);
    if (eq == std::string::npos) {
      continue;
    }
    std::string rest = TrimView(std::string_view(upper).substr(eq + 1));
    if (!rest.empty() && rest[0] == '$') {
      rest.erase(rest.begin());
    }
    if (rest.empty() || !std::isxdigit(static_cast<unsigned char>(rest[0]))) {
      continue;
    }
    char* end = nullptr;
    unsigned long value = std::strtoul(rest.c_str(), &end, 16);
    if (end == rest.c_str()) {
      continue;
    }
    return static_cast<int>(value);
  }
  return 0;
}

// K22: a sprite `_Long` entry that draws before Sprite_CheckActive, without
// `LDA SprState,X : CMP #$06`, covers the vanilla death poof.
void CheckPoofGuards(LintResult* out, const SourceIndex& sources,
                     SourceText* text) {
  std::set<std::string> seen;
  for (const auto& [id, path] : sources.files) {
    (void)id;
    if (path.empty() || !seen.insert(path).second) {
      continue;
    }
    const std::vector<std::string>& lines = text->Lines(path);
    for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
      std::string code;
      std::string comment;
      SplitComment(lines[static_cast<size_t>(i)], &code, &comment);
      std::string name;
      std::string trailing;
      if (!ParseGlobalLabel(code, &name, &trailing) || !IsLongEntryName(name)) {
        continue;
      }
      if (DeathAnimationBefore(lines, i) == 1) {
        continue;
      }
      struct Piece {
        std::string statement;
        std::string comment;
        int line = 0;
      };
      std::vector<Piece> pieces;
      auto add_line = [&](const std::string& line_code, const std::string& line_comment,
                          int line_no) {
        for (const auto& raw : SplitStatements(line_code)) {
          if (TrimView(raw).empty()) {
            continue;
          }
          pieces.push_back(Piece{raw, line_comment, line_no});
        }
      };
      add_line(trailing, comment, i + 1);
      for (int j = i + 1; j < static_cast<int>(lines.size()); ++j) {
        std::string next_code;
        std::string next_comment;
        SplitComment(lines[static_cast<size_t>(j)], &next_code, &next_comment);
        std::string next_name;
        if (ParseGlobalLabel(next_code, &next_name, nullptr)) {
          break;
        }
        add_line(next_code, next_comment, j + 1);
      }
      bool seen_state = false;
      bool guarded = false;
      int draw_line = 0;
      bool draw_suppressed = false;
      for (const auto& piece : pieces) {
        std::string upper = ToUpper(TrimView(piece.statement));
        if (IsCheckActiveStatement(upper)) {
          // Draw-only helpers never call CheckActive; the poof is skipped
          // only when a draw runs before the check that would play it.
          if (draw_line != 0 && !guarded && !draw_suppressed) {
            AddFileRuleDiagnostic(
                out, kRulePoofGuard,
                name + " draws before Sprite_CheckActive without "
                       "LDA SprState,X / CMP #$06, so the death poof is covered",
                path, draw_line);
          }
          break;
        }
        if (MentionsSprState(upper)) {
          seen_state = true;
        }
        if (seen_state && IsCmp06Statement(upper)) {
          guarded = true;
        }
        if (IsDrawStatement(upper) && !guarded && draw_line == 0) {
          draw_line = piece.line;
          draw_suppressed = IsSuppressed(piece.comment, kRulePoofGuard);
        }
      }
    }
  }
}

template <typename Fn>
void ForEachPushPull(const std::string& code, Fn fn) {
  bool in_double = false;
  bool in_single = false;
  for (size_t i = 0; i + 6 <= code.size(); ++i) {
    char c = code[i];
    if (c == '"' && !in_single) {
      in_double = !in_double;
      continue;
    }
    if (c == '\'' && !in_double) {
      in_single = !in_single;
      continue;
    }
    if (in_double || in_single) {
      continue;
    }
    bool push = true;
    bool match = true;
    const char* word = "pushpc";
    for (size_t k = 0; k < 6; ++k) {
      char got = static_cast<char>(
          std::tolower(static_cast<unsigned char>(code[i + k])));
      if (got != word[k]) {
        match = false;
        break;
      }
    }
    if (!match) {
      push = false;
      match = true;
      word = "pullpc";
      for (size_t k = 0; k < 6; ++k) {
        char got = static_cast<char>(
            std::tolower(static_cast<unsigned char>(code[i + k])));
        if (got != word[k]) {
          match = false;
          break;
        }
      }
    }
    if (!match) {
      continue;
    }
    bool left = i == 0 || !IsIdentChar(code[i - 1]);
    bool right = i + 6 == code.size() || !IsIdentChar(code[i + 6]);
    if (left && right) {
      fn(push);
      i += 5;
    }
  }
}

// K23: pushpc and pullpc must balance inside one file. A push closed by a
// later file (or a pull that closes an earlier file) breaks `!DISABLE_*`
// isolation and leaks the program counter across subsystems.
void CheckCrossFilePushPc(LintResult* out, const SourceIndex& sources,
                          SourceText* text) {
  std::set<std::string> seen;
  for (const auto& [id, path] : sources.files) {
    (void)id;
    if (path.empty() || !seen.insert(path).second) {
      continue;
    }
    const std::vector<std::string>& lines = text->Lines(path);
    std::vector<int> open_lines;
    std::vector<std::string> open_comments;
    bool in_macro = false;
    for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
      std::string code;
      std::string comment;
      SplitComment(lines[static_cast<size_t>(i)], &code, &comment);
      std::string upper = ToUpper(TrimView(code));
      if (StatementStartsWith(upper, "MACRO")) {
        in_macro = true;
        continue;
      }
      if (StatementStartsWith(upper, "ENDMACRO")) {
        in_macro = false;
        continue;
      }
      if (in_macro) {
        continue;
      }
      ForEachPushPull(code, [&](bool push) {
        if (push) {
          open_lines.push_back(i + 1);
          open_comments.push_back(comment);
          return;
        }
        if (!open_lines.empty()) {
          open_lines.pop_back();
          open_comments.pop_back();
          return;
        }
        if (!IsSuppressed(comment, kRuleCrossFilePushPc)) {
          AddFileRuleDiagnostic(
              out, kRuleCrossFilePushPc,
              "pullpc closes a pushpc opened in another file", path, i + 1);
        }
      });
    }
    for (size_t n = 0; n < open_lines.size(); ++n) {
      if (IsSuppressed(open_comments[n], kRuleCrossFilePushPc)) {
        continue;
      }
      AddFileRuleDiagnostic(
          out, kRuleCrossFilePushPc,
          "pushpc is not closed in this file; a later pullpc would pop it, "
          "and skipping this file under !DISABLE_* leaks the program counter",
          path, open_lines[n]);
    }
  }
}

}  // namespace

std::vector<MemoryRange> AlttpSpriteSlotTableRanges() {
  // 16-slot sprite tables from the vanilla ALTTP RAM map. $0FA0-$0FFF holds
  // singletons (current slot, cached coordinates, freeze flags) and is
  // deliberately outside these ranges.
  return {
      {0x0B58, 0x0B68, "stun timer"},
      {0x0B6B, 0x0B7B, "tile interaction / die"},
      {0x0B89, 0x0B99, "OAM priority / flash"},
      {0x0BA0, 0x0BC0, "bulletproof / special"},
      {0x0BE0, 0x0BF0, "prize"},
      {0x0C9A, 0x0CCA, "room / deflection / drop"},
      {0x0CD2, 0x0CF2, "bump damage / damage taken"},
      {0x0D00, 0x0FA0, "core sprite tables"},
  };
}

void ApplyPeepholeLintConfig(const Config& config, LintOptions* options) {
  if (!options) {
    return;
  }
  if (config.warn_unindexed_slot_table.has_value()) {
    options->warn_unindexed_slot_table = *config.warn_unindexed_slot_table;
  }
  if (config.warn_forced_width_truncation.has_value()) {
    options->warn_forced_width_truncation =
        *config.warn_forced_width_truncation;
  }
  if (config.warn_spawn_unchecked.has_value()) {
    options->warn_spawn_unchecked = *config.warn_spawn_unchecked;
  }
  if (!config.slot_table_ranges.empty()) {
    options->slot_table_ranges = config.slot_table_ranges;
  } else if (config.preset.has_value() && *config.preset == "alttp") {
    options->slot_table_ranges = AlttpSpriteSlotTableRanges();
  }
  if (!config.slot_table_exempt.empty()) {
    options->slot_table_exempt = config.slot_table_exempt;
  }
  if (!config.spawn_routines.empty()) {
    options->spawn_routines = config.spawn_routines;
  }
  if (config.warn_poof_guard_missing.has_value()) {
    options->warn_poof_guard_missing = *config.warn_poof_guard_missing;
  }
  if (config.warn_cross_file_pushpc.has_value()) {
    options->warn_cross_file_pushpc = *config.warn_cross_file_pushpc;
  }
  if (!config.slot_table_ranges.empty()) {
    options->slot_table_ranges = config.slot_table_ranges;
  } else if (config.preset.has_value() && *config.preset == "alttp") {
    options->slot_table_ranges = AlttpSpriteSlotTableRanges();
  }
  if (!config.slot_table_exempt.empty()) {
    options->slot_table_exempt = config.slot_table_exempt;
  }
  if (!config.spawn_routines.empty()) {
    options->spawn_routines = config.spawn_routines;
  }
}

void ApplyLintConfig(const Config& config, LintOptions* options) {
  if (!options) {
    return;
  }
  if (config.lint_m_width_bytes.has_value()) {
    options->default_m_width_bytes = *config.lint_m_width_bytes;
  }
  if (config.lint_x_width_bytes.has_value()) {
    options->default_x_width_bytes = *config.lint_x_width_bytes;
  }
  if (config.warn_unknown_width.has_value()) {
    options->warn_unknown_width = *config.warn_unknown_width;
  }
  if (config.warn_branch_outside_bank.has_value()) {
    options->warn_branch_outside_bank = *config.warn_branch_outside_bank;
  }
  if (config.warn_org_collision.has_value()) {
    options->warn_org_collision = *config.warn_org_collision;
  }
  if (config.warn_unused_symbols.has_value()) {
    options->warn_unused_symbols = *config.warn_unused_symbols;
  }
  if (config.warn_unauthorized_hook.has_value()) {
    options->warn_unauthorized_hook = *config.warn_unauthorized_hook;
  }
  if (config.warn_stack_balance.has_value()) {
    options->warn_stack_balance = *config.warn_stack_balance;
  }
  if (config.warn_hook_return.has_value()) {
    options->warn_hook_return = *config.warn_hook_return;
  }
  if (config.warn_bank_full_percent.has_value()) {
    options->warn_bank_full_percent = *config.warn_bank_full_percent;
  }
  if (!config.prohibited_memory_ranges.empty()) {
    options->prohibited_memory_ranges = config.prohibited_memory_ranges;
  }
  ApplyPeepholeLintConfig(config, options);
}

LintResult RunLint(const AssembleResult& result, const LintOptions& options) {
  LintResult out;
  if (result.rom_data.empty()) {
    return out;
  }

  SourceIndex sources = BuildSourceIndex(result.source_map);

  bool check_org_collision = IsOrgCollisionEnabled(options);
  bool check_hooks = options.warn_unauthorized_hook;
  bool check_bank_capacity = options.warn_bank_full_percent > 0;
  if (check_hooks || check_bank_capacity) {
    std::unordered_map<uint8_t, size_t> bank_usage;
    for (const auto& block : result.written_blocks) {
      if (block.num_bytes <= 0) {
        continue;
      }
      if (check_bank_capacity) {
        uint8_t bank = (block.snes_offset >> 16) & 0xFF;
        bank_usage[bank] += block.num_bytes;
      }
      
      // Hook Validation
      if (check_hooks) {
        // Simple heuristic: if it's in a sensitive region (e.g. Bank 0-3 non-freespace)
        // For OoS, sensitive regions are usually fixed code banks.
        // Let's check against known_hooks.
        bool is_known = false;
        // Address is SNES
        uint32_t addr = static_cast<uint32_t>(block.snes_offset);
        // Basic check for freespace (e.g. $F00000+ or ends of banks $7000-$7FFF in LoROM)
        bool is_freespace = (addr >= 0xF00000) || ((addr & 0xFFFF) >= 0x8000 && (addr & 0x7FFF) >= 0x7000);
        
        if (!is_freespace) {
          is_known = IsHookAddress(options.known_hooks, addr);
          if (!is_known) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "Unauthorized hook at $%06X (not in hooks.json)", addr);
            AddDiagnostic(&out, DiagnosticSeverity::kWarning, buf, addr, sources);
          }
        }
      }
      
    }
    
    // Bank Capacity
    if (check_bank_capacity) {
      for (const auto& pair : bank_usage) {
        double percent = (pair.second / 32768.0) * 100.0; // Assuming LoROM 32KB banks
        if (percent > options.warn_bank_full_percent) {
          char buf[128];
          std::snprintf(buf, sizeof(buf), "Bank $%02X is %d%% full (%zu bytes used)", pair.first, (int)percent, pair.second);
          AddDiagnostic(&out, DiagnosticSeverity::kWarning, buf, (pair.first << 16) | 0x8000, sources);
        }
      }
    }
  }

  if (check_org_collision) {
    struct OrgRange {
      uint32_t cmp_start = 0;
      uint32_t cmp_end = 0;
      uint32_t snes_start = 0;
      uint32_t snes_end = 0;
      size_t order = 0;
      std::string filename;
      int line = 0;
      std::string macro_body_filename;
      int macro_body_line = 0;
      bool allow_override = false;
    };
    std::vector<OrgRange> org_ranges;
    if (!result.write_regions.empty()) {
      org_ranges.reserve(result.write_regions.size());
      for (size_t idx = 0; idx < result.write_regions.size(); ++idx) {
        const auto& region = result.write_regions[idx];
        if (region.num_bytes <= 0 || region.pc_offset < 0) {
          continue;
        }
        OrgRange r;
        r.cmp_start = static_cast<uint32_t>(region.pc_offset);
        r.cmp_end = r.cmp_start + static_cast<uint32_t>(region.num_bytes);
        r.snes_start = region.snes_offset;
        r.snes_end = region.snes_offset + static_cast<uint32_t>(region.num_bytes);
        r.order = org_ranges.size();
        r.filename = region.filename;
        r.line = region.line;
        r.macro_body_filename = region.macro_body_filename;
        r.macro_body_line = region.macro_body_line;
        r.allow_override = region.allow_override;
        org_ranges.push_back(std::move(r));
      }
    } else {
      // Fallback for synthetic AssembleResult callers that only populate
      // written_blocks (where pc_offset may be left at 0).
      org_ranges.reserve(result.written_blocks.size());
      for (size_t idx = 0; idx < result.written_blocks.size(); ++idx) {
        const auto& block = result.written_blocks[idx];
        if (block.num_bytes <= 0) {
          continue;
        }
        OrgRange r;
        r.cmp_start = static_cast<uint32_t>(block.snes_offset);
        r.cmp_end = r.cmp_start + static_cast<uint32_t>(block.num_bytes);
        r.snes_start = r.cmp_start;
        r.snes_end = r.cmp_end;
        r.order = org_ranges.size();
        org_ranges.push_back(std::move(r));
      }
    }

    std::sort(org_ranges.begin(), org_ranges.end(),
              [](const OrgRange& a, const OrgRange& b) {
                if (a.cmp_start != b.cmp_start) {
                  return a.cmp_start < b.cmp_start;
                }
                if (a.cmp_end != b.cmp_end) {
                  return a.cmp_end < b.cmp_end;
                }
                return a.order < b.order;
              });

    if (org_ranges.size() >= 2) {
      const size_t kNone = org_ranges.size();
      std::vector<size_t> first_earlier_for_later(org_ranges.size(), kNone);
      std::vector<size_t> active;
      active.reserve(8);
      for (size_t i = 0; i < org_ranges.size(); ++i) {
        const auto& curr = org_ranges[i];
        size_t write_pos = 0;
        for (size_t j = 0; j < active.size(); ++j) {
          size_t idx = active[j];
          if (org_ranges[idx].cmp_end <= curr.cmp_start) {
            continue;
          }
          active[write_pos++] = idx;
          size_t earlier_idx = (org_ranges[idx].order <= curr.order) ? idx : i;
          size_t later_idx = (org_ranges[idx].order <= curr.order) ? i : idx;
          if (org_ranges[later_idx].allow_override) {
            continue;
          }
          size_t& best = first_earlier_for_later[later_idx];
          if (best == kNone ||
              org_ranges[earlier_idx].order < org_ranges[best].order) {
            best = earlier_idx;
          }
        }
        active.resize(write_pos);
        active.push_back(i);
      }

      auto format_loc = [](const std::string& file, int line) -> std::string {
        std::string loc = file;
        if (line > 0) {
          loc += ":" + std::to_string(line);
        }
        return loc;
      };

      struct CollisionHit {
        size_t later_idx;
        size_t earlier_idx;
      };
      std::vector<CollisionHit> hits;
      for (size_t later_idx = 0; later_idx < org_ranges.size(); ++later_idx) {
        size_t earlier_idx = first_earlier_for_later[later_idx];
        if (earlier_idx != kNone) {
          hits.push_back({later_idx, earlier_idx});
        }
      }
      std::sort(hits.begin(), hits.end(),
                [&org_ranges](const CollisionHit& a, const CollisionHit& b) {
                  return org_ranges[a.later_idx].order <
                         org_ranges[b.later_idx].order;
                });

      for (size_t h = 0; h < hits.size();) {
        const size_t earlier_idx = hits[h].earlier_idx;
        const size_t first_later_idx = hits[h].later_idx;
        size_t end_h = h + 1;
        while (end_h < hits.size() &&
               hits[end_h].earlier_idx == earlier_idx) {
          const OrgRange& prev = org_ranges[hits[end_h - 1].later_idx];
          const OrgRange& curr = org_ranges[hits[end_h].later_idx];
          const bool same_file =
              !prev.filename.empty() && prev.filename == curr.filename;
          const bool consecutive_order = (prev.order + 1 == curr.order);
          const bool contiguous_bytes =
              prev.cmp_end == curr.cmp_start &&
              (prev.snes_start & 0xFF0000) == (curr.snes_start & 0xFF0000) &&
              prev.snes_end == curr.snes_start;
          const bool macro_boundary =
              !prev.macro_body_filename.empty() ||
              !curr.macro_body_filename.empty();
          if (!same_file || !consecutive_order || !contiguous_bytes ||
              !macro_boundary) {
            break;
          }
          ++end_h;
        }

        const size_t folded_count = end_h - h;
        const OrgRange& earlier = org_ranges[earlier_idx];
        const OrgRange& first_later = org_ranges[first_later_idx];
        const OrgRange& last_later = org_ranges[hits[end_h - 1].later_idx];

        char buffer[96];
        std::snprintf(buffer, sizeof(buffer),
                      "ORG collision: overlap between $%06X-$%06X and $%06X-$%06X",
                      earlier.snes_start, earlier.snes_end - 1,
                      first_later.snes_start, last_later.snes_end - 1);
        std::string message(buffer);
        std::string notes;
        if (!earlier.filename.empty()) {
          notes += "first written at " + format_loc(earlier.filename, earlier.line);
          if (!earlier.macro_body_filename.empty()) {
            notes += ", macro body " +
                     format_loc(earlier.macro_body_filename, earlier.macro_body_line);
          }
        }
        if (!first_later.macro_body_filename.empty()) {
          if (!notes.empty()) {
            notes += "; ";
          }
          notes += "expanded from macro body " +
                   format_loc(first_later.macro_body_filename,
                              first_later.macro_body_line);
        }
        if (folded_count > 1) {
          if (!notes.empty()) {
            notes += "; ";
          }
          notes += "first call " +
                   format_loc(first_later.filename, first_later.line) + ", +" +
                   std::to_string(folded_count - 1) + " more through " +
                   format_loc(last_later.filename, last_later.line);
        }
        if (!notes.empty()) {
          message += " (" + notes + ")";
        }

        if (!first_later.filename.empty()) {
          Diagnostic diag;
          diag.severity = DiagnosticSeverity::kError;
          diag.message = std::move(message);
          diag.filename = first_later.filename;
          diag.line = first_later.line;
          diag.column = 1;
          out.diagnostics.push_back(std::move(diag));
        } else {
          AddDiagnostic(&out, DiagnosticSeverity::kError, message,
                        first_later.snes_start, sources);
        }
        h = end_h;
      }
    }
  }

  // Prohibited Memory Ranges (independent of ORG collision)
  if (!options.prohibited_memory_ranges.empty()) {
    for (const auto& block : result.written_blocks) {
      if (block.num_bytes <= 0) {
        continue;
      }
      uint32_t start = static_cast<uint32_t>(block.snes_offset);
      uint32_t end = static_cast<uint32_t>(block.snes_offset + block.num_bytes);
      for (const auto& prohibited : options.prohibited_memory_ranges) {
        // Check for overlap: max(start1, start2) < min(end1, end2)
        if (std::max(start, prohibited.start) < std::min(end, prohibited.end)) {
          std::string message = "Write to prohibited memory range";
          if (!prohibited.reason.empty()) {
             message += ": " + prohibited.reason;
          }
          char buf[128];
          std::snprintf(buf, sizeof(buf), " ($%06X-$%06X overlaps prohibited $%06X-$%06X)",
                        start, end - 1, prohibited.start, prohibited.end - 1);
          message += buf;
          AddDiagnostic(&out, DiagnosticSeverity::kError, message, start, sources);
        }
      }
    }
  }

  // Hook protected_size contract enforcement (Z3DK-4)
  std::vector<HookContract> all_contracts = ExtractHookContracts(result);
  auto resolve_in_range = [](uint32_t addr, uint32_t range_start,
                             uint32_t range_end) -> std::optional<uint32_t> {
    if (addr >= range_start && addr < range_end) {
      return addr;
    }
    uint32_t mirrored = addr ^ 0x800000u;
    if (mirrored >= range_start && mirrored < range_end) {
      return mirrored;
    }
    return std::nullopt;
  };

  auto matches_exact_start = [](uint32_t addr,
                                uint32_t start) -> std::optional<uint32_t> {
    if (addr == start) {
      return addr;
    }
    uint32_t mirrored = addr ^ 0x800000u;
    if (mirrored == start) {
      return mirrored;
    }
    return std::nullopt;
  };

  struct HookRegionMatch {
    uint32_t eff_hook = 0;
    uint32_t region_start = 0;
    uint32_t region_end = 0;
  };
  auto find_hook_write_region =
      [&](const HookContract& contract) -> std::optional<HookRegionMatch> {
    if (result.write_regions.empty()) {
      return std::nullopt;
    }
    const WriteRegion* best_file_line = nullptr;
    uint32_t best_file_line_addr = 0;
    int best_line_delta = 0;
    const WriteRegion* best_file_any = nullptr;
    uint32_t best_file_any_addr = 0;
    const WriteRegion* last_exact = nullptr;
    uint32_t last_exact_addr = 0;

    for (const auto& region : result.write_regions) {
      if (region.num_bytes <= 0 || region.pc_offset < 0) {
        continue;
      }
      auto eff = matches_exact_start(contract.address, region.snes_offset);
      if (!eff.has_value()) {
        continue;
      }
      last_exact = &region;
      last_exact_addr = *eff;
      if (!contract.filename.empty()) {
        int matched_line = -1;
        if (region.filename == contract.filename) {
          matched_line = region.line;
        } else if (region.macro_body_filename == contract.filename) {
          matched_line = region.macro_body_line;
        }
        if (matched_line >= 0) {
          best_file_any = &region;
          best_file_any_addr = *eff;
          if (matched_line >= contract.line) {
            int delta = matched_line - contract.line;
            if (!best_file_line || delta < best_line_delta) {
              best_file_line = &region;
              best_file_line_addr = *eff;
              best_line_delta = delta;
            }
          }
        }
      }
    }

    const WriteRegion* chosen = nullptr;
    uint32_t chosen_addr = 0;
    if (best_file_line) {
      chosen = best_file_line;
      chosen_addr = best_file_line_addr;
    } else if (best_file_any) {
      chosen = best_file_any;
      chosen_addr = best_file_any_addr;
    } else if (last_exact) {
      chosen = last_exact;
      chosen_addr = last_exact_addr;
    }

    if (chosen) {
      uint32_t reg_start = chosen->snes_offset;
      uint32_t reg_end = reg_start + static_cast<uint32_t>(chosen->num_bytes);
      return HookRegionMatch{chosen_addr, reg_start, reg_end};
    }

    const WriteRegion* containing = nullptr;
    uint32_t containing_addr = 0;
    for (const auto& region : result.write_regions) {
      if (region.num_bytes <= 0 || region.pc_offset < 0) {
        continue;
      }
      uint32_t reg_start = region.snes_offset;
      uint32_t reg_end = reg_start + static_cast<uint32_t>(region.num_bytes);
      auto eff = resolve_in_range(contract.address, reg_start, reg_end);
      if (!eff.has_value()) {
        continue;
      }
      if (!contract.filename.empty() && region.filename != contract.filename &&
          region.macro_body_filename != contract.filename) {
        continue;
      }
      containing = &region;
      containing_addr = *eff;
    }
    if (containing) {
      uint32_t reg_start = containing->snes_offset;
      uint32_t reg_end =
          reg_start + static_cast<uint32_t>(containing->num_bytes);
      return HookRegionMatch{containing_addr, reg_start, reg_end};
    }
    return std::nullopt;
  };

  if (options.check_hook_protected_size) {
    std::vector<HookContract> contracts = all_contracts;
    for (const auto& hook : options.known_hooks) {
      if (hook.protected_size > 0) {
        HookContract c;
        c.address = hook.address;
        c.name = hook.name;
        c.protected_size = hook.protected_size;
        contracts.push_back(std::move(c));
      }
    }

    auto check_contract_span = [&](const HookContract& contract,
                                   uint32_t eff_hook, uint32_t span_start,
                                   uint32_t span_end) {
      // If another distinct @hook contract starts at or after
      // eff_hook + protected_size inside the same span, cap the end at that
      // next hook so back-to-back hooks inside one org do not fail each other.
      uint32_t capped_end = span_end;
      uint32_t allowed_end =
          eff_hook + static_cast<uint32_t>(contract.protected_size);
      for (const auto& other : contracts) {
        if (&other == &contract) {
          continue;
        }
        auto eff_other = resolve_in_range(other.address, span_start, span_end);
        if (eff_other.has_value() && *eff_other >= allowed_end &&
            *eff_other < capped_end) {
          capped_end = *eff_other;
        }
      }

      uint32_t written = capped_end - eff_hook;
      if (written > static_cast<uint32_t>(contract.protected_size)) {
        uint32_t overflow =
            written - static_cast<uint32_t>(contract.protected_size);
        uint32_t limit_last =
            contract.address + static_cast<uint32_t>(contract.protected_size) -
            1;
        char buf[256];
        if (!contract.name.empty()) {
          std::snprintf(
              buf, sizeof(buf),
              "Hook '%s' at $%06X wrote %u bytes, exceeding protected_size=%d "
              "(overflow by %u byte(s) past $%06X)",
              contract.name.c_str(), contract.address, written,
              contract.protected_size, overflow, limit_last);
        } else {
          std::snprintf(
              buf, sizeof(buf),
              "Hook at $%06X wrote %u bytes, exceeding protected_size=%d "
              "(overflow by %u byte(s) past $%06X)",
              contract.address, written, contract.protected_size, overflow,
              limit_last);
        }
        Diagnostic diag;
        diag.severity = DiagnosticSeverity::kError;
        diag.message = buf;
        if (!contract.filename.empty()) {
          diag.filename = contract.filename;
          diag.line = contract.line;
          diag.column = 1;
          out.diagnostics.push_back(std::move(diag));
        } else {
          AddDiagnostic(&out, DiagnosticSeverity::kError, buf, contract.address,
                        sources);
        }
      }
    };

    for (const auto& contract : contracts) {
      if (contract.protected_size <= 0) {
        continue;
      }
      if (!result.write_regions.empty()) {
        auto match = find_hook_write_region(contract);
        if (match.has_value()) {
          check_contract_span(contract, match->eff_hook, match->region_start,
                              match->region_end);
        }
        continue;
      }
      for (const auto& block : result.written_blocks) {
        if (block.num_bytes <= 0) {
          continue;
        }
        uint32_t blk_start = static_cast<uint32_t>(block.snes_offset);
        uint32_t blk_end = blk_start + static_cast<uint32_t>(block.num_bytes);
        auto eff_hook = resolve_in_range(contract.address, blk_start, blk_end);
        if (!eff_hook.has_value()) {
          continue;
        }
        check_contract_span(contract, *eff_hook, blk_start, blk_end);
        break;
      }
    }
  }

  std::vector<WrittenBlock> code_blocks;
  if (!result.source_map.spans.empty()) {
    code_blocks.reserve(result.source_map.spans.size());
    for (const auto& span : result.source_map.spans) {
      if (span.kind != SpanKind::kCode || span.num_bytes <= 0) {
        continue;
      }
      WrittenBlock block;
      block.pc_offset = span.pc_offset;
      block.snes_offset = static_cast<int>(span.snes_offset);
      block.num_bytes = span.num_bytes;
      code_blocks.push_back(block);
    }
  } else {
    code_blocks = result.written_blocks;
  }

  // Intra-procedural CFG M/X width, stack-balance, call/return, and
  // @hook expected_exit_m/x analysis (Z3DK-3).
  auto find_code_block = [&](uint32_t addr,
                             uint32_t* resolved_snes) -> const WrittenBlock* {
    for (const auto& block : code_blocks) {
      if (block.num_bytes <= 0) {
        continue;
      }
      int pc_end = block.pc_offset + block.num_bytes;
      if (block.pc_offset < 0 ||
          pc_end > static_cast<int>(result.rom_data.size())) {
        continue;
      }
      uint32_t blk_start = static_cast<uint32_t>(block.snes_offset);
      uint32_t blk_end = blk_start + static_cast<uint32_t>(block.num_bytes);
      if (addr >= blk_start && addr < blk_end) {
        if (resolved_snes) *resolved_snes = addr;
        return &block;
      }
      uint32_t mirrored = addr ^ 0x800000u;
      if (mirrored >= blk_start && mirrored < blk_end) {
        if (resolved_snes) *resolved_snes = mirrored;
        return &block;
      }
    }
    return nullptr;
  };

  // Build deduplicated sorted instruction start addresses from source_map.entries
  // so we can determine the exact assembled width of immediate instructions.
  std::vector<uint32_t> inst_addrs;
  inst_addrs.reserve(result.source_map.entries.size());
  for (const auto& entry : result.source_map.entries) {
    inst_addrs.push_back(entry.address);
  }
  std::sort(inst_addrs.begin(), inst_addrs.end());
  inst_addrs.erase(std::unique(inst_addrs.begin(), inst_addrs.end()),
                   inst_addrs.end());

  auto emitted_inst_size = [&](uint32_t snes, uint32_t blk_end_snes) -> int {
    if (inst_addrs.empty()) {
      return 0;
    }
    auto lookup = [&](uint32_t target, uint32_t limit_end) -> int {
      auto it = std::lower_bound(inst_addrs.begin(), inst_addrs.end(), target);
      if (it == inst_addrs.end() || *it != target) {
        return 0;
      }
      auto next = it + 1;
      uint32_t end_addr = limit_end;
      if (next != inst_addrs.end() &&
          ((*next & 0xFF0000u) == (target & 0xFF0000u)) &&
          *next < end_addr) {
        end_addr = *next;
      }
      if (end_addr > target) {
        return static_cast<int>(end_addr - target);
      }
      return 0;
    };
    int sz = lookup(snes, blk_end_snes);
    if (sz > 0) {
      return sz;
    }
    return lookup(snes ^ 0x800000u, blk_end_snes ^ 0x800000u);
  };

  std::unordered_set<std::string> emitted_diag_keys;
  bool emit_cfg_diagnostics = false;
  auto emit_unique_diag = [&](DiagnosticSeverity severity,
                              const std::string& message, uint32_t address) {
    if (!emit_cfg_diagnostics) {
      return;
    }
    std::string key = std::to_string(static_cast<int>(severity)) + ":" +
                      std::to_string(address) + ":" + message;
    if (!emitted_diag_keys.insert(key).second) {
      return;
    }
    AddDiagnostic(&out, severity, message, address, sources);
  };

  // Map resolved code addresses to their @hook contracts (including JSL/JML/JSR/JMP targets).
  struct BoundHookContract {
    const HookContract* contract = nullptr;
    bool check_exit = true;
    bool is_stub = false;
  };
  std::unordered_map<uint32_t, BoundHookContract> contract_by_addr;
  std::unordered_map<uint32_t, const HookContract*> contract_by_raw_addr;
  std::deque<uint32_t> routine_queue;
  std::unordered_set<uint32_t> queued_routines;
  std::vector<uint32_t> discovered_routines;
  auto enqueue_routine = [&](uint32_t addr) {
    uint32_t resolved = 0;
    if (!find_code_block(addr, &resolved)) {
      return;
    }
    if (queued_routines.insert(resolved).second) {
      routine_queue.push_back(resolved);
      discovered_routines.push_back(resolved);
    }
  };

  for (const auto& contract : all_contracts) {
    contract_by_raw_addr[contract.address] = &contract;
    uint32_t resolved = 0;
    const WrittenBlock* blk = find_code_block(contract.address, &resolved);
    if (!blk) {
      continue;
    }
    contract_by_addr[resolved] = {&contract, true, true};
    enqueue_routine(resolved);
  }

  for (const auto& contract : all_contracts) {
    uint32_t resolved = 0;
    const WrittenBlock* blk = find_code_block(contract.address, &resolved);
    if (!blk) {
      continue;
    }

    int pc = blk->pc_offset +
             static_cast<int>(resolved - static_cast<uint32_t>(blk->snes_offset));
    int blk_end_pc = std::min(blk->pc_offset + blk->num_bytes,
                              static_cast<int>(result.rom_data.size()));
    if (pc >= 0 && pc < blk_end_pc) {
      uint8_t op = result.rom_data[pc];
      uint32_t target = 0;
      bool has_target = false;
      if ((op == 0x22 || op == 0x5C) && pc + 3 < blk_end_pc) {  // JSL / JML
        target = static_cast<uint32_t>(result.rom_data[pc + 1]) |
                 (static_cast<uint32_t>(result.rom_data[pc + 2]) << 8) |
                 (static_cast<uint32_t>(result.rom_data[pc + 3]) << 16);
        has_target = true;
      } else if ((op == 0x20 || op == 0x4C) && pc + 2 < blk_end_pc) {  // JSR / JMP
        target = (resolved & 0xFF0000u) |
                 static_cast<uint32_t>(result.rom_data[pc + 1]) |
                 (static_cast<uint32_t>(result.rom_data[pc + 2]) << 8);
        has_target = true;
      }
      if (has_target) {
        bool callee_check_exit = true;
        if (op == 0x22 && (contract.kind.empty() || contract.kind == "jsl")) {
          // When a kind=jsl stub executes non-NOP instructions after the JSL
          // inside its own org/write region (e.g. `JSL Callee : SEP #$20 : RTS`),
          // the stub controls the hook's exit width rather than the callee's RTL.
          int stub_end_pc = blk_end_pc;
          if (!result.write_regions.empty()) {
            auto match = find_hook_write_region(contract);
            if (match.has_value()) {
              uint32_t reg_rem = match->region_end - match->eff_hook;
              int reg_end_pc = pc + static_cast<int>(reg_rem);
              if (reg_end_pc < stub_end_pc) {
                stub_end_pc = reg_end_pc;
              }
            }
          }
          uint32_t stub_snes_end =
              resolved + static_cast<uint32_t>(std::max(0, stub_end_pc - pc));
          for (const auto& other : all_contracts) {
            if (&other == &contract) {
              continue;
            }
            auto eff_other =
                resolve_in_range(other.address, resolved, stub_snes_end);
            if (eff_other.has_value() && *eff_other > resolved) {
              int other_pc = pc + static_cast<int>(*eff_other - resolved);
              if (other_pc < stub_end_pc) {
                stub_end_pc = other_pc;
              }
            }
          }
          bool has_post_call_code = false;
          for (int p = pc + 4; p < stub_end_pc; ++p) {
            if (result.rom_data[static_cast<size_t>(p)] != 0xEA) {
              has_post_call_code = true;
              break;
            }
          }
          if (has_post_call_code) {
            callee_check_exit = false;
          }
        }
        uint32_t target_resolved = 0;
        if (find_code_block(target, &target_resolved)) {
          auto it = contract_by_addr.find(target_resolved);
          if (it == contract_by_addr.end()) {
            contract_by_addr[target_resolved] = {&contract, callee_check_exit,
                                                 false};
          } else if (!it->second.is_stub && !it->second.check_exit &&
                     callee_check_exit) {
            it->second = {&contract, true, false};
          }
          enqueue_routine(target_resolved);
        }
      }
    }
  }

  for (const auto& block : code_blocks) {
    if (block.num_bytes > 0) {
      enqueue_routine(static_cast<uint32_t>(block.snes_offset));
    }
  }

  struct PushEntry {
    char reg = '?';
    int width_bytes = 1;
    uint32_t addr = 0;
    bool width_explicit = true;  // false: PHA/PHX/PHY at a default (non-explicit) width
  };

  struct CfgState {
    int m_width = 1;
    int x_width = 1;
    bool m_known = true;
    bool x_known = true;
    bool m_explicit = false;
    bool x_explicit = false;
    uint8_t m_exit_outcomes = kOutcomePreserved;
    uint8_t x_exit_outcomes = kOutcomePreserved;
    std::vector<PushEntry> stack;
    int phb_pushes = 0;
    int phk_pushes = 0;
    int plb_pulls = 0;
    std::vector<std::pair<int, int>> saved_mx;
    std::vector<std::pair<bool, bool>> saved_mx_explicit;
    std::vector<std::pair<uint8_t, uint8_t>> saved_mx_outcomes;
    bool x_val_known = false;
    uint16_t x_val = 0;
    bool y_val_known = false;
    uint16_t y_val = 0;
  };

  struct CallEdge {
    uint32_t caller_snes = 0;
    uint32_t target_snes = 0;
    bool is_long = false;
  };

  std::unordered_set<int> globally_visited_pcs;
  std::unordered_map<uint32_t, std::set<std::string>> routine_returns;
  std::vector<CallEdge> call_edges;
  std::unordered_map<uint32_t, RoutineMxSummary> routine_summaries;
  std::unordered_map<uint32_t, std::unordered_set<uint32_t>> callers_of;
  std::deque<uint32_t> dirty_queue;
  std::unordered_set<uint32_t> in_dirty_queue;
  std::unordered_map<uint32_t, int> summary_reanalyses;
  constexpr int kMaxSummaryReanalyses = 8;

  auto find_callee_contract = [&](uint32_t target_snes, bool has_resolved,
                                  uint32_t target_resolved)
      -> const HookContract* {
    if (has_resolved) {
      auto it = contract_by_addr.find(target_resolved);
      if (it != contract_by_addr.end()) {
        return it->second.check_exit ? it->second.contract : nullptr;
      }
    }
    auto raw_it = contract_by_raw_addr.find(target_snes);
    if (raw_it != contract_by_raw_addr.end()) {
      return raw_it->second;
    }
    auto mir_it = contract_by_raw_addr.find(target_snes ^ 0x800000u);
    if (mir_it != contract_by_raw_addr.end()) {
      return mir_it->second;
    }
    return nullptr;
  };

  auto effective_summary = [&](uint32_t target_snes) -> RoutineMxSummary {
    RoutineMxSummary summary;
    uint32_t target_resolved = 0;
    bool has_resolved = find_code_block(target_snes, &target_resolved) != nullptr;
    if (has_resolved) {
      auto it = routine_summaries.find(target_resolved);
      if (it != routine_summaries.end()) {
        summary = it->second;
      }
    }
    const HookContract* callee_contract =
        find_callee_contract(target_snes, has_resolved, target_resolved);
    if (callee_contract && !callee_contract->skip_abi.value_or(false)) {
      if (callee_contract->expected_exit_m.has_value() &&
          !OutcomeIsDefinite(summary.m_outcomes)) {
        summary.m_outcomes = (*callee_contract->expected_exit_m == 16)
                                 ? kOutcomeSet16
                                 : kOutcomeSet8;
      }
      if (callee_contract->expected_exit_x.has_value() &&
          !OutcomeIsDefinite(summary.x_outcomes)) {
        summary.x_outcomes = (*callee_contract->expected_exit_x == 16)
                                 ? kOutcomeSet16
                                 : kOutcomeSet8;
      }
    }
    return summary;
  };

  auto mark_callers_dirty = [&](uint32_t callee_resolved) {
    auto it = callers_of.find(callee_resolved);
    if (it == callers_of.end()) {
      return;
    }
    for (uint32_t caller : it->second) {
      if (summary_reanalyses[caller] < kMaxSummaryReanalyses &&
          in_dirty_queue.insert(caller).second) {
        dirty_queue.push_back(caller);
      }
    }
  };

  auto analyze_routine = [&](uint32_t routine_start, bool update_summary) {
    const HookContract* contract = nullptr;
    bool check_contract_exit = true;
    auto c_it = contract_by_addr.find(routine_start);
    if (c_it != contract_by_addr.end()) {
      contract = c_it->second.contract;
      check_contract_exit = c_it->second.check_exit;
    }

    bool routine_is_hook =
        !options.known_hooks.empty() &&
        IsHookAddress(options.known_hooks, routine_start);

    CfgState init;
    init.m_width = std::max(1, options.default_m_width_bytes);
    init.x_width = std::max(1, options.default_x_width_bytes);
    init.m_known = options.default_m_width_bytes > 0;
    init.x_known = options.default_x_width_bytes > 0;
    init.m_explicit = options.default_m_explicit && init.m_known;
    init.x_explicit = options.default_x_explicit && init.x_known;

    if (contract && !contract->skip_abi.value_or(false)) {
      if (contract->expected_m.has_value()) {
        init.m_width = (*contract->expected_m == 16) ? 2 : 1;
        init.m_known = true;
        init.m_explicit = true;
      }
      if (contract->expected_x.has_value()) {
        init.x_width = (*contract->expected_x == 16) ? 2 : 1;
        init.x_known = true;
        init.x_explicit = true;
      }
    }

    using VisitKey =
        std::tuple<int, int, int, bool, bool, bool, bool, uint8_t, uint8_t,
                   size_t, int>;
    std::set<VisitKey> visited;
    std::deque<std::pair<uint32_t, CfgState>> worklist;
    worklist.emplace_back(routine_start, std::move(init));
    RoutineMxSummary observed_summary;

    const int kMaxRoutineSteps = 2048;
    int steps = 0;

    auto apply_stack_pull = [&](CfgState* st, uint8_t pull_op,
                                const char* mnemonic, uint32_t pull_snes,
                                int pull_width, bool pull_explicit) {
      if (st->stack.empty()) {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "Stack underflow: more pulls than pushes at $%06X",
                      pull_snes);
        emit_unique_diag(DiagnosticSeverity::kWarning, buf, pull_snes);
        return;
      }
      PushEntry top = st->stack.back();
      st->stack.pop_back();
      if (top.width_bytes != pull_width) {
        if (top.width_explicit && pull_explicit) {
          char buf[160];
          std::snprintf(
              buf, sizeof(buf),
              "Stack width mismatch at %s ($%06X): pushed %d-bit at $%06X "
              "but pulled %d-bit",
              mnemonic, pull_snes, top.width_bytes * 8, top.addr,
              pull_width * 8);
          emit_unique_diag(DiagnosticSeverity::kError, buf, pull_snes);
        }
      } else if (pull_op == 0x68) {
        // `PHK : PLA` and `PHB : PLA` consume the bank push into A without
        // a matching `PLB` only when the widths match (8-bit PLA).
        if (top.reg == 'K' && st->phk_pushes > 0) {
          st->phk_pushes--;
        } else if (top.reg == 'B' && st->phb_pushes > 0) {
          st->phb_pushes--;
        }
      }
    };

    auto try_fast_forward_counted_loop = [&](uint32_t loop_head_snes,
                                             uint32_t branch_snes,
                                             uint8_t branch_op,
                                             const WrittenBlock* loop_blk,
                                             int loop_m_width,
                                             int loop_x_width,
                                             CfgState* st) -> bool {
      uint32_t blk_start = static_cast<uint32_t>(loop_blk->snes_offset);
      uint32_t blk_end = blk_start + static_cast<uint32_t>(loop_blk->num_bytes);
      if (loop_head_snes < blk_start || loop_head_snes >= branch_snes ||
          branch_snes >= blk_end) {
        return false;
      }
      int loop_head_pc =
          loop_blk->pc_offset + static_cast<int>(loop_head_snes - blk_start);
      int branch_pc =
          loop_blk->pc_offset + static_cast<int>(branch_snes - blk_start);
      int loop_blk_end_pc = loop_blk->pc_offset + loop_blk->num_bytes;
      if (loop_head_pc < 0 ||
          branch_pc > static_cast<int>(result.rom_data.size())) {
        return false;
      }
      if (!st->x_known) {
        return false;
      }
      uint16_t x_mask = (loop_x_width == 2) ? 0xFFFFu : 0x00FFu;

      struct LoopStackOp {
        bool is_push = false;
        uint8_t opcode = 0;
        char reg = '?';
        int width_bytes = 1;
        uint32_t snes = 0;
        const char* mnemonic = "";
        bool width_explicit = true;
      };
      std::vector<LoopStackOp> body_ops;

      enum class FlagSrc { kNone, kXVal, kYVal, kXCmp, kYCmp };
      FlagSrc n_src = FlagSrc::kNone;
      FlagSrc z_src = FlagSrc::kNone;
      FlagSrc c_src = FlagSrc::kNone;
      uint16_t cpx_imm = 0;
      uint16_t cpy_imm = 0;
      int delta_x = 0;
      int delta_y = 0;
      bool x_clobbered = false;
      bool y_clobbered = false;

      int scan_pc = loop_head_pc;
      while (scan_pc < branch_pc) {
        if (globally_visited_pcs.count(scan_pc) == 0) {
          return false;
        }
        uint8_t bop = result.rom_data[scan_pc];
        const OpcodeInfo& binfo = GetOpcodeInfo(bop);
        std::string_view bmn(binfo.mnemonic);
        uint32_t scan_snes =
            blk_start + static_cast<uint32_t>(scan_pc - loop_blk->pc_offset);
        int bstep = 1 + OperandSizeBytes(binfo.mode, loop_m_width, loop_x_width);
        if (IsImmediateMMode(binfo.mode) || IsImmediateXMode(binfo.mode)) {
          int actual = emitted_inst_size(scan_snes, blk_end);
          if ((actual == 2 || actual == 3) && actual != bstep) {
            return false;
          }
        }
        if (scan_pc + bstep > branch_pc) {
          return false;
        }
        // Require a straight-line single-block body without width/bank/CF changes.
        if (IsRelativeMode(binfo.mode) || IsReturnMnemonic(bmn) ||
            bop == 0x4C || bop == 0x5C || bop == 0x6C || bop == 0x7C ||
            bop == 0xDC || bop == 0x20 || bop == 0x22 || bop == 0xFC ||
            bop == 0x00 || bop == 0x02 || bop == 0xDB || bop == 0xCB ||
            bop == 0xC2 || bop == 0xE2 || bop == 0xFB || bop == 0x08 ||
            bop == 0x28 || bop == 0x8B || bop == 0x4B || bop == 0xAB ||
            bop == 0xF4 || bop == 0x62 || bop == 0x44 || bop == 0x54) {
          return false;
        }
        if (options.warn_stack_balance) {
          bool loop_m_exp = st->m_known && st->m_explicit;
          bool loop_x_exp = st->x_known && st->x_explicit;
          if (bop == 0x48) {
            body_ops.push_back({true, bop, 'A', loop_m_width, scan_snes, binfo.mnemonic, loop_m_exp});
          } else if (bop == 0xDA) {
            body_ops.push_back({true, bop, 'X', loop_x_width, scan_snes, binfo.mnemonic, loop_x_exp});
          } else if (bop == 0x5A) {
            body_ops.push_back({true, bop, 'Y', loop_x_width, scan_snes, binfo.mnemonic, loop_x_exp});
          } else if (bop == 0x0B) {
            body_ops.push_back({true, bop, 'D', 2, scan_snes, binfo.mnemonic, true});
          } else if (bop == 0xD4 &&
                     IsDataPushPei(result.rom_data, scan_pc, loop_blk_end_pc)) {
            body_ops.push_back({true, bop, 'I', 2, scan_snes, binfo.mnemonic, true});
          } else if (bop == 0x68) {
            body_ops.push_back({false, bop, 'A', loop_m_width, scan_snes, binfo.mnemonic, loop_m_exp});
          } else if (bop == 0xFA) {
            body_ops.push_back({false, bop, 'X', loop_x_width, scan_snes, binfo.mnemonic, loop_x_exp});
          } else if (bop == 0x7A) {
            body_ops.push_back({false, bop, 'Y', loop_x_width, scan_snes, binfo.mnemonic, loop_x_exp});
          } else if (bop == 0x2B) {
            body_ops.push_back({false, bop, 'D', 2, scan_snes, binfo.mnemonic, true});
          }
        }
        if (bop == 0xE8) {  // INX
          ++delta_x;
          n_src = FlagSrc::kXVal;
          z_src = FlagSrc::kXVal;
          if (c_src == FlagSrc::kXCmp) c_src = FlagSrc::kNone;
        } else if (bop == 0xCA) {  // DEX
          --delta_x;
          n_src = FlagSrc::kXVal;
          z_src = FlagSrc::kXVal;
          if (c_src == FlagSrc::kXCmp) c_src = FlagSrc::kNone;
        } else if (bop == 0xC8) {  // INY
          ++delta_y;
          n_src = FlagSrc::kYVal;
          z_src = FlagSrc::kYVal;
          if (c_src == FlagSrc::kYCmp) c_src = FlagSrc::kNone;
        } else if (bop == 0x88) {  // DEY
          --delta_y;
          n_src = FlagSrc::kYVal;
          z_src = FlagSrc::kYVal;
          if (c_src == FlagSrc::kYCmp) c_src = FlagSrc::kNone;
        } else if (bop == 0xE0) {  // CPX #imm
          uint16_t imm = result.rom_data[scan_pc + 1];
          if (loop_x_width == 2) {
            imm = static_cast<uint16_t>(
                imm | (static_cast<uint16_t>(result.rom_data[scan_pc + 2]) << 8));
          }
          cpx_imm = static_cast<uint16_t>(imm & x_mask);
          n_src = FlagSrc::kXCmp;
          z_src = FlagSrc::kXCmp;
          c_src = FlagSrc::kXCmp;
        } else if (bop == 0xC0) {  // CPY #imm
          uint16_t imm = result.rom_data[scan_pc + 1];
          if (loop_x_width == 2) {
            imm = static_cast<uint16_t>(
                imm | (static_cast<uint16_t>(result.rom_data[scan_pc + 2]) << 8));
          }
          cpy_imm = static_cast<uint16_t>(imm & x_mask);
          n_src = FlagSrc::kYCmp;
          z_src = FlagSrc::kYCmp;
          c_src = FlagSrc::kYCmp;
        } else {
          if (bop == 0xA2 || OpcodeWritesX(bop)) {
            x_clobbered = true;
            if (n_src == FlagSrc::kXVal || n_src == FlagSrc::kXCmp) n_src = FlagSrc::kNone;
            if (z_src == FlagSrc::kXVal || z_src == FlagSrc::kXCmp) z_src = FlagSrc::kNone;
            if (c_src == FlagSrc::kXCmp) c_src = FlagSrc::kNone;
          }
          if (bop == 0xA0 || OpcodeWritesY(bop)) {
            y_clobbered = true;
            if (n_src == FlagSrc::kYVal || n_src == FlagSrc::kYCmp) n_src = FlagSrc::kNone;
            if (z_src == FlagSrc::kYVal || z_src == FlagSrc::kYCmp) z_src = FlagSrc::kNone;
            if (c_src == FlagSrc::kYCmp) c_src = FlagSrc::kNone;
          }
          if (!InstructionPreservesNZ(bop)) {
            n_src = FlagSrc::kNone;
            z_src = FlagSrc::kNone;
          }
          if (InstructionModifiesC(bop)) {
            c_src = FlagSrc::kNone;
          }
        }
        scan_pc += bstep;
      }
      if (scan_pc != branch_pc) {
        return false;
      }

      FlagSrc src = FlagSrc::kNone;
      if (branch_op == 0xD0 || branch_op == 0xF0) {
        src = z_src;
      } else if (branch_op == 0x10 || branch_op == 0x30) {
        src = n_src;
      } else if (branch_op == 0x90 || branch_op == 0xB0) {
        src = c_src;
      } else {
        return false;
      }
      if (src == FlagSrc::kNone) {
        return false;
      }

      bool use_x = (src == FlagSrc::kXVal || src == FlagSrc::kXCmp);
      bool is_cmp = (src == FlagSrc::kXCmp || src == FlagSrc::kYCmp);
      if (use_x) {
        if (x_clobbered || !st->x_val_known) return false;
      } else {
        if (y_clobbered || !st->y_val_known) return false;
      }
      int delta = use_x ? delta_x : delta_y;
      uint16_t cmp_imm = use_x ? cpx_imm : cpy_imm;
      uint16_t sign_bit = (loop_x_width == 2) ? 0x8000u : 0x0080u;

      auto branch_taken = [&](uint16_t val) -> bool {
        if (!is_cmp) {
          if (branch_op == 0xD0) return val != 0;
          if (branch_op == 0xF0) return val == 0;
          if (branch_op == 0x10) return (val & sign_bit) == 0;
          if (branch_op == 0x30) return (val & sign_bit) != 0;
          return false;
        }
        uint16_t diff = static_cast<uint16_t>(
            (static_cast<uint32_t>(val) - static_cast<uint32_t>(cmp_imm)) &
            x_mask);
        if (branch_op == 0xD0) return val != cmp_imm;
        if (branch_op == 0xF0) return val == cmp_imm;
        if (branch_op == 0x10) return (diff & sign_bit) == 0;
        if (branch_op == 0x30) return (diff & sign_bit) != 0;
        if (branch_op == 0x90) return val < cmp_imm;
        if (branch_op == 0xB0) return val >= cmp_imm;
        return false;
      };

      uint16_t cur = use_x ? st->x_val : st->y_val;
      if (delta == 0 && branch_taken(cur)) {
        return false;
      }
      int max_rem = body_ops.empty() ? (loop_x_width == 2 ? 65536 : 256) : 256;
      int rem = 0;
      while (branch_taken(cur)) {
        if (rem >= max_rem) {
          return false;
        }
        ++rem;
        cur = static_cast<uint16_t>(
            (static_cast<uint32_t>(cur) + static_cast<uint32_t>(delta)) &
            x_mask);
      }

      if (!body_ops.empty()) {
        for (int iter = 0; iter < rem; ++iter) {
          for (const auto& stack_op : body_ops) {
            if (stack_op.is_push) {
              st->stack.push_back({stack_op.reg, stack_op.width_bytes,
                                   stack_op.snes, stack_op.width_explicit});
            } else {
              apply_stack_pull(st, stack_op.opcode, stack_op.mnemonic,
                               stack_op.snes, stack_op.width_bytes,
                               stack_op.width_explicit);
            }
          }
        }
      }

      if (use_x) {
        st->x_val = cur;
        st->x_val_known = true;
        if (y_clobbered || (delta_y != 0 && rem > 0)) {
          st->y_val_known = false;
        }
      } else {
        st->y_val = cur;
        st->y_val_known = true;
        if (x_clobbered || (delta_x != 0 && rem > 0)) {
          st->x_val_known = false;
        }
      }
      return true;
    };

    while (!worklist.empty() && steps < kMaxRoutineSteps) {
      uint32_t snes = worklist.front().first;
      CfgState state = std::move(worklist.front().second);
      worklist.pop_front();

      uint32_t resolved_snes = 0;
      const WrittenBlock* blk = find_code_block(snes, &resolved_snes);
      if (!blk) {
        continue;
      }
      snes = resolved_snes;
      uint32_t blk_start_snes = static_cast<uint32_t>(blk->snes_offset);
      uint32_t blk_end_snes = blk_start_snes + static_cast<uint32_t>(blk->num_bytes);
      int pc = blk->pc_offset + static_cast<int>(snes - blk_start_snes);
      int blk_end_pc = blk->pc_offset + blk->num_bytes;

      // Apply state overrides at current instruction
      for (const auto& override : options.state_overrides) {
        if (override.address == snes || (override.address ^ 0x800000u) == snes) {
          if (override.m_width > 0) {
            state.m_width = override.m_width;
            state.m_known = true;
            state.m_explicit = true;
            if (snes != routine_start) {
              state.m_exit_outcomes =
                  (override.m_width == 2) ? kOutcomeSet16 : kOutcomeSet8;
            }
          }
          if (override.x_width > 0) {
            state.x_width = override.x_width;
            state.x_known = true;
            state.x_explicit = true;
            if (snes != routine_start) {
              state.x_exit_outcomes =
                  (override.x_width == 2) ? kOutcomeSet16 : kOutcomeSet8;
            }
            state.x_val_known = false;
            state.y_val_known = false;
          }
        }
      }

      int bank_net = state.phb_pushes + state.phk_pushes - state.plb_pulls;
      VisitKey vkey{pc, state.m_width, state.x_width, state.m_known,
                    state.x_known, state.m_explicit, state.x_explicit,
                    state.m_exit_outcomes, state.x_exit_outcomes,
                    state.stack.size(), bank_net};
      if (!visited.insert(vkey).second) {
        continue;
      }
      ++steps;
      globally_visited_pcs.insert(pc);

      uint8_t opcode = result.rom_data[pc];
      const OpcodeInfo& info = GetOpcodeInfo(opcode);

      int m_width = state.m_known ? state.m_width
                                  : std::max(1, options.default_m_width_bytes);
      int x_width = state.x_known ? state.x_width
                                  : std::max(1, options.default_x_width_bytes);
      int operand_size = OperandSizeBytes(info.mode, m_width, x_width);
      int step_size = 1 + operand_size;

      // Immediate width checks (unknown M/X and immediate-vs-flag desync)
      if (IsImmediateMMode(info.mode)) {
        if (options.warn_unknown_width && !state.m_known) {
          emit_unique_diag(DiagnosticSeverity::kWarning,
                           "Immediate size depends on M flag (unknown state)",
                           snes);
        }
        int actual_size = emitted_inst_size(snes, blk_end_snes);
        if ((actual_size == 2 || actual_size == 3) &&
            actual_size != (1 + m_width)) {
          if (options.check_immediate_width_mismatch && state.m_known &&
              state.m_explicit) {
            char buf[160];
            std::snprintf(
                buf, sizeof(buf),
                "Immediate width mismatch at $%06X: %s immediate assembled as "
                "%d-bit while M is %d-bit",
                snes, info.mnemonic, (actual_size - 1) * 8, state.m_width * 8);
            emit_unique_diag(DiagnosticSeverity::kError, buf, snes);
          }
          step_size = actual_size;
        }
      }
      if (IsImmediateXMode(info.mode)) {
        if (options.warn_unknown_width && !state.x_known) {
          emit_unique_diag(DiagnosticSeverity::kWarning,
                           "Immediate size depends on X flag (unknown state)",
                           snes);
        }
        int actual_size = emitted_inst_size(snes, blk_end_snes);
        if ((actual_size == 2 || actual_size == 3) &&
            actual_size != (1 + x_width)) {
          if (options.check_immediate_width_mismatch && state.x_known &&
              state.x_explicit) {
            char buf[160];
            std::snprintf(
                buf, sizeof(buf),
                "Immediate width mismatch at $%06X: %s immediate assembled as "
                "%d-bit while X is %d-bit",
                snes, info.mnemonic, (actual_size - 1) * 8, state.x_width * 8);
            emit_unique_diag(DiagnosticSeverity::kError, buf, snes);
          }
          step_size = actual_size;
        }
      }

      if (pc + step_size > blk_end_pc) {
        continue;
      }

      for (int d = 1; d < step_size; ++d) {
        globally_visited_pcs.insert(pc + d);
      }

      // Relative branch target calculation & bank check
      int32_t rel_target_16 = -1;
      if (IsRelativeMode(info.mode)) {
        int32_t offset = 0;
        if (info.mode == AddrMode::kRelative8) {
          offset = static_cast<int8_t>(result.rom_data[pc + 1]);
        } else {
          uint16_t lo = result.rom_data[pc + 1];
          uint16_t hi = result.rom_data[pc + 2];
          offset = static_cast<int16_t>((hi << 8) | lo);
        }
        uint32_t base = (snes & 0xFFFFu);
        rel_target_16 = static_cast<int32_t>(base + step_size + offset);
        if (options.warn_branch_outside_bank &&
            (rel_target_16 < 0x8000 || rel_target_16 > 0xFFFF)) {
          char buf[96];
          std::snprintf(buf, sizeof(buf),
                        "Branch target leaves current bank (target $%04X)",
                        rel_target_16 & 0xFFFF);
          emit_unique_diag(DiagnosticSeverity::kWarning, buf, snes);
        }
      }

      std::string_view mn(info.mnemonic);

      // Width-aware stack & PHB/PHK/PER/PLB tracking
      if (options.warn_stack_balance) {
        if (opcode == 0x48) {  // PHA
          state.stack.push_back({'A', m_width, snes, state.m_known && state.m_explicit});
        } else if (opcode == 0xDA) {  // PHX
          state.stack.push_back({'X', x_width, snes, state.x_known && state.x_explicit});
        } else if (opcode == 0x5A) {  // PHY
          state.stack.push_back({'Y', x_width, snes, state.x_known && state.x_explicit});
        } else if (opcode == 0x8B) {  // PHB
          state.phb_pushes++;
          state.stack.push_back({'B', 1, snes});
        } else if (opcode == 0x4B) {  // PHK
          // Ignore `PHK : PER/PEA/PEI` synthetic RTL return-bank pushes.
          bool synthetic_rtl =
              (pc + 1 < blk_end_pc) &&
              (result.rom_data[pc + 1] == 0x62 ||
               result.rom_data[pc + 1] == 0xF4 ||
               result.rom_data[pc + 1] == 0xD4);
          if (!synthetic_rtl) {
            state.phk_pushes++;
            state.stack.push_back({'K', 1, snes});
          }
        } else if (opcode == 0x0B) {  // PHD
          state.stack.push_back({'D', 2, snes});
        } else if (opcode == 0x08) {  // PHP
          state.stack.push_back({'P', 1, snes});
          state.saved_mx.emplace_back(state.m_known ? state.m_width : 0,
                                      state.x_known ? state.x_width : 0);
        } else if (opcode == 0xF4 || opcode == 0x62) {  // PEA / PER (2 bytes)
          if (IsValueLoadPeaOrPer(result.rom_data, pc, blk_end_pc)) {
            state.stack.push_back({'E', 2, snes});
          }
        } else if (opcode == 0xD4) {  // PEI (dp) (always pushes 2 bytes)
          if (IsDataPushPei(result.rom_data, pc, blk_end_pc)) {
            state.stack.push_back({'I', 2, snes});
          }
        } else if (opcode == 0xAB && !state.stack.empty() &&
                   state.stack.back().reg == 'E') {  // PLB from PEA/PER
          if (state.stack.back().width_bytes > 1) {
            state.stack.back().width_bytes--;
          } else {
            state.stack.pop_back();
          }
        } else if (IsPullMnemonic(mn)) {
          int pull_width = 1;
          if (opcode == 0x68) pull_width = m_width;       // PLA
          else if (opcode == 0xFA) pull_width = x_width;  // PLX
          else if (opcode == 0x7A) pull_width = x_width;  // PLY
          else if (opcode == 0x2B) pull_width = 2;        // PLD
          else if (opcode == 0xAB) {                      // PLB
            pull_width = 1;
            // `PHA/PHX/PHY : PLB` loads DBR from a register value; it does not
            // restore a PHB/PHK push, so it does not count as a bank pull.
            const bool value_load_plb =
                !state.stack.empty() && (state.stack.back().reg == 'A' ||
                                         state.stack.back().reg == 'X' ||
                                         state.stack.back().reg == 'Y');
            if (!value_load_plb) state.plb_pulls++;
          } else if (opcode == 0x28) {                    // PLP
            pull_width = 1;
          }

          bool pull_explicit = true;
          if (opcode == 0x68) {
            pull_explicit = state.m_known && state.m_explicit;
          } else if (opcode == 0xFA || opcode == 0x7A) {
            pull_explicit = state.x_known && state.x_explicit;
          }
          apply_stack_pull(&state, opcode, info.mnemonic, snes, pull_width,
                           pull_explicit);
        }
      }

      // Flag updates (REP, SEP, PLP, XCE)
      if (opcode == 0xC2 && operand_size == 1) {  // REP
        uint8_t mask = result.rom_data[pc + 1];
        if (mask & 0x20) {
          state.m_width = 2;
          state.m_known = true;
          state.m_explicit = true;
          state.m_exit_outcomes = kOutcomeSet16;
        }
        if (mask & 0x10) {
          state.x_width = 2;
          state.x_known = true;
          state.x_explicit = true;
          state.x_exit_outcomes = kOutcomeSet16;
          state.x_val_known = false;
          state.y_val_known = false;
        }
      } else if (opcode == 0xE2 && operand_size == 1) {  // SEP
        uint8_t mask = result.rom_data[pc + 1];
        if (mask & 0x20) {
          state.m_width = 1;
          state.m_known = true;
          state.m_explicit = true;
          state.m_exit_outcomes = kOutcomeSet8;
        }
        if (mask & 0x10) {
          state.x_width = 1;
          state.x_known = true;
          state.x_explicit = true;
          state.x_exit_outcomes = kOutcomeSet8;
          state.x_val_known = false;
          state.y_val_known = false;
        }
      } else if (opcode == 0x08 && options.warn_stack_balance) {  // PHP
        state.saved_mx_explicit.emplace_back(state.m_explicit,
                                             state.x_explicit);
        state.saved_mx_outcomes.emplace_back(state.m_exit_outcomes,
                                             state.x_exit_outcomes);
      } else if (opcode == 0x28) {  // PLP
        if (!state.saved_mx.empty()) {
          auto saved = state.saved_mx.back();
          state.saved_mx.pop_back();
          std::pair<bool, bool> saved_exp{false, false};
          if (!state.saved_mx_explicit.empty()) {
            saved_exp = state.saved_mx_explicit.back();
            state.saved_mx_explicit.pop_back();
          }
          std::pair<uint8_t, uint8_t> saved_out{kOutcomeUnknown,
                                                kOutcomeUnknown};
          if (!state.saved_mx_outcomes.empty()) {
            saved_out = state.saved_mx_outcomes.back();
            state.saved_mx_outcomes.pop_back();
          }
          if (saved.first > 0) {
            state.m_width = saved.first;
            state.m_known = true;
            state.m_explicit = saved_exp.first;
          } else {
            state.m_known = false;
            state.m_explicit = false;
          }
          if (saved.second > 0) {
            state.x_width = saved.second;
            state.x_known = true;
            state.x_explicit = saved_exp.second;
          } else {
            state.x_known = false;
            state.x_explicit = false;
          }
          state.m_exit_outcomes = saved_out.first;
          state.x_exit_outcomes = saved_out.second;
        } else {
          state.m_known = false;
          state.x_known = false;
          state.m_explicit = false;
          state.x_explicit = false;
          state.m_exit_outcomes = kOutcomeUnknown;
          state.x_exit_outcomes = kOutcomeUnknown;
        }
        state.x_val_known = false;
        state.y_val_known = false;
      } else if (opcode == 0xFB) {  // XCE
        state.m_width = 1;
        state.x_width = 1;
        state.m_known = true;
        state.x_known = true;
        state.m_explicit = true;
        state.x_explicit = true;
        state.m_exit_outcomes = kOutcomeSet8;
        state.x_exit_outcomes = kOutcomeSet8;
        state.x_val_known = false;
        state.y_val_known = false;
      }

      // Track constant X/Y loop counters (used for counted save/restore loops)
      {
        uint16_t x_mask = (x_width == 2) ? 0xFFFFu : 0x00FFu;
        if (opcode == 0xA2) {  // LDX #imm
          if (state.x_known && step_size == 1 + x_width) {
            uint16_t imm_val = result.rom_data[pc + 1];
            if (x_width == 2) {
              imm_val = static_cast<uint16_t>(
                  imm_val | (static_cast<uint16_t>(result.rom_data[pc + 2]) << 8));
            }
            state.x_val = static_cast<uint16_t>(imm_val & x_mask);
            state.x_val_known = true;
          } else {
            state.x_val_known = false;
          }
        } else if (opcode == 0xE8) {  // INX
          if (state.x_known && state.x_val_known) {
            state.x_val = static_cast<uint16_t>((state.x_val + 1u) & x_mask);
          } else {
            state.x_val_known = false;
          }
        } else if (opcode == 0xCA) {  // DEX
          if (state.x_known && state.x_val_known) {
            state.x_val = static_cast<uint16_t>((state.x_val - 1u) & x_mask);
          } else {
            state.x_val_known = false;
          }
        } else if (OpcodeWritesX(opcode)) {
          state.x_val_known = false;
        }
        if (opcode == 0xA0) {  // LDY #imm
          if (state.x_known && step_size == 1 + x_width) {
            uint16_t imm_val = result.rom_data[pc + 1];
            if (x_width == 2) {
              imm_val = static_cast<uint16_t>(
                  imm_val | (static_cast<uint16_t>(result.rom_data[pc + 2]) << 8));
            }
            state.y_val = static_cast<uint16_t>(imm_val & x_mask);
            state.y_val_known = true;
          } else {
            state.y_val_known = false;
          }
        } else if (opcode == 0xC8) {  // INY
          if (state.x_known && state.y_val_known) {
            state.y_val = static_cast<uint16_t>((state.y_val + 1u) & x_mask);
          } else {
            state.y_val_known = false;
          }
        } else if (opcode == 0x88) {  // DEY
          if (state.x_known && state.y_val_known) {
            state.y_val = static_cast<uint16_t>((state.y_val - 1u) & x_mask);
          } else {
            state.y_val_known = false;
          }
        } else if (OpcodeWritesY(opcode)) {
          state.y_val_known = false;
        }
      }

      // Return instructions: check stack, PHB/PLB, hook return kind, and expected_exit_m/x
      if (IsReturnMnemonic(mn)) {
        if (emit_cfg_diagnostics) {
          routine_returns[routine_start].insert(std::string(mn));
        }
        if (mn != "RTI") {
          observed_summary.m_outcomes =
              JoinOutcomes(observed_summary.m_outcomes, state.m_exit_outcomes);
          observed_summary.x_outcomes =
              JoinOutcomes(observed_summary.x_outcomes, state.x_exit_outcomes);
        }

        if (options.warn_hook_return && routine_is_hook && mn == "RTS") {
          char buf[128];
          std::snprintf(buf, sizeof(buf),
                        "Hook at $%06X returns with RTS instead of RTL "
                        "(hooks are called via JSL/JML)",
                        routine_start);
          emit_unique_diag(DiagnosticSeverity::kWarning, buf, snes);
        }

        if (options.warn_stack_balance) {
          int bank_pushes = state.phb_pushes + state.phk_pushes;
          bool bank_imbalanced = (bank_pushes != state.plb_pulls);
          if (bank_imbalanced) {
            char buf[160];
            std::snprintf(
                buf, sizeof(buf),
                "PHB/PLB imbalance at %s ($%06X): pushes=%d, pulls=%d "
                "(routine started at $%06X)",
                info.mnemonic, snes, bank_pushes, state.plb_pulls,
                routine_start);
            emit_unique_diag(DiagnosticSeverity::kWarning, buf, snes);
          }

          bool has_non_bank_leak = false;
          for (const auto& entry : state.stack) {
            if (entry.reg != 'B' && entry.reg != 'K') {
              has_non_bank_leak = true;
              break;
            }
          }
          if (!state.stack.empty() && (!bank_imbalanced || has_non_bank_leak)) {
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "Stack imbalance at %s ($%06X): net depth +%zu "
                          "(routine started at $%06X)",
                          info.mnemonic, snes, state.stack.size(),
                          routine_start);
            emit_unique_diag(DiagnosticSeverity::kWarning, buf, snes);
          }
        }

        if (options.check_hook_exit_state && contract != nullptr &&
            check_contract_exit && !contract->skip_abi.value_or(false) &&
            mn != "RTI") {
          const char* hook_label =
              !contract->name.empty() ? contract->name.c_str() : "unnamed";
          if (contract->expected_exit_m.has_value()) {
            int exp_m_bytes = (*contract->expected_exit_m == 16) ? 2 : 1;
            if (!state.m_known || state.m_width != exp_m_bytes) {
              char buf[192];
              std::snprintf(
                  buf, sizeof(buf),
                  "Hook '%s' at $%06X exited at $%06X with M=%s "
                  "(expected_exit_m=%d)",
                  hook_label, contract->address, snes,
                  state.m_known ? (state.m_width == 2 ? "16-bit" : "8-bit")
                                : "unknown",
                  *contract->expected_exit_m);
              emit_unique_diag(DiagnosticSeverity::kError, buf, snes);
            }
          }
          if (contract->expected_exit_x.has_value()) {
            int exp_x_bytes = (*contract->expected_exit_x == 16) ? 2 : 1;
            if (!state.x_known || state.x_width != exp_x_bytes) {
              char buf[192];
              std::snprintf(
                  buf, sizeof(buf),
                  "Hook '%s' at $%06X exited at $%06X with X=%s "
                  "(expected_exit_x=%d)",
                  hook_label, contract->address, snes,
                  state.x_known ? (state.x_width == 2 ? "16-bit" : "8-bit")
                                : "unknown",
                  *contract->expected_exit_x);
              emit_unique_diag(DiagnosticSeverity::kError, buf, snes);
            }
          }
        }
        continue;
      }

      uint32_t next_snes = snes + static_cast<uint32_t>(step_size);
      int next_pc = pc + step_size;

      // Control-flow transfers
      if (opcode == 0x80 || opcode == 0x82) {  // BRA / BRL (unconditional)
        if (rel_target_16 >= 0x8000 && rel_target_16 <= 0xFFFF) {
          uint32_t target_snes =
              (snes & 0xFF0000u) | static_cast<uint32_t>(rel_target_16);
          worklist.emplace_back(target_snes, std::move(state));
        }
        continue;
      }

      if (IsRelativeMode(info.mode) && opcode != 0x62) {  // Conditional branch (not PER)
        if (rel_target_16 >= 0x8000 && rel_target_16 <= 0xFFFF) {
          uint32_t target_snes =
              (snes & 0xFF0000u) | static_cast<uint32_t>(rel_target_16);
          if (target_snes >= blk_start_snes && target_snes < snes &&
              try_fast_forward_counted_loop(target_snes, snes, opcode, blk,
                                            m_width, x_width, &state)) {
            if (next_pc < blk_end_pc) {
              worklist.emplace_back(next_snes, std::move(state));
            }
            continue;
          }
          worklist.emplace_back(target_snes, state);
        }
        if (next_pc < blk_end_pc) {
          worklist.emplace_back(next_snes, std::move(state));
        }
        continue;
      }

      if (opcode == 0x4C) {  // JMP abs (tail jump inside same routine)
        uint32_t target_snes =
            (snes & 0xFF0000u) |
            static_cast<uint32_t>(result.rom_data[pc + 1]) |
            (static_cast<uint32_t>(result.rom_data[pc + 2]) << 8);
        worklist.emplace_back(target_snes, std::move(state));
        continue;
      }

      if (opcode == 0x5C) {  // JML long (tail jump)
        uint32_t target_snes =
            static_cast<uint32_t>(result.rom_data[pc + 1]) |
            (static_cast<uint32_t>(result.rom_data[pc + 2]) << 8) |
            (static_cast<uint32_t>(result.rom_data[pc + 3]) << 16);
        worklist.emplace_back(target_snes, std::move(state));
        continue;
      }

      if (opcode == 0x6C || opcode == 0x7C || opcode == 0xDC ||
          opcode == 0xDB) {  // Indirect JMP/JML or STP
        continue;
      }

      if (opcode == 0x20 || opcode == 0x22) {  // JSR abs / JSL long
        bool is_long = (opcode == 0x22);
        uint32_t target_snes = 0;
        if (is_long) {
          target_snes =
              static_cast<uint32_t>(result.rom_data[pc + 1]) |
              (static_cast<uint32_t>(result.rom_data[pc + 2]) << 8) |
              (static_cast<uint32_t>(result.rom_data[pc + 3]) << 16);
        } else {
          target_snes =
              (snes & 0xFF0000u) |
              static_cast<uint32_t>(result.rom_data[pc + 1]) |
              (static_cast<uint32_t>(result.rom_data[pc + 2]) << 8);
        }
        if (emit_cfg_diagnostics) {
          call_edges.push_back({snes, target_snes, is_long});
        } else {
          uint32_t target_resolved = 0;
          if (find_code_block(target_snes, &target_resolved)) {
            callers_of[target_resolved].insert(routine_start);
            enqueue_routine(target_resolved);
          }
        }
        RoutineMxSummary callee_summary = effective_summary(target_snes);
        ApplyFlagSummary(callee_summary.m_outcomes, &state.m_width,
                         &state.m_known, &state.m_explicit,
                         &state.m_exit_outcomes);
        ApplyFlagSummary(callee_summary.x_outcomes, &state.x_width,
                         &state.x_known, &state.x_explicit,
                         &state.x_exit_outcomes);
      }

      if (next_pc < blk_end_pc) {
        worklist.emplace_back(next_snes, std::move(state));
      }
    }

    if (update_summary) {
      RoutineMxSummary before_eff = effective_summary(routine_start);
      routine_summaries[routine_start] = observed_summary;
      RoutineMxSummary after_eff = effective_summary(routine_start);
      if (SummaryEffectChanged(before_eff, after_eff)) {
        if (summary_reanalyses[routine_start] >= kMaxSummaryReanalyses) {
          if (NormalizeForEffect(before_eff.m_outcomes) !=
              NormalizeForEffect(after_eff.m_outcomes)) {
            observed_summary.m_outcomes = kOutcomeUnknown;
          }
          if (NormalizeForEffect(before_eff.x_outcomes) !=
              NormalizeForEffect(after_eff.x_outcomes)) {
            observed_summary.x_outcomes = kOutcomeUnknown;
          }
          routine_summaries[routine_start] = observed_summary;
        }
        mark_callers_dirty(routine_start);
      }
    }
  };

  auto drain_queue = [&]() {
    while (!routine_queue.empty()) {
      uint32_t entry = routine_queue.front();
      routine_queue.pop_front();
      analyze_routine(entry, /*update_summary=*/true);
    }
  };

  // Stage 1: discover routines and converge per-routine M/X exit summaries.
  // Phase A: analyze seeded hooks, block starts, and discovered JSR/JSL targets.
  drain_queue();

  // Phase B: pick up any consecutive unvisited routines sitting after an earlier
  // return/jump inside the same code block.
  for (const auto& block : code_blocks) {
    if (block.num_bytes <= 0) {
      continue;
    }
    int pc_end = block.pc_offset + block.num_bytes;
    if (block.pc_offset < 0 ||
        pc_end > static_cast<int>(result.rom_data.size())) {
      continue;
    }
    for (int pc = block.pc_offset; pc < pc_end; ++pc) {
      if (globally_visited_pcs.count(pc) == 0) {
        uint32_t snes = static_cast<uint32_t>(block.snes_offset) +
                        static_cast<uint32_t>(pc - block.pc_offset);
        enqueue_routine(snes);
        drain_queue();
      }
    }
  }

  // Fixed-point propagation: re-analyze callers whose callees' effective exit
  // summaries changed (handles callees defined after callers and multi-level chains).
  while (!dirty_queue.empty() || !routine_queue.empty()) {
    drain_queue();
    if (dirty_queue.empty()) {
      continue;
    }
    uint32_t entry = dirty_queue.front();
    dirty_queue.pop_front();
    in_dirty_queue.erase(entry);
    ++summary_reanalyses[entry];
    analyze_routine(entry, /*update_summary=*/true);
  }

  // Stage 2: emit diagnostics once per routine using converged exit summaries.
  emit_cfg_diagnostics = true;
  for (uint32_t entry : discovered_routines) {
    analyze_routine(entry, /*update_summary=*/false);
  }

  // Call/return kind consistency check (JSR -> RTL or JSL -> RTS)
  if (options.check_call_return_mismatch) {
    for (const auto& edge : call_edges) {
      auto ret_it = routine_returns.find(edge.target_snes);
      if (ret_it == routine_returns.end()) {
        ret_it = routine_returns.find(edge.target_snes ^ 0x800000u);
      }
      if (ret_it == routine_returns.end() || ret_it->second.empty()) {
        continue;
      }
      const auto& rets = ret_it->second;
      if (!edge.is_long && rets.count("RTL") > 0 && rets.count("RTS") == 0) {
        char buf[160];
        std::snprintf(
            buf, sizeof(buf),
            "Call/return mismatch at $%06X: JSR targets $%06X which returns "
            "with RTL instead of RTS",
            edge.caller_snes, edge.target_snes);
        emit_unique_diag(DiagnosticSeverity::kError, buf, edge.caller_snes);
      } else if (edge.is_long && rets.count("RTS") > 0 &&
                 rets.count("RTL") == 0) {
        char buf[160];
        std::snprintf(
            buf, sizeof(buf),
            "Call/return mismatch at $%06X: JSL targets $%06X which returns "
            "with RTS instead of RTL",
            edge.caller_snes, edge.target_snes);
        emit_unique_diag(DiagnosticSeverity::kError, buf, edge.caller_snes);
      }
    }
  }

  // Peephole-rule setup (K1 unindexed-slot-table, K2 forced-width-truncation,
  // K3 spawn-result-unchecked).
  SourceText source_text(options.source_overrides);
  std::unordered_map<std::string, uint32_t> label_values;
  for (const auto& label : result.labels) {
    label_values.emplace(label.name, label.address);
  }
  {
    constexpr uint32_t kAmbiguous = 0xFFFFFFFFu;
    std::unordered_map<std::string, uint32_t> suffixes;
    for (const auto& label : result.labels) {
      const std::string& name = label.name;
      for (size_t pos = name.find('_'); pos != std::string::npos;
           pos = name.find('_', pos + 1)) {
        std::string suffix = name.substr(pos + 1);
        if (suffix.size() < 3) {
          continue;
        }
        auto [it, inserted] = suffixes.emplace(suffix, label.address);
        if (!inserted && it->second != label.address) {
          it->second = kAmbiguous;
        }
      }
    }
    for (const auto& [suffix, address] : suffixes) {
      if (address != kAmbiguous) {
        label_values.emplace(suffix, address);
      }
    }
  }
  const bool check_slot_tables = options.warn_unindexed_slot_table &&
                                 !options.slot_table_ranges.empty();
  std::unordered_map<uint32_t, std::string> slot_label_names;
  if (check_slot_tables) {
    for (const auto& label : result.labels) {
      if (label.address > 0xFFFF || label.name.empty() ||
          label.name.find('.') != std::string::npos ||
          !InRanges(options.slot_table_ranges, label.address)) {
        continue;
      }
      auto it = slot_label_names.find(label.address);
      if (it == slot_label_names.end() || label.name < it->second) {
        slot_label_names[label.address] = label.name;
      }
    }
  }
  auto slot_label_for = [&](uint32_t addr16) -> std::string {
    for (uint32_t delta = 0; delta < 16 && delta <= addr16; ++delta) {
      auto it = slot_label_names.find(addr16 - delta);
      if (it != slot_label_names.end()) {
        if (delta == 0) {
          return it->second;
        }
        return it->second + "+" + std::to_string(delta);
      }
    }
    return std::string();
  };
  std::unordered_map<uint32_t, std::string> spawn_targets;
  if (options.warn_spawn_unchecked) {
    for (const auto& name : options.spawn_routines) {
      auto it = label_values.find(name);
      if (it != label_values.end()) {
        spawn_targets[it->second & 0x7FFFFF] = name;
      }
    }
  }
  const bool check_spawn = !spawn_targets.empty();

  if (check_slot_tables || check_spawn) {
    for (const auto& block : code_blocks) {
      if (block.num_bytes <= 0) {
        continue;
      }
      struct PendingSpawn {
        bool active = false;
        uint32_t address = 0;
        int steps = 0;
        bool cpy_seen = false;
        std::string routine;
      } pending_spawn;
      int pc = block.pc_offset;
      int end = block.pc_offset + block.num_bytes;
      if (pc < 0 || end > static_cast<int>(result.rom_data.size())) {
        continue;
      }
      uint32_t snes = static_cast<uint32_t>(block.snes_offset);
      uint32_t source_bank_xor = 0;
      {
        const SourceMapEntry* direct = FindEntryRaw(sources, snes);
        if (!direct || (direct->address >> 16) != (snes >> 16)) {
          const SourceMapEntry* mirrored = FindEntryRaw(sources, snes ^ 0x800000);
          if (mirrored && (mirrored->address >> 16) == ((snes ^ 0x800000) >> 16)) {
            source_bank_xor = 0x800000;
          }
        }
      }
      WidthState widths;
      widths.m_width = options.default_m_width_bytes;
      widths.x_width = options.default_x_width_bytes;
      widths.m_known = true;
      widths.x_known = true;
      while (pc < end) {
        for (const auto& ov : options.state_overrides) {
          if (ov.address == snes || (ov.address ^ 0x800000u) == snes) {
            if (ov.m_width > 0) {
              widths.m_width = ov.m_width;
              widths.m_known = true;
            }
            if (ov.x_width > 0) {
              widths.x_width = ov.x_width;
              widths.x_known = true;
            }
          }
        }
        uint8_t opcode = result.rom_data[pc];
        const OpcodeInfo& info = GetOpcodeInfo(opcode);
        int operand_size = OperandSizeBytes(info.mode, widths.m_width, widths.x_width);
        if (pc + 1 + operand_size > end) {
          break;
        }
        if (operand_size > 0 && !sources.entries.empty()) {
          uint32_t here = snes ^ source_bank_xor;
          auto next = std::upper_bound(
              sources.entries.begin(), sources.entries.end(), here,
              [](uint32_t addr, const SourceMapEntry& entry) {
                return addr < entry.address;
              });
          if (next != sources.entries.end() &&
              next->address < here + 1 + static_cast<uint32_t>(operand_size)) {
            uint32_t skip = next->address - here;
            pc += static_cast<int>(skip);
            snes += skip;
            continue;
          }
        }
        std::string_view mn(info.mnemonic);
        if (opcode == 0xC2 && operand_size == 1) {
          uint8_t mask = result.rom_data[pc + 1];
          if (mask & 0x20) { widths.m_width = 2; widths.m_known = true; }
          if (mask & 0x10) { widths.x_width = 2; widths.x_known = true; }
        } else if (opcode == 0xE2 && operand_size == 1) {
          uint8_t mask = result.rom_data[pc + 1];
          if (mask & 0x20) { widths.m_width = 1; widths.m_known = true; }
          if (mask & 0x10) { widths.x_width = 1; widths.x_known = true; }
        }
        // K1 unindexed-slot-table: absolute access to a per-slot table.
        if (check_slot_tables && IsTableAccessMnemonic(mn) &&
            (info.mode == AddrMode::kAbsolute ||
             info.mode == AddrMode::kAbsoluteLong)) {
          uint32_t operand = result.rom_data[pc + 1] |
                             (static_cast<uint32_t>(result.rom_data[pc + 2]) << 8);
          uint32_t bank = 0;
          if (info.mode == AddrMode::kAbsoluteLong) {
            bank = result.rom_data[pc + 3];
            operand |= bank << 16;
          }
          bool wram = info.mode == AddrMode::kAbsolute || bank == 0x7E ||
                      (bank & 0x7F) < 0x40;
          uint32_t addr16 = operand & 0xFFFF;
          if (wram && InRanges(options.slot_table_ranges, addr16) &&
              !InRanges(options.slot_table_exempt, addr16) &&
              !InRanges(options.slot_table_exempt, operand)) {
            std::string code;
            std::string comment;
            if (CodeAndCommentAt(sources, &source_text, snes, &code, &comment) &&
                LineHasMnemonic(code, mn) &&
                !IsSuppressed(comment, kRuleUnindexedSlotTable)) {
              std::string name = slot_label_for(addr16);
              char buf[192];
              std::snprintf(buf, sizeof(buf),
                            "%s $%04X%s%s%s reads/writes a per-slot table without "
                            ",X/,Y (only slot 0 is touched)",
                            info.mnemonic, addr16, name.empty() ? "" : " (",
                            name.c_str(), name.empty() ? "" : ")");
              AddRuleDiagnostic(&out, kRuleUnindexedSlotTable, buf, snes,
                                sources);
            }
          }
        }
        // K3 spawn-result-unchecked: Y holds the new slot or $FF on failure.
        if (check_spawn) {
          if (pending_spawn.active) {
            ++pending_spawn.steps;
            bool tested = mn == "BMI" || mn == "BPL" || mn == "BCS" ||
                          mn == "BCC" ||
                          (pending_spawn.cpy_seen && (mn == "BEQ" || mn == "BNE"));
            bool leaves = IsReturnMnemonic(mn) || mn == "JMP" || mn == "JML" ||
                          mn == "BRA" || mn == "BRL";
            if (mn == "CPY") {
              pending_spawn.cpy_seen = true;
            }
            if (tested || leaves || pending_spawn.steps > 48) {
              pending_spawn.active = false;
            } else if (IsStoreMnemonic(mn) && IsYIndexedMode(info.mode)) {
              std::string store_at;
              if (auto ref = LineForAddress(sources, snes)) {
                store_at = " (first ,Y store at line " +
                           std::to_string(ref->line) + ")";
              }
              std::string message =
                  "JSL " + pending_spawn.routine +
                  " result is used via ,Y before a BMI/BCS test; Y=$FF when "
                  "no slot is free" + store_at;
              AddRuleDiagnostic(&out, kRuleSpawnUnchecked, message,
                                pending_spawn.address, sources);
              pending_spawn.active = false;
            }
          }
          if (opcode == 0x22) {
            uint32_t target = result.rom_data[pc + 1] |
                              (static_cast<uint32_t>(result.rom_data[pc + 2]) << 8) |
                              (static_cast<uint32_t>(result.rom_data[pc + 3]) << 16);
            auto it = spawn_targets.find(target & 0x7FFFFF);
            if (it != spawn_targets.end()) {
              std::string code;
              std::string comment;
              bool have_source =
                  CodeAndCommentAt(sources, &source_text, snes, &code, &comment);
              pending_spawn = PendingSpawn{};
              if (have_source && LineHasMnemonic(code, "JSL") &&
                  !IsSuppressed(comment, kRuleSpawnUnchecked)) {
                pending_spawn.active = true;
                pending_spawn.address = snes;
                pending_spawn.routine = it->second;
              }
            }
          }
        }
        int step_size = 1 + operand_size;
        pc += step_size;
        snes += static_cast<uint32_t>(step_size);
      }
    }
  }

  // K2 forced-width-truncation: source-level scan of every assembled line.
  if (options.warn_forced_width_truncation) {
    std::set<std::pair<int, int>> seen;
    for (const auto& entry : sources.entries) {
      if (!seen.emplace(entry.file_id, entry.line).second) {
        continue;
      }
      auto file = sources.files.find(entry.file_id);
      if (file == sources.files.end()) {
        continue;
      }
      const std::string* line = source_text.Line(file->second, entry.line);
      if (!line || line->find('.') == std::string::npos) {
        continue;
      }
      std::string code;
      std::string comment;
      SplitComment(*line, &code, &comment);
      if (IsSuppressed(comment, kRuleForcedWidth)) {
        continue;
      }
      for (const auto& hit : FindForcedByteTruncations(code, label_values)) {
        char buf[224];
        std::snprintf(buf, sizeof(buf),
                      "[%s] %s.b %s: value $%04X does not fit in a byte; the "
                      "operand is truncated to direct page $%02X",
                      kRuleForcedWidth, hit.mnemonic.c_str(),
                      hit.operand_text.c_str(), hit.value & 0xFFFF,
                      hit.value & 0xFF);
        Diagnostic diag;
        diag.severity = DiagnosticSeverity::kWarning;
        diag.message = buf;
        diag.filename = file->second;
        diag.line = entry.line;
        diag.column = 1;
        out.diagnostics.push_back(std::move(diag));
      }
    }
  }

  // @table annotation validation
  if (options.check_table_annotations) {
    const auto tables = ExtractTables(result);
    for (const auto& table : tables) {
      if (table.validation_error.empty()) {
        continue;
      }
      const std::string rule = table.validation_rule.empty()
                                   ? "table-annotation-invalid"
                                   : table.validation_rule;
      Diagnostic diag;
      diag.severity = DiagnosticSeverity::kWarning;
      diag.message = "[" + rule + "] " + table.validation_error;
      diag.filename = table.filename;
      diag.line = table.line;
      diag.column = 1;
      out.diagnostics.push_back(std::move(diag));
    }
  }

  if (options.warn_poof_guard_missing) {
    CheckPoofGuards(&out, sources, &source_text);
  }
  if (options.warn_cross_file_pushpc) {
    CheckCrossFilePushPc(&out, sources, &source_text);
  }

  // Unused Symbol Detection
  if (options.warn_unused_symbols) {
    for (const auto& label : result.labels) {
      if (!label.used) {
        // Skip labels that start with _ or contain . (internal/sublabels)
        if (!label.name.empty() && label.name[0] != '_' && label.name.find('.') == std::string::npos) {
          std::string message = "Unused label: " + label.name;
          AddDiagnostic(&out, DiagnosticSeverity::kWarning, message, label.address,
                        sources);
        }
      }
    }
  }

  return out;
}

}  // namespace z3dk
