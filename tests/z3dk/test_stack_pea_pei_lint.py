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


def test_real_stack_bugs_around_pea_pei_still_caught(z3asm_path: pathlib.Path) -> None:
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
    assert any("Stack underflow" in w["message"] for w in lint_underflow["warnings"]), lint_underflow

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
