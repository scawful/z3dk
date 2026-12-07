#ifndef Z3LSP_HAZARD_DIAGNOSTICS_H_
#define Z3LSP_HAZARD_DIAGNOSTICS_H_

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "z3dk_core/assembler.h"

namespace z3lsp {

struct HazardOptions {
  // Known `!Name` defines (key without leading '!') that evaluate to an address.
  std::unordered_map<std::string, uint32_t> define_addresses;
  // Known constant equates (`Name = $xxxxxx` / `Name equ $xxxxxx`).
  std::unordered_map<std::string, uint32_t> constant_addresses;
  // Known assembler labels (`Label:` / structs). Only $7E/$7F labels trigger `.w` hazards
  // so bank-local ROM table reads like `LDA.w Table, X` do not false-positive.
  std::unordered_map<std::string, uint32_t> label_addresses;
  // Optional include search paths used to resolve `incsrc`/`include` directives
  // when scanning for symbol definitions prior to full assembly.
  std::vector<std::string> include_paths;
  // Optional in-memory contents of open documents (normalized or raw file path -> text).
  const std::unordered_map<std::string, std::string>* memory_files = nullptr;
};

// Build HazardOptions from already-known assembler defines/labels plus include paths.
HazardOptions BuildHazardOptions(
    const std::vector<z3dk::Define>& defines,
    const std::vector<z3dk::Label>& labels,
    const std::vector<std::string>& include_paths = {},
    const std::unordered_map<std::string, std::string>* memory_files = nullptr);

// Source-level static diagnostic pass for 65816/Asar hazards:
//  (a) Implicit WRAM/long-bank hazards (`.w` on $7E/$7F or >= $010000 constants/symbols,
//      and bare access to high WRAM $7E2000..$7EFFFF or $7F0000..$7FFFFF without `.l`).
//  (b) Parenthesized addressing-mode typos (`OP[.l] (expr), X` -> W65816_yy_x_does_not_exist).
//  (c) Literal-address relative branches (`BNE/BEQ/.../BRA/BRL $XXXX/$XXXXXX` ->
//      Ebranch_literal_address).
// Emits 1-indexed line and column numbers matching z3dk::Diagnostic / PublishDiagnostics.
std::vector<z3dk::Diagnostic> DiagnoseSourceHazards(
    const std::string& text,
    const std::string& filename,
    const HazardOptions& options = {});

// Merge base diagnostics (assembler/lint/quirks) with source-level hazard diagnostics,
// suppressing duplicate Ebranch_literal_address diagnostics on the same line (accounting
// for Asar's 0-based errordata.line vs 1-based Diagnostic::line). When
// replace_stale_branch_literals is true (lightweight didChange pass), stale assembler
// branch-literal errors from prior edits are dropped in favor of the fresh static pass.
std::vector<z3dk::Diagnostic> MergeDiagnosticsWithHazards(
    const std::vector<z3dk::Diagnostic>& base_diagnostics,
    const std::vector<z3dk::Diagnostic>& hazard_diagnostics,
    bool replace_stale_branch_literals = false);

}  // namespace z3lsp

#endif  // Z3LSP_HAZARD_DIAGNOSTICS_H_
