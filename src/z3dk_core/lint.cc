#include "z3dk_core/lint.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <optional>
#include <set>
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
  std::vector<HookContract> all_contracts = ExtractHookContracts(result);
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
  auto emit_unique_diag = [&](DiagnosticSeverity severity,
                              const std::string& message, uint32_t address) {
    std::string key = std::to_string(static_cast<int>(severity)) + ":" +
                      std::to_string(address) + ":" + message;
    if (!emitted_diag_keys.insert(key).second) {
      return;
    }
    AddDiagnostic(&out, severity, message, address, sources);
  };

  // Map resolved code addresses to their @hook contracts (including JSL/JML/JSR/JMP targets).
  std::unordered_map<uint32_t, const HookContract*> contract_by_addr;
  std::deque<uint32_t> routine_queue;
  std::unordered_set<uint32_t> queued_routines;
  auto enqueue_routine = [&](uint32_t addr) {
    uint32_t resolved = 0;
    if (!find_code_block(addr, &resolved)) {
      return;
    }
    if (queued_routines.insert(resolved).second) {
      routine_queue.push_back(resolved);
    }
  };

  for (const auto& contract : all_contracts) {
    uint32_t resolved = 0;
    const WrittenBlock* blk = find_code_block(contract.address, &resolved);
    if (!blk) {
      continue;
    }
    contract_by_addr[resolved] = &contract;
    enqueue_routine(resolved);

    int pc = blk->pc_offset +
             static_cast<int>(resolved - static_cast<uint32_t>(blk->snes_offset));
    int blk_end_pc = blk->pc_offset + blk->num_bytes;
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
        uint32_t target_resolved = 0;
        if (find_code_block(target, &target_resolved)) {
          if (contract_by_addr.find(target_resolved) == contract_by_addr.end()) {
            contract_by_addr[target_resolved] = &contract;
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
  };

  struct CfgState {
    int m_width = 1;
    int x_width = 1;
    bool m_known = true;
    bool x_known = true;
    std::vector<PushEntry> stack;
    int phb_pushes = 0;
    int phk_pushes = 0;
    int plb_pulls = 0;
    std::vector<std::pair<int, int>> saved_mx;
  };

  struct CallEdge {
    uint32_t caller_snes = 0;
    uint32_t target_snes = 0;
    bool is_long = false;
  };

  std::unordered_set<int> globally_visited_pcs;
  std::unordered_map<uint32_t, std::set<std::string>> routine_returns;
  std::vector<CallEdge> call_edges;

  auto analyze_routine = [&](uint32_t routine_start) {
    const HookContract* contract = nullptr;
    auto c_it = contract_by_addr.find(routine_start);
    if (c_it != contract_by_addr.end()) {
      contract = c_it->second;
    }

    bool routine_is_hook =
        !options.known_hooks.empty() &&
        IsHookAddress(options.known_hooks, routine_start);

    CfgState init;
    init.m_width = std::max(1, options.default_m_width_bytes);
    init.x_width = std::max(1, options.default_x_width_bytes);
    init.m_known = options.default_m_width_bytes > 0;
    init.x_known = options.default_x_width_bytes > 0;

    if (contract && !contract->skip_abi.value_or(false)) {
      if (contract->expected_m.has_value()) {
        init.m_width = (*contract->expected_m == 16) ? 2 : 1;
        init.m_known = true;
      }
      if (contract->expected_x.has_value()) {
        init.x_width = (*contract->expected_x == 16) ? 2 : 1;
        init.x_known = true;
      }
    }

    using VisitKey = std::tuple<int, int, int, bool, bool, size_t, int>;
    std::set<VisitKey> visited;
    std::deque<std::pair<uint32_t, CfgState>> worklist;
    worklist.emplace_back(routine_start, std::move(init));

    const int kMaxRoutineSteps = 2048;
    int steps = 0;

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
          }
          if (override.x_width > 0) {
            state.x_width = override.x_width;
            state.x_known = true;
          }
        }
      }

      int bank_net = state.phb_pushes + state.phk_pushes - state.plb_pulls;
      VisitKey vkey{pc, state.m_width, state.x_width, state.m_known,
                    state.x_known, state.stack.size(), bank_net};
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
        if (options.check_immediate_width_mismatch && state.m_known &&
            (actual_size == 2 || actual_size == 3) &&
            actual_size != (1 + state.m_width)) {
          char buf[160];
          std::snprintf(
              buf, sizeof(buf),
              "Immediate width mismatch at $%06X: %s immediate assembled as "
              "%d-bit while M is %d-bit",
              snes, info.mnemonic, (actual_size - 1) * 8, state.m_width * 8);
          emit_unique_diag(DiagnosticSeverity::kError, buf, snes);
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
        if (options.check_immediate_width_mismatch && state.x_known &&
            (actual_size == 2 || actual_size == 3) &&
            actual_size != (1 + state.x_width)) {
          char buf[160];
          std::snprintf(
              buf, sizeof(buf),
              "Immediate width mismatch at $%06X: %s immediate assembled as "
              "%d-bit while X is %d-bit",
              snes, info.mnemonic, (actual_size - 1) * 8, state.x_width * 8);
          emit_unique_diag(DiagnosticSeverity::kError, buf, snes);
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
          state.stack.push_back({'A', m_width, snes});
        } else if (opcode == 0xDA) {  // PHX
          state.stack.push_back({'X', x_width, snes});
        } else if (opcode == 0x5A) {  // PHY
          state.stack.push_back({'Y', x_width, snes});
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
        } else if (IsPullMnemonic(mn)) {
          int pull_width = 1;
          if (opcode == 0x68) pull_width = m_width;       // PLA
          else if (opcode == 0xFA) pull_width = x_width;  // PLX
          else if (opcode == 0x7A) pull_width = x_width;  // PLY
          else if (opcode == 0x2B) pull_width = 2;        // PLD
          else if (opcode == 0xAB) {                      // PLB
            pull_width = 1;
            state.plb_pulls++;
          } else if (opcode == 0x28) {                    // PLP
            pull_width = 1;
          }

          if (state.stack.empty()) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "Stack underflow: more pulls than pushes at $%06X",
                          snes);
            emit_unique_diag(DiagnosticSeverity::kWarning, buf, snes);
          } else {
            PushEntry top = state.stack.back();
            state.stack.pop_back();
            if (top.width_bytes != pull_width) {
              char buf[160];
              std::snprintf(
                  buf, sizeof(buf),
                  "Stack width mismatch at %s ($%06X): pushed %d-bit at $%06X "
                  "but pulled %d-bit",
                  info.mnemonic, snes, top.width_bytes * 8, top.addr,
                  pull_width * 8);
              emit_unique_diag(DiagnosticSeverity::kError, buf, snes);
            }
          }
        }
      }

      // Flag updates (REP, SEP, PLP, XCE)
      if (opcode == 0xC2 && operand_size == 1) {  // REP
        uint8_t mask = result.rom_data[pc + 1];
        if (mask & 0x20) {
          state.m_width = 2;
          state.m_known = true;
        }
        if (mask & 0x10) {
          state.x_width = 2;
          state.x_known = true;
        }
      } else if (opcode == 0xE2 && operand_size == 1) {  // SEP
        uint8_t mask = result.rom_data[pc + 1];
        if (mask & 0x20) {
          state.m_width = 1;
          state.m_known = true;
        }
        if (mask & 0x10) {
          state.x_width = 1;
          state.x_known = true;
        }
      } else if (opcode == 0x28) {  // PLP
        if (!state.saved_mx.empty()) {
          auto saved = state.saved_mx.back();
          state.saved_mx.pop_back();
          if (saved.first > 0) {
            state.m_width = saved.first;
            state.m_known = true;
          } else {
            state.m_known = false;
          }
          if (saved.second > 0) {
            state.x_width = saved.second;
            state.x_known = true;
          } else {
            state.x_known = false;
          }
        } else {
          state.m_known = false;
          state.x_known = false;
        }
      } else if (opcode == 0xFB) {  // XCE
        state.m_width = 1;
        state.x_width = 1;
        state.m_known = true;
        state.x_known = true;
      }

      // Return instructions: check stack, PHB/PLB, hook return kind, and expected_exit_m/x
      if (IsReturnMnemonic(mn)) {
        routine_returns[routine_start].insert(std::string(mn));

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
            !contract->skip_abi.value_or(false) && mn != "RTI") {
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

      if (opcode == 0x20) {  // JSR abs
        uint32_t target_snes =
            (snes & 0xFF0000u) |
            static_cast<uint32_t>(result.rom_data[pc + 1]) |
            (static_cast<uint32_t>(result.rom_data[pc + 2]) << 8);
        call_edges.push_back({snes, target_snes, false});
        enqueue_routine(target_snes);
      } else if (opcode == 0x22) {  // JSL long
        uint32_t target_snes =
            static_cast<uint32_t>(result.rom_data[pc + 1]) |
            (static_cast<uint32_t>(result.rom_data[pc + 2]) << 8) |
            (static_cast<uint32_t>(result.rom_data[pc + 3]) << 16);
        call_edges.push_back({snes, target_snes, true});
        enqueue_routine(target_snes);
      }

      if (next_pc < blk_end_pc) {
        worklist.emplace_back(next_snes, std::move(state));
      }
    }
  };

  auto drain_queue = [&]() {
    while (!routine_queue.empty()) {
      uint32_t entry = routine_queue.front();
      routine_queue.pop_front();
      analyze_routine(entry);
    }
  };

  // Phase A: analyze seeded hooks, block starts, and discovered JSR/JSL targets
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
