#include "z3dk_core/lint.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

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

const SourceMapEntry* FindEntry(const SourceIndex& index, uint32_t address) {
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

bool IsHookAddress(const std::vector<Hook>& hooks, uint32_t address) {
  for (const auto& hook : hooks) {
    if (address >= hook.address &&
        address < hook.address + std::max(1, hook.size)) {
      return true;
    }
  }
  return false;
}

}  // namespace

LintResult RunLint(const AssembleResult& result, const LintOptions& options) {
  LintResult out;
  if (result.rom_data.empty()) {
    return out;
  }

  SourceIndex sources = BuildSourceIndex(result.source_map);

  bool check_org_collision = IsOrgCollisionEnabled(options);
  bool check_hooks = options.warn_unauthorized_hook;
  bool check_bank_capacity = options.warn_bank_full_percent > 0;
  if (check_org_collision || check_hooks || check_bank_capacity) {
    struct Range {
      uint32_t start = 0;
      uint32_t end = 0;
    };
    std::vector<Range> ranges;
    if (check_org_collision) {
      ranges.reserve(result.written_blocks.size());
    }
    std::unordered_map<uint8_t, size_t> bank_usage;
    for (const auto& block : result.written_blocks) {
      if (block.num_bytes <= 0) {
        continue;
      }
      Range range;
      range.start = static_cast<uint32_t>(block.snes_offset);
      range.end = static_cast<uint32_t>(block.snes_offset + block.num_bytes);
      if (check_org_collision) {
        ranges.push_back(range);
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
        uint32_t addr = range.start;
        // Basic check for freespace (e.g. $F00000+ or ends of banks $7000-$7FFF in LoROM)
        bool is_freespace = (addr >= 0xF00000) || ((addr & 0xFFFF) >= 0x8000 && (addr & 0x7FFF) >= 0x7000);
        
        if (!is_freespace) {
          for (const auto& hook : options.known_hooks) {
            if (addr >= hook.address && addr < hook.address + std::max(1, hook.size)) {
              is_known = true;
              break;
            }
          }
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

    if (check_org_collision) {
      std::sort(ranges.begin(), ranges.end(),
                [](const Range& a, const Range& b) {
                  if (a.start != b.start) {
                    return a.start < b.start;
                  }
                  return a.end < b.end;
                });
      for (size_t i = 1; i < ranges.size(); ++i) {
        const auto& prev = ranges[i - 1];
        const auto& curr = ranges[i];
        if (curr.start < prev.end) {
          std::string message = "ORG collision: overlap between $";
          char buffer[64];
          std::snprintf(buffer, sizeof(buffer), "%06X-$%06X and $%06X-$%06X",
                        prev.start, prev.end - 1, curr.start, curr.end - 1);
          message += buffer;
          AddDiagnostic(&out, DiagnosticSeverity::kError, message, curr.start,
                        sources);
        }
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
  if (options.check_hook_protected_size) {
    std::vector<HookContract> contracts = ExtractHookContracts(result);
    for (const auto& hook : options.known_hooks) {
      if (hook.protected_size > 0) {
        HookContract c;
        c.address = hook.address;
        c.name = hook.name;
        c.protected_size = hook.protected_size;
        contracts.push_back(std::move(c));
      }
    }

    auto resolve_in_block = [](uint32_t addr, uint32_t blk_start,
                               uint32_t blk_end) -> std::optional<uint32_t> {
      if (addr >= blk_start && addr < blk_end) {
        return addr;
      }
      uint32_t mirrored = addr ^ 0x800000u;
      if (mirrored >= blk_start && mirrored < blk_end) {
        return mirrored;
      }
      return std::nullopt;
    };

    for (const auto& contract : contracts) {
      if (contract.protected_size <= 0) {
        continue;
      }
      for (const auto& block : result.written_blocks) {
        if (block.num_bytes <= 0) {
          continue;
        }
        uint32_t blk_start = static_cast<uint32_t>(block.snes_offset);
        uint32_t blk_end = blk_start + static_cast<uint32_t>(block.num_bytes);
        auto eff_hook = resolve_in_block(contract.address, blk_start, blk_end);
        if (!eff_hook.has_value()) {
          continue;
        }

        // If another distinct @hook contract starts at or after eff_hook + protected_size
        // inside the same merged written block, cap the block end at that next hook so
        // adjacent back-to-back hooks do not falsely fail each other.
        uint32_t capped_end = blk_end;
        uint32_t allowed_end = *eff_hook + static_cast<uint32_t>(contract.protected_size);
        for (const auto& other : contracts) {
          if (&other == &contract) {
            continue;
          }
          auto eff_other = resolve_in_block(other.address, blk_start, blk_end);
          if (eff_other.has_value() && *eff_other >= allowed_end && *eff_other < capped_end) {
            capped_end = *eff_other;
          }
        }

        uint32_t written = capped_end - *eff_hook;
        if (written > static_cast<uint32_t>(contract.protected_size)) {
          uint32_t overflow = written - static_cast<uint32_t>(contract.protected_size);
          uint32_t limit_last = contract.address + static_cast<uint32_t>(contract.protected_size) - 1;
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
            AddDiagnostic(&out, DiagnosticSeverity::kError, buf, contract.address, sources);
          }
        }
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

  for (const auto& block : code_blocks) {
    if (block.num_bytes <= 0) {
      continue;
    }
    int pc = block.pc_offset;
    int end = block.pc_offset + block.num_bytes;
    if (pc < 0 || end > static_cast<int>(result.rom_data.size())) {
      continue;
    }
    uint32_t snes = static_cast<uint32_t>(block.snes_offset);

    WidthState widths;
    widths.m_width = std::max(1, options.default_m_width_bytes);
    widths.x_width = std::max(1, options.default_x_width_bytes);
    widths.m_known = options.default_m_width_bytes > 0;
    widths.x_known = options.default_x_width_bytes > 0;

    // Stack balance tracking
    int stack_depth = 0;
    uint32_t routine_start = snes;
    uint8_t last_opcode = 0;
    bool block_is_hook = !options.known_hooks.empty() &&
                         IsHookAddress(options.known_hooks,
                                       static_cast<uint32_t>(block.snes_offset));

    while (pc < end) {
      uint8_t opcode = result.rom_data[pc];
      
      // Apply state overrides
      for (const auto& override : options.state_overrides) {
        if (override.address == snes) {
          if (override.m_width > 0) {
            widths.m_width = override.m_width;
            widths.m_known = true;
          }
          if (override.x_width > 0) {
            widths.x_width = override.x_width;
            widths.x_known = true;
          }
        }
      }

      const OpcodeInfo& info = GetOpcodeInfo(opcode);

      int m_width = widths.m_known ? widths.m_width
                                   : std::max(1, options.default_m_width_bytes);
      int x_width = widths.x_known ? widths.x_width
                                   : std::max(1, options.default_x_width_bytes);
      int operand_size = OperandSizeBytes(info.mode, m_width, x_width);

      if (pc + 1 + operand_size > end) {
        break;
      }

      if (options.warn_unknown_width) {
        if (IsImmediateMMode(info.mode) && !widths.m_known) {
          AddDiagnostic(&out, DiagnosticSeverity::kWarning,
                        "Immediate size depends on M flag (unknown state)",
                        snes, sources);
        }
        if (IsImmediateXMode(info.mode) && !widths.x_known) {
          AddDiagnostic(&out, DiagnosticSeverity::kWarning,
                        "Immediate size depends on X flag (unknown state)",
                        snes, sources);
        }
      }

      if (options.warn_branch_outside_bank && IsRelativeMode(info.mode)) {
        int32_t offset = 0;
        if (info.mode == AddrMode::kRelative8) {
          offset = static_cast<int8_t>(result.rom_data[pc + 1]);
        } else {
          uint16_t lo = result.rom_data[pc + 1];
          uint16_t hi = result.rom_data[pc + 2];
          offset = static_cast<int16_t>((hi << 8) | lo);
        }
        uint32_t base = (snes & 0xFFFF);
        int32_t target = static_cast<int32_t>(base + 1 + operand_size + offset);
        if (target < 0x8000 || target > 0xFFFF) {
          std::string message = "Branch target leaves current bank (target $";
          char buffer[32];
          std::snprintf(buffer, sizeof(buffer), "%04X)", target & 0xFFFF);
          message += buffer;
          AddDiagnostic(&out, DiagnosticSeverity::kWarning, message, snes,
                        sources);
        }
      }

      // Stack balance and return type checks
      std::string_view mn(info.mnemonic);
      if (options.warn_stack_balance) {
        if (IsPushMnemonic(mn)) {
          stack_depth++;
        } else if (IsPullMnemonic(mn)) {
          stack_depth--;
          if (stack_depth < 0) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "Stack underflow: more pulls than pushes at $%06X",
                          snes);
            AddDiagnostic(&out, DiagnosticSeverity::kWarning, buf, snes,
                          sources);
            stack_depth = 0;
          }
        }

        if (IsReturnMnemonic(mn) && stack_depth != 0) {
          char buf[128];
          std::snprintf(buf, sizeof(buf),
                        "Stack imbalance at %s ($%06X): net depth %+d "
                        "(routine started at $%06X)",
                        info.mnemonic, snes, stack_depth, routine_start);
          AddDiagnostic(&out, DiagnosticSeverity::kWarning, buf, snes, sources);
        }

        if (IsReturnMnemonic(mn)) {
          stack_depth = 0;
          routine_start = snes + 1 + static_cast<uint32_t>(operand_size);
        }
      }

      if (options.warn_hook_return && block_is_hook && IsReturnMnemonic(mn)) {
        if (mn == "RTS") {
          char buf[128];
          std::snprintf(buf, sizeof(buf),
                        "Hook at $%06X returns with RTS instead of RTL "
                        "(hooks are called via JSL/JML)",
                        static_cast<uint32_t>(block.snes_offset));
          AddDiagnostic(&out, DiagnosticSeverity::kWarning, buf, snes, sources);
        }
      }

      last_opcode = opcode;

      if (info.mnemonic == std::string("REP") && operand_size == 1) {
        uint8_t mask = result.rom_data[pc + 1];
        if (mask & 0x20) {
          widths.m_width = 2;
          widths.m_known = true;
        }
        if (mask & 0x10) {
          widths.x_width = 2;
          widths.x_known = true;
        }
      } else if (info.mnemonic == std::string("SEP") && operand_size == 1) {
        uint8_t mask = result.rom_data[pc + 1];
        if (mask & 0x20) {
          widths.m_width = 1;
          widths.m_known = true;
        }
        if (mask & 0x10) {
          widths.x_width = 1;
          widths.x_known = true;
        }
      } else if (info.mnemonic == std::string("PLP") ||
                 info.mnemonic == std::string("RTI")) {
        widths.m_known = false;
        widths.x_known = false;
      } else if (info.mnemonic == std::string("XCE")) {
        widths.m_width = 1;
        widths.x_width = 1;
        widths.m_known = true;
        widths.x_known = true;
      }

      pc += 1 + operand_size;
      snes += static_cast<uint32_t>(1 + operand_size);
    }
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
