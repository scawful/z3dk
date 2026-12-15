#!/usr/bin/env python3
"""Regression tests for PEA/PEI 2-byte stack push tracking in CFG stack lint (L405)."""
from __future__ import annotations

import json
import os
import pathlib
import shutil
import subprocess
import tempfile

import pytest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]


def find_z3asm() -> pathlib.Path | None:
    exe = os.environ.get("Z3ASM")
    if exe:
        return pathlib.Path(exe)
    candidates = [
        REPO_ROOT / "build" / "bin" / "z3asm",
        REPO_ROOT / "build" / "src" / "z3asm" / "z3asm",
        REPO_ROOT / "build" / "src" / "z3asm" / "bin" / "z3asm",
    ]
    for candidate in candidates:
        if candidate.exists():
            return candidate
    found = shutil.which("z3asm")
    return pathlib.Path(found) if found else None


@pytest.fixture(scope="module")
def z3asm_path() -> pathlib.Path:
    exe = find_z3asm()
    if not exe:
        pytest.skip("z3asm not found (build z3dk or set Z3ASM)")
    return exe


def _lint(z3asm: pathlib.Path, source: str) -> dict:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        asm_path = root / "stack_pea_test.asm"
        rom_path = root / "out.sfc"
        lint_path = root / "lint.json"
        asm_path.write_text(source)
        rom_path.write_bytes(b"\x00" * 0x80000)
        subprocess.check_call(
            [str(z3asm), str(asm_path), str(rom_path), "--emit=lint.json"],
            cwd=root,
        )
        return json.loads(lint_path.read_text())


def test_pea_plb_plb_and_pea_pld_no_false_positives(z3asm_path: pathlib.Path) -> None:
    # PHB : PEA $7E7E : PLB : PLB ... PLB : RTL (ExHiROM DBR setup)
    lint_dbr = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "SetDbr:\n"
        "  PHP\n"
        "  REP #$30\n"
        "  PHA\n"
        "  PHX\n"
        "  PHY\n"
        "  PHB\n"
        "  PEA.w $7E7E\n"
        "  PLB\n"
        "  PLB\n"
        "  NOP\n"
        "  PLB\n"
        "  PLY\n"
        "  PLX\n"
        "  PLA\n"
        "  PLP\n"
        "  RTL\n",
    )
    assert lint_dbr["success"] is True, lint_dbr
    assert lint_dbr["errors"] == [], lint_dbr
    assert not any(
        "Stack" in w["message"] or "PHB/PLB" in w["message"]
        for w in lint_dbr["warnings"]
    ), lint_dbr

    # PHD : PEA $0000 : PLD ... PLD : RTL (including nested DP=0 setup)
    lint_dp = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "SetDp:\n"
        "  PHD\n"
        "  PEA.w $0000\n"
        "  PLD\n"
        "  PHY\n"
        "  PHD\n"
        "  PEA.w $0000\n"
        "  PLD\n"
        "  NOP\n"
        "  PLD\n"
        "  PLY\n"
        "  PLD\n"
        "  RTL\n",
    )
    assert lint_dp["success"] is True, lint_dp
    assert lint_dp["errors"] == [], lint_dp
    assert not any(
        "Stack" in w["message"] or "PHB/PLB" in w["message"]
        for w in lint_dp["warnings"]
    ), lint_dp

    # Standalone PEA $0000 : PLB : PLB without PHB
    lint_bare = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "BareDbr:\n"
        "  PEA.w $0000\n"
        "  PLB\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert lint_bare["success"] is True, lint_bare
    assert lint_bare["errors"] == [], lint_bare
    assert not any(
        "Stack" in w["message"] or "PHB/PLB" in w["message"]
        for w in lint_bare["warnings"]
    ), lint_bare


def test_pei_16bit_save_restore_no_false_positives(z3asm_path: pathlib.Path) -> None:
    lint_pei = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "SaveDp:\n"
        "  REP #$20\n"
        "  PEI ($0A)\n"
        "  PEI ($0C)\n"
        "  SEP #$20\n"
        "  NOP\n"
        "  REP #$20\n"
        "  PLA\n"
        "  STA.b $0C\n"
        "  PLA\n"
        "  STA.b $0A\n"
        "  RTL\n",
    )
    assert lint_pei["success"] is True, lint_pei
    assert lint_pei["errors"] == [], lint_pei
    assert not any("Stack" in w["message"] for w in lint_pei["warnings"]), lint_pei


def test_synthetic_return_pea_trampoline_stays_clean(z3asm_path: pathlib.Path) -> None:
    lint_tramp = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "Caller:\n"
        "  PHK\n"
        "  PEA.w .ret-1\n"
        "  PEA.w BankRtl-1\n"
        "  JML LocalSub\n"
        ".ret\n"
        "  RTL\n"
        "LocalSub:\n"
        "  NOP\n"
        "  RTS\n"
        "BankRtl:\n"
        "  RTL\n",
    )
    assert lint_tramp["success"] is True, lint_tramp
    assert lint_tramp["errors"] == [], lint_tramp
    assert not any(
        "Stack" in w["message"] or "PHB/PLB" in w["message"]
        for w in lint_tramp["warnings"]
    ), lint_tramp


def test_stack_bug_controls_caught_on_both_builds(z3asm_path: pathlib.Path) -> None:
    # Both-ways controls (row 405 review finding 2): c3, c4, and c6 emit the
    # same diagnostic rule on both unpatched and patched builds.
    # Missing restoring epilogue PLB still triggers PHB/PLB imbalance
    lint_missing_restore = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "MissingRestorePlb:\n"
        "  PHB\n"
        "  PEA.w $0000\n"
        "  PLB\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert any(
        "PHB/PLB imbalance" in w["message"] for w in lint_missing_restore["warnings"]
    ), lint_missing_restore

    # Extra PLB beyond PEA's 2 bytes still triggers stack underflow
    lint_underflow = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "ExtraPlb:\n"
        "  PEA.w $0000\n"
        "  PLB\n"
        "  PLB\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert any(
        "Stack underflow" in w["message"] for w in lint_underflow["warnings"]
    ), lint_underflow

    # Classic PHA/PLA width mismatch control remains caught
    lint_pha_mismatch = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PhaMismatch:\n"
        "  REP #$20\n"
        "  PHA\n"
        "  SEP #$20\n"
        "  PLA\n"
        "  RTL\n",
    )
    assert lint_pha_mismatch["success"] is False, lint_pha_mismatch
    assert any(
        "Stack width mismatch" in e["message"] for e in lint_pha_mismatch["errors"]
    ), lint_pha_mismatch


def test_pea_pei_stack_bugs_reported_precisely(z3asm_path: pathlib.Path) -> None:
    # New precision cases from row 405 (c1, c2, c5).
    # Missing second PLB after PEA leaks 1 byte at RTL
    lint_leak = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "MissingSecondPlb:\n"
        "  PEA.w $0000\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert any("Stack imbalance" in w["message"] for w in lint_leak["warnings"]), lint_leak

    # Missing second PLB before 16-bit PLX triggers stack-width-mismatch
    lint_half_pea_plx = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "HalfPeaPlx:\n"
        "  REP #$10\n"
        "  PHB\n"
        "  PEA.w $0000\n"
        "  PLB\n"
        "  PLX\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert lint_half_pea_plx["success"] is False, lint_half_pea_plx
    assert any(
        "Stack width mismatch" in e["message"] for e in lint_half_pea_plx["errors"]
    ), lint_half_pea_plx

    # PEI (always 16-bit) popped by 8-bit PLA still triggers stack-width-mismatch
    lint_pei_mismatch = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PeiMismatch:\n"
        "  SEP #$20\n"
        "  PEI ($0A)\n"
        "  PLA\n"
        "  RTL\n",
    )
    assert lint_pei_mismatch["success"] is False, lint_pei_mismatch
    assert any(
        "Stack width mismatch" in e["message"] for e in lint_pei_mismatch["errors"]
    ), lint_pei_mismatch


def test_phk_pla_and_phb_pla_consume_bank_push(z3asm_path: pathlib.Path) -> None:
    # Example (L439 item 2): PHK:PLA (Oracle Sprites/NPCs/korok.asm:556) and
    # PHB:PLA (Oracle Core/crash_handler.asm:144) consume the bank push cleanly.
    lint_korok = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "KorokBankRead:\n"
        "  SEP #$20\n"
        "  PHK\n"
        "  PLA\n"
        "  STA.b $0A\n"
        "  PHB\n"
        "  PEA.w $0000\n"
        "  PLB\n"
        "  PLB\n"
        "  NOP\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert lint_korok["success"] is True, lint_korok
    assert lint_korok["errors"] == [], lint_korok
    assert not any(
        "PHB/PLB" in w["message"] or "Stack" in w["message"]
        for w in lint_korok["warnings"]
    ), lint_korok

    lint_crash = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "CrashHandlerDbrRead:\n"
        "  SEP #$20\n"
        "  PHB\n"
        "  PLA\n"
        "  STA.b $0A\n"
        "  RTL\n",
    )
    assert lint_crash["success"] is True, lint_crash
    assert lint_crash["errors"] == [], lint_crash
    assert not any(
        "PHB/PLB" in w["message"] or "Stack" in w["message"]
        for w in lint_crash["warnings"]
    ), lint_crash

    lint_phb_sep_pla = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PhbSepPla:\n"
        "  PHB\n"
        "  SEP #$20\n"
        "  PLA\n"
        "  RTL\n",
    )
    assert lint_phb_sep_pla["success"] is True, lint_phb_sep_pla
    assert lint_phb_sep_pla["errors"] == [], lint_phb_sep_pla
    assert not any(
        "PHB/PLB" in w["message"] or "Stack" in w["message"]
        for w in lint_phb_sep_pla["warnings"]
    ), lint_phb_sep_pla


def test_phk_phb_pla_controls_unbalanced_and_width_mismatch(
    z3asm_path: pathlib.Path,
) -> None:
    # Control (both-ways): PLA popping PHA does not satisfy PHB, 16-bit PLA on
    # PHB/PHK triggers stack width mismatch, and extra PLB triggers underflow.
    lint_leaky = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PhbPhaPlaLeaky:\n"
        "  SEP #$20\n"
        "  PHB\n"
        "  PHA\n"
        "  PLA\n"
        "  RTL\n",
    )
    assert any(
        "PHB/PLB imbalance" in w["message"] for w in lint_leaky["warnings"]
    ), lint_leaky

    lint_phb_16 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PhbPla16Mismatch:\n"
        "  REP #$20\n"
        "  PHB\n"
        "  PLA\n"
        "  RTL\n",
    )
    assert lint_phb_16["success"] is False, lint_phb_16
    assert any(
        "Stack width mismatch at PLA" in e["message"] for e in lint_phb_16["errors"]
    ), lint_phb_16

    lint_phk_16 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PhkPla16Mismatch:\n"
        "  REP #$20\n"
        "  PHK\n"
        "  PLA\n"
        "  RTL\n",
    )
    assert lint_phk_16["success"] is False, lint_phk_16
    assert any(
        "Stack width mismatch at PLA" in e["message"] for e in lint_phk_16["errors"]
    ), lint_phk_16

    lint_extra_plb = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PhbPlaExtraPlb:\n"
        "  SEP #$20\n"
        "  PHB\n"
        "  PLA\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert any(
        "Stack underflow" in w["message"] for w in lint_extra_plb["warnings"]
    ), lint_extra_plb


def test_pea_pla_plx_ply_and_per_value_loads_no_false_positives(
    z3asm_path: pathlib.Path,
) -> None:
    # Example (L439 item 3): PEA:PLA/PLX/PLY 16-bit constant loads and PER
    # address/value loads stay clean without stack underflow warnings.
    lint_pea = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PeaConstantLoads:\n"
        "  REP #$30\n"
        "  PEA.w $1234\n"
        "  PLA\n"
        "  PEA.w $5678\n"
        "  PLX\n"
        "  PEA.w $9ABC\n"
        "  PLY\n"
        "  SEP #$30\n"
        "  RTL\n",
    )
    assert lint_pea["success"] is True, lint_pea
    assert lint_pea["errors"] == [], lint_pea
    assert not any("Stack" in w["message"] for w in lint_pea["warnings"]), lint_pea

    lint_per = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PerAddressLoads:\n"
        "  REP #$30\n"
        "  PER .tbl\n"
        "  PLA\n"
        "  PER .tbl\n"
        "  PLX\n"
        "  PER .tbl\n"
        "  PLY\n"
        "  PER .tbl\n"
        "  PLD\n"
        "  SEP #$30\n"
        "  RTL\n"
        ".tbl\n"
        "  db $00, $00\n",
    )
    assert lint_per["success"] is True, lint_per
    assert lint_per["errors"] == [], lint_per
    assert not any("Stack" in w["message"] for w in lint_per["warnings"]), lint_per

    lint_per_dbr = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PerDbrLoad:\n"
        "  PHB\n"
        "  PER .tbl\n"
        "  PLB\n"
        "  PLB\n"
        "  NOP\n"
        "  PLB\n"
        "  RTL\n"
        ".tbl\n"
        "  db $00, $00\n",
    )
    assert lint_per_dbr["success"] is True, lint_per_dbr
    assert lint_per_dbr["errors"] == [], lint_per_dbr
    assert not any(
        "Stack" in w["message"] or "PHB/PLB" in w["message"]
        for w in lint_per_dbr["warnings"]
    ), lint_per_dbr


def test_pea_per_8bit_pull_width_mismatch_caught(z3asm_path: pathlib.Path) -> None:
    # New precision check (L439 item 3): 8-bit PLA/PLX after 16-bit PEA/PER
    # flags stack width mismatch instead of stack underflow.
    lint_pea_8 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PeaPla8Mismatch:\n"
        "  SEP #$20\n"
        "  PEA.w $1234\n"
        "  PLA\n"
        "  RTL\n",
    )
    assert lint_pea_8["success"] is False, lint_pea_8
    assert any(
        "Stack width mismatch at PLA" in e["message"] for e in lint_pea_8["errors"]
    ), lint_pea_8

    lint_per_8 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PerPlx8Mismatch:\n"
        "  SEP #$10\n"
        "  PER .tbl\n"
        "  PLX\n"
        "  RTL\n"
        ".tbl\n"
        "  db $00, $00\n",
    )
    assert lint_per_8["success"] is False, lint_per_8
    assert any(
        "Stack width mismatch at PLX" in e["message"] for e in lint_per_8["errors"]
    ), lint_per_8


def test_per_synthetic_return_trampoline_control(z3asm_path: pathlib.Path) -> None:
    # Control (both-ways): synthetic return-address PER trampolines stay
    # untracked and clean.
    lint_tramp = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PerTrampoline:\n"
        "  PHK\n"
        "  PER .ret-1\n"
        "  JML TargetSub\n"
        ".ret\n"
        "  RTL\n"
        "TargetSub:\n"
        "  NOP\n"
        "  RTL\n",
    )
    assert lint_tramp["success"] is True, lint_tramp
    assert lint_tramp["errors"] == [], lint_tramp
    assert not any(
        "Stack" in w["message"] or "PHB/PLB" in w["message"]
        for w in lint_tramp["warnings"]
    ), lint_tramp

    lint_near = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PerNearTrampoline:\n"
        "  PER .ret-1\n"
        "  JMP NearSub\n"
        ".ret\n"
        "  RTL\n"
        "NearSub:\n"
        "  NOP\n"
        "  RTS\n",
    )
    assert lint_near["success"] is True, lint_near
    assert lint_near["errors"] == [], lint_near
    assert not any(
        "Stack" in w["message"] or "PHB/PLB" in w["message"]
        for w in lint_near["warnings"]
    ), lint_near


def test_counted_dp_save_restore_loops_no_false_positives(
    z3asm_path: pathlib.Path,
) -> None:
    # Example (L439 item 4): counted DP save/restore loops modeled cleanly
    # (Oracle Items/abyss_gbc_items_fx.asm:449-519 and Dungeons/d3_prison_patrol.asm:457-474).
    lint_abyss = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "AbyssItemsFxStyle:\n"
        "  PHP\n"
        "  REP #$30\n"
        "  PHA\n"
        "  PHX\n"
        "  PHY\n"
        "  PHD\n"
        "  PEA.w $0000\n"
        "  PLD\n"
        "  SEP #$30\n"
        "  LDX.b #$00\n"
        ".save_dp\n"
        "  LDA.b $00, X\n"
        "  PHA\n"
        "  INX\n"
        "  CPX.b #$10\n"
        "  BCC .save_dp\n"
        "  REP #$30\n"
        "  LDX.w #$0000\n"
        ".copy_tbl\n"
        "  LDA.l $7F4000, X\n"
        "  STA.l $7F4CC0, X\n"
        "  INX\n"
        "  INX\n"
        "  CPX.w #$0080\n"
        "  BCC .copy_tbl\n"
        "  SEP #$30\n"
        "  LDX.b #$0F\n"
        ".rest_dp\n"
        "  PLA\n"
        "  STA.b $00, X\n"
        "  DEX\n"
        "  BPL .rest_dp\n"
        "  PLD\n"
        "  REP #$30\n"
        "  PLY\n"
        "  PLX\n"
        "  PLA\n"
        "  PLP\n"
        "  RTL\n",
    )
    assert lint_abyss["success"] is True, lint_abyss
    assert lint_abyss["errors"] == [], lint_abyss
    assert not any(
        "Stack" in w["message"] or "PHB/PLB" in w["message"]
        for w in lint_abyss["warnings"]
    ), lint_abyss

    lint_d3 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "D3PrisonPatrolStyle:\n"
        "  PHP\n"
        "  PHX\n"
        "  PHY\n"
        "  SEP #$30\n"
        "  LDY.b #$0F\n"
        ".save_dp\n"
        "  LDA.w $0000, Y\n"
        "  PHA\n"
        "  DEY\n"
        "  BPL .save_dp\n"
        "  NOP\n"
        "  LDY.b #$00\n"
        ".restore_dp\n"
        "  PLA\n"
        "  STA.w $0000, Y\n"
        "  INY\n"
        "  CPY.b #$10\n"
        "  BNE .restore_dp\n"
        "  PLY\n"
        "  PLX\n"
        "  PLP\n"
        "  RTL\n",
    )
    assert lint_d3["success"] is True, lint_d3
    assert lint_d3["errors"] == [], lint_d3
    assert not any(
        "Stack" in w["message"] or "PHB/PLB" in w["message"]
        for w in lint_d3["warnings"]
    ), lint_d3

    lint_16 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "Counted16BitLoop:\n"
        "  REP #$30\n"
        "  LDX.w #$0007\n"
        ".push16\n"
        "  LDA.b $00, X\n"
        "  PHA\n"
        "  DEX\n"
        "  BPL .push16\n"
        "  LDX.w #$0000\n"
        ".pop16\n"
        "  PLA\n"
        "  STA.b $00, X\n"
        "  INX\n"
        "  CPX.w #$0008\n"
        "  BCC .pop16\n"
        "  SEP #$30\n"
        "  RTL\n",
    )
    assert lint_16["success"] is True, lint_16
    assert lint_16["errors"] == [], lint_16
    assert not any("Stack" in w["message"] for w in lint_16["warnings"]), lint_16


def test_counted_loop_mismatched_counts_and_widths_controls(
    z3asm_path: pathlib.Path,
) -> None:
    # Control (both-ways): mismatched push/pull loop counts, underflow, width
    # mismatch across loops, and unknown-bound push loops are still caught.
    lint_leak = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "Push16Pull15Leak:\n"
        "  SEP #$30\n"
        "  LDX.b #$0F\n"
        ".save\n"
        "  LDA.b $00, X\n"
        "  PHA\n"
        "  DEX\n"
        "  BPL .save\n"
        "  LDX.b #$0E\n"
        ".rest\n"
        "  PLA\n"
        "  STA.b $00, X\n"
        "  DEX\n"
        "  BPL .rest\n"
        "  RTL\n",
    )
    assert any(
        "Stack imbalance" in w["message"] for w in lint_leak["warnings"]
    ), lint_leak

    lint_underflow = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "Push8Pull16Underflow:\n"
        "  SEP #$30\n"
        "  LDX.b #$07\n"
        ".save\n"
        "  LDA.b $00, X\n"
        "  PHA\n"
        "  DEX\n"
        "  BPL .save\n"
        "  LDX.b #$0F\n"
        ".rest\n"
        "  PLA\n"
        "  STA.b $00, X\n"
        "  DEX\n"
        "  BPL .rest\n"
        "  RTL\n",
    )
    assert any(
        "Stack underflow" in w["message"] for w in lint_underflow["warnings"]
    ), lint_underflow

    lint_width = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "LoopWidthMismatch:\n"
        "  SEP #$30\n"
        "  LDX.b #$03\n"
        ".save\n"
        "  LDA.b $00, X\n"
        "  PHA\n"
        "  DEX\n"
        "  BPL .save\n"
        "  REP #$20\n"
        "  LDX.b #$03\n"
        ".rest\n"
        "  PLA\n"
        "  STA.b $00, X\n"
        "  DEX\n"
        "  BPL .rest\n"
        "  SEP #$20\n"
        "  RTL\n",
    )
    assert lint_width["success"] is False, lint_width
    assert any(
        "Stack width mismatch at PLA" in e["message"] for e in lint_width["errors"]
    ), lint_width

    lint_unknown = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "UnknownBoundPushLoop:\n"
        "  SEP #$30\n"
        ".loop\n"
        "  LDA.b $00, X\n"
        "  PHA\n"
        "  DEX\n"
        "  BPL .loop\n"
        "  RTL\n",
    )
    assert any(
        "Stack imbalance" in w["message"] for w in lint_unknown["warnings"]
    ), lint_unknown
