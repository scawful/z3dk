#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

#include "hazard_diagnostics.h"

namespace fs = std::filesystem;

#define ASSERT_EQ(a, b)                                                     \
  do {                                                                      \
    auto _a = (a);                                                          \
    auto _b = (b);                                                          \
    if (_a != _b) {                                                         \
      std::cerr << __FILE__ << ":" << __LINE__ << " Assertion failed: "     \
                << #a << " == " << #b << " (" << _a << " vs " << _b << ")"  \
                << std::endl;                                               \
      std::exit(1);                                                         \
    }                                                                       \
  } while (0)

#define ASSERT_TRUE(cond)                                                   \
  do {                                                                      \
    if (!(cond)) {                                                          \
      std::cerr << __FILE__ << ":" << __LINE__ << " Assertion failed: "     \
                << #cond << std::endl;                                      \
      std::exit(1);                                                         \
    }                                                                       \
  } while (0)

namespace {

void TestExplicitWordOn24BitLiterals() {
  const std::string code =
      "  LDA.w $7E0010\n"
      "  STA.w $7F5AE0\n"
      "  CMP.w $7E2000, X\n"
      "  ADC.w $7F0004, X\n"
      "  SBC.w $018000\n"
      "  ORA.w $7E0100\n"
      "  AND.w $7F1234\n"
      "  EOR.w $028000\n"
      "  STZ.w $7F5AE0\n"
      "  INC.w $7E2000\n"
      "  DEC.w $7F0010\n"
      "  BIT.w $7E0010\n"
      "  LDX.w $7F5AE0\n"
      "  LDY.w $7E2000\n"
      "  STX.w $7F0000\n"
      "  STY.w $7E0010\n";

  auto diags = z3lsp::DiagnoseSourceHazards(code, "test.asm");
  ASSERT_EQ(diags.size(), 16u);
  for (size_t i = 0; i < diags.size(); ++i) {
    ASSERT_TRUE(diags[i].severity == z3dk::DiagnosticSeverity::kWarning);
    ASSERT_EQ(diags[i].line, static_cast<int>(i + 1));
    ASSERT_EQ(diags[i].column, 3);
    ASSERT_EQ(diags[i].filename, std::string("test.asm"));
  }
  // Bank $7F message explicitly explains that $7F is never mirrored in $0000..$1FFF.
  ASSERT_TRUE(diags[1].message.find("$7F") != std::string::npos);
  ASSERT_TRUE(diags[1].message.find("never mirrored") != std::string::npos);
  ASSERT_TRUE(diags[1].message.find("STA.l") != std::string::npos);
  // Non-long opcode STZ notes it has no 24-bit long mode.
  ASSERT_TRUE(diags[8].message.find("no 24-bit long mode") != std::string::npos);
}

void TestExplicitWordOnSymbolsAndIncludes() {
  // 1) Local defines, equates, structs, and offsets
  const std::string code =
      "!Wram7F = $7F5AE0\n"
      "!Wram7ELow := $7E0010\n"
      "define WramDef $7F1000\n"
      "WramEq = $7E2000\n"
      "WramEqu equ $7F2000\n"
      "struct Buf $7F5000\n"
      "  .head: skip 2\n"
      "endstruct\n"
      "  STA.w !Wram7F\n"
      "  LDA.w !Wram7ELow\n"
      "  ORA.w !WramDef+$10, X\n"
      "  CMP.w WramEq\n"
      "  LDA.w WramEqu+2\n"
      "  STA.w Buf.head\n";

  auto diags = z3lsp::DiagnoseSourceHazards(code, "local.asm");
  ASSERT_EQ(diags.size(), 6u);
  ASSERT_EQ(diags[0].line, 9);
  ASSERT_TRUE(diags[0].message.find("!Wram7F") != std::string::npos);
  ASSERT_TRUE(diags[0].message.find("never mirrored") != std::string::npos);
  ASSERT_EQ(diags[1].line, 10);
  ASSERT_EQ(diags[2].line, 11);
  ASSERT_TRUE(diags[2].message.find("$7F1010") != std::string::npos);
  ASSERT_EQ(diags[3].line, 12);
  ASSERT_EQ(diags[4].line, 13);
  ASSERT_EQ(diags[5].line, 14);

  // 2) Symbols from incsrc file on disk
  fs::path tmp_dir = fs::temp_directory_path() / "z3lsp_hazards_inc_test";
  std::error_code ec;
  fs::remove_all(tmp_dir, ec);
  fs::create_directories(tmp_dir, ec);
  {
    std::ofstream inc(tmp_dir / "wram_defs.asm");
    inc << "!Shared7F = $7F8000\n";
    inc << "Shared7E = $7E3000\n";
  }
  const std::string main_code =
      "incsrc \"wram_defs.asm\"\n"
      "  STA.w !Shared7F\n"
      "  LDA.w Shared7E\n";
  auto inc_diags = z3lsp::DiagnoseSourceHazards(
      main_code, (tmp_dir / "main.asm").string());
  ASSERT_EQ(inc_diags.size(), 2u);
  ASSERT_EQ(inc_diags[0].line, 2);
  ASSERT_TRUE(inc_diags[0].message.find("!Shared7F") != std::string::npos);
  ASSERT_EQ(inc_diags[1].line, 3);
  ASSERT_TRUE(inc_diags[1].message.find("Shared7E") != std::string::npos);
  fs::remove_all(tmp_dir, ec);

  // 3) Symbols from unsaved in-memory include via memory_files
  std::unordered_map<std::string, std::string> mem_files;
  mem_files["/virtual/defs.asm"] = "!Unsaved7F = $7F9000\n";
  z3lsp::HazardOptions mem_opts;
  mem_opts.memory_files = &mem_files;
  const std::string mem_code =
      "incsrc \"defs.asm\"\n"
      "  STA.w !Unsaved7F\n";
  auto mem_diags = z3lsp::DiagnoseSourceHazards(mem_code, "/virtual/main.asm", mem_opts);
  ASSERT_EQ(mem_diags.size(), 1u);
  ASSERT_EQ(mem_diags[0].line, 2);
  ASSERT_TRUE(mem_diags[0].message.find("!Unsaved7F") != std::string::npos);

  // 4) Symbols passed via BuildHazardOptions (from z3asm defines/labels)
  std::vector<z3dk::Define> defs = {{"AssembledWram", "$7F5AE0"}, {"ShortRam", "$0E20"}};
  std::vector<z3dk::Label> labels = {
      {"WramLabel", 0x7E2100, true},
      {"RomBank02Table", 0x028000, true},
  };
  auto opts = z3lsp::BuildHazardOptions(defs, labels);
  const std::string assembled_code =
      "  STA.w !AssembledWram\n"
      "  LDA.w WramLabel\n"
      "  LDA.w !ShortRam\n"
      "  LDA.w RomBank02Table, X\n";
  auto opt_diags = z3lsp::DiagnoseSourceHazards(assembled_code, "assembled.asm", opts);
  ASSERT_EQ(opt_diags.size(), 2u);
  ASSERT_EQ(opt_diags[0].line, 1);
  ASSERT_EQ(opt_diags[1].line, 2);
}

void TestBareHighWramWithoutLong() {
  const std::string code =
      "!HighBuf = $7F5AE0\n"
      "  LDA $7E2000\n"
      "  STA $7F5AE0\n"
      "  STZ $7F5AE0\n"
      "  LDA $7F5AE0, Y\n"
      "  STA !HighBuf\n"
      "  LDA $7E1FFF\n"   // low WRAM mirrored in $0000..$1FFF -> OK
      "  LDA $7E0010\n"   // low WRAM mirrored in $0000..$1FFF -> OK
      "  LDA.l $7E2000\n" // explicit .l -> OK
      "  STA.l $7F5AE0\n" // explicit .l -> OK
      "  STA.l !HighBuf\n";

  auto diags = z3lsp::DiagnoseSourceHazards(code, "wram.asm");
  ASSERT_EQ(diags.size(), 5u);
  for (const auto& d : diags) {
    ASSERT_TRUE(d.severity == z3dk::DiagnosticSeverity::kWarning);
  }
  ASSERT_EQ(diags[0].line, 2);
  ASSERT_EQ(diags[1].line, 3);
  ASSERT_EQ(diags[2].line, 4);
  ASSERT_EQ(diags[3].line, 5);
  ASSERT_TRUE(diags[3].message.find("no 24-bit long") != std::string::npos);
  ASSERT_EQ(diags[4].line, 6);
}

void TestParenthesizedAddressingTypos() {
  const std::string code =
      "  LDA.l ($00D5<<16), X\n"
      "  LDA.l (!Bank<<16), X\n"
      "  LDA ($00), X\n"
      "  STA (Table+$10), x\n"
      "  LDA.l (($00D5<<16)), X\n"
      "  REP #$20 : LDA.l (!Bank<<16), X\n";

  auto diags = z3lsp::DiagnoseSourceHazards(code, "paren.asm");
  ASSERT_EQ(diags.size(), 6u);
  for (size_t i = 0; i < diags.size(); ++i) {
    ASSERT_TRUE(diags[i].severity == z3dk::DiagnosticSeverity::kWarning);
    ASSERT_EQ(diags[i].line, static_cast<int>(i + 1));
    ASSERT_TRUE(diags[i].message.find("W65816_yy_x_does_not_exist") != std::string::npos);
    ASSERT_TRUE(diags[i].message.find("(!Bank)*$10000, X") != std::string::npos);
  }
  // Multi-statement line column points directly to `LDA.l` (1-based column 14).
  ASSERT_EQ(diags[5].column, 14);
}

void TestLiteralAddressBranches() {
  const std::string code =
      "  BNE $8000\n"
      "  BEQ $06ED9F\n"
      "  BCC $0000\n"
      "  BCS $018000\n"
      "  BMI $9000\n"
      "  BPL $123456\n"
      "  BVC $A000\n"
      "  BVS $B000\n"
      "  BRA $123456\n"
      "  BRL $ED9F\n"
      "+ BNE $8010\n"
      "Label: BRA $06ED9F\n";

  auto diags = z3lsp::DiagnoseSourceHazards(code, "branch.asm");
  ASSERT_EQ(diags.size(), 12u);
  for (size_t i = 0; i < diags.size(); ++i) {
    ASSERT_TRUE(diags[i].severity == z3dk::DiagnosticSeverity::kError);
    ASSERT_EQ(diags[i].line, static_cast<int>(i + 1));
    ASSERT_TRUE(diags[i].message.find("Ebranch_literal_address") != std::string::npos);
  }
  ASSERT_EQ(diags[10].column, 3);  // `+ BNE $8010` -> BNE at col 3
  ASSERT_EQ(diags[11].column, 8);  // `Label: BRA $06ED9F` -> BRA at col 8

  // Verify MergeDiagnosticsWithHazards deduplicates assembler Ebranch_literal_address
  // both on exact 1-based line match and Asar's 0-based line (line - 1), and drops
  // stale branch-literal errors on lightweight didChange refreshes.
  z3dk::Diagnostic asm_diag_1based;
  asm_diag_1based.severity = z3dk::DiagnosticSeverity::kError;
  asm_diag_1based.message =
      "Relative branch cannot take literal address '$8000' without a label or explicit .a/.r modifier.";
  asm_diag_1based.filename = "branch.asm";
  asm_diag_1based.line = 1;
  auto merged = z3lsp::MergeDiagnosticsWithHazards({asm_diag_1based}, diags);
  ASSERT_EQ(merged.size(), 12u);

  z3dk::Diagnostic asm_diag_0based = asm_diag_1based;
  asm_diag_0based.line = 0;  // Asar 0-based index for 1-based line 1
  auto merged_0 = z3lsp::MergeDiagnosticsWithHazards({asm_diag_0based}, diags);
  ASSERT_EQ(merged_0.size(), 12u);

  // Stale branch literal error on line 6 should be dropped during light didChange pass
  z3dk::Diagnostic stale_diag = asm_diag_1based;
  stale_diag.line = 6;
  auto merged_light = z3lsp::MergeDiagnosticsWithHazards(
      {stale_diag}, {}, /*replace_stale_branch_literals=*/true);
  ASSERT_EQ(merged_light.size(), 0u);
}

void TestZeroFalsePositives() {
  const std::string code =
      "; Comments must never trigger:\n"
      "; LDA.w $7E0010\n"
      "; STA.w $7F5AE0\n"
      "; LDA.l ($00D5<<16), X\n"
      "; BNE $8000\n"
      "  NOP ; STA.w $7F5AE0 : BNE $06ED9F : LDA.l (!Bank<<16), X\n"
      "\n"
      "; Quoted strings and char literals must never trigger:\n"
      "  db \"LDA.w $7F5AE0\"\n"
      "  db \"LDA.l ($00D5<<16), X\"\n"
      "  print \"BNE $8000\"\n"
      "  LDA #';'\n"
      "  db \"foo: STA.w $7F5AE0\"\n"
      "\n"
      "; Valid indirect and indexed addressing modes:\n"
      "  LDA ($00, X)\n"
      "  STA ($10,X)\n"
      "  ADC ($04, x)\n"
      "  LDA ($00), Y\n"
      "  STA ($10),Y\n"
      "  LDA ($04, S), Y\n"
      "  LDA ($00)\n"
      "  LDA [$00]\n"
      "  LDA [$00], Y\n"
      "  JMP ($8000, X)\n"
      "  JSR ($8000, X)\n"
      "  JMP ($FFFC)\n"
      "\n"
      "; Valid parenthesized expressions that are NOT outer-wrapped `(...), X`:\n"
      "  LDA.l (!Bank)*$10000, X\n"
      "  LDA.l ($00D5)*$10000, X\n"
      "  LDA.l !Bank<<16, X\n"
      "  LDA.l $00D5<<16, X\n"
      "\n"
      "; Valid WRAM, 16-bit, immediate, and masked accesses:\n"
      "!My7F = $7F5AE0\n"
      "!Short = $0E20\n"
      "  LDA.l $7F5AE0\n"
      "  LDA.l $7F5AE0, X\n"
      "  STA.l $7E2000\n"
      "  LDA.l !My7F\n"
      "  LDA.l !My7F, X\n"
      "  LDA.w $0E20, X\n"
      "  STA.w $1FFF\n"
      "  STA.w $2122\n"
      "  LDA.w !Short, X\n"
      "  LDA.w #$7E00\n"
      "  LDA.w #$7F5A\n"
      "  LDA #!My7F\n"
      "  LDA.w !My7F&$FFFF\n"
      "  LDA $0E20, X\n"
      "  STA $2100\n"
      "  LDA $7E0010\n"
      "  LDA $01, S\n"
      "\n"
      "; Valid branches (labels, 8-bit offsets, explicit .a/.r, PER):\n"
      ".done:\n"
      "  BNE .done\n"
      "  BEQ +\n"
      "  BRA -\n"
      "  BRL .done\n"
      "  BNE $02\n"
      "  BRA $FE\n"
      "  BNE.a $8000\n"
      "  BRL.a $06ED9F\n"
      "  BRA.r $0004\n"
      "  PER $0000\n";

  auto diags = z3lsp::DiagnoseSourceHazards(code, "clean.asm");
  if (!diags.empty()) {
    for (const auto& d : diags) {
      std::cerr << "Unexpected diagnostic at line " << d.line << ":" << d.column
                << " -> " << d.message << std::endl;
    }
  }
  ASSERT_EQ(diags.size(), 0u);
}

}  // namespace

int main() {
  std::cout << "Running z3lsp hazards tests..." << std::endl;
  TestExplicitWordOn24BitLiterals();
  TestExplicitWordOnSymbolsAndIncludes();
  TestBareHighWramWithoutLong();
  TestParenthesizedAddressingTypos();
  TestLiteralAddressBranches();
  TestZeroFalsePositives();
  std::cout << "All z3lsp hazards tests passed!" << std::endl;
  return 0;
}
