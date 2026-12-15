#!/usr/bin/env python3
"""Regression tests for PHA/PHX/PHY : PLB DBR value loads in CFG stack lint (L474)."""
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
        asm_path = root / "pha_plb_dbr_test.asm"
        rom_path = root / "out.sfc"
        lint_path = root / "lint.json"
        asm_path.write_text(source)
        rom_path.write_bytes(b"\x00" * 0x80000)
        subprocess.check_call(
            [str(z3asm), str(asm_path), str(rom_path), "--emit=lint.json"],
            cwd=root,
        )
        return json.loads(lint_path.read_text())


def test_pha_phx_phy_plb_dbr_loads_no_phb_imbalance(
    z3asm_path: pathlib.Path,
) -> None:
    # Example 1 (Oracle Items/abyss_gbc_items_fx.asm:446 and
    # Dungeons/d3_prison_patrol.asm:452): PHB : LDA #$00 : PHA : PLB ... PLB.
    lint_saved = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "AbyssAndPatrolStyleDbrLoad:\n"
        "  PHP\n"
        "  PHX\n"
        "  PHY\n"
        "  PHB\n"
        "  SEP #$20\n"
        "  LDA.b #$00\n"
        "  PHA\n"
        "  PLB\n"
        "  NOP\n"
        "  PLB\n"
        "  PLY\n"
        "  PLX\n"
        "  PLP\n"
        "  RTL\n",
    )
    assert lint_saved["success"] is True, lint_saved
    assert lint_saved["errors"] == [], lint_saved
    assert not any(
        "PHB/PLB" in w["message"] or "Stack" in w["message"]
        for w in lint_saved["warnings"]
    ), lint_saved

    # Example 2: standalone LDA #$7E : PHA : PLB without PHB.
    lint_standalone = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "StandalonePhaPlbDbrLoad:\n"
        "  SEP #$20\n"
        "  LDA.b #$7E\n"
        "  PHA\n"
        "  PLB\n"
        "  NOP\n"
        "  RTL\n",
    )
    assert lint_standalone["success"] is True, lint_standalone
    assert lint_standalone["errors"] == [], lint_standalone
    assert not any(
        "PHB/PLB" in w["message"] or "Stack" in w["message"]
        for w in lint_standalone["warnings"]
    ), lint_standalone

    # Example 3: 8-bit PHX : PLB and PHY : PLB value loads inside PHB ... PLB.
    lint_xy = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PhxPhyPlbDbrLoads:\n"
        "  SEP #$10\n"
        "  PHB\n"
        "  LDX.b #$00\n"
        "  PHX\n"
        "  PLB\n"
        "  LDY.b #$7E\n"
        "  PHY\n"
        "  PLB\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert lint_xy["success"] is True, lint_xy
    assert lint_xy["errors"] == [], lint_xy
    assert not any(
        "PHB/PLB" in w["message"] or "Stack" in w["message"]
        for w in lint_xy["warnings"]
    ), lint_xy

    # Example 4: multiple PHA : PLB DBR switches inside one PHB ... PLB block.
    lint_multi = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "MultipleDbrSwitches:\n"
        "  SEP #$20\n"
        "  PHB\n"
        "  LDA.b #$00\n"
        "  PHA\n"
        "  PLB\n"
        "  LDA.b #$7E\n"
        "  PHA\n"
        "  PLB\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert lint_multi["success"] is True, lint_multi
    assert lint_multi["errors"] == [], lint_multi
    assert not any(
        "PHB/PLB" in w["message"] or "Stack" in w["message"]
        for w in lint_multi["warnings"]
    ), lint_multi


def test_phb_with_pha_plb_missing_restore_flags_phb_imbalance(
    z3asm_path: pathlib.Path,
) -> None:
    # Precision check (L474): PHA : PLB does not satisfy an outer PHB, so
    # forgetting the restoring epilogue PLB now reports PHB/PLB imbalance
    # (pushes=1, pulls=0) instead of being masked by the value-load PLB.
    lint_missing = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "MissingRestorePlbAfterPhaPlb:\n"
        "  SEP #$20\n"
        "  PHB\n"
        "  LDA.b #$1D\n"
        "  PHA\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert any(
        "PHB/PLB imbalance" in w["message"] and "pushes=1, pulls=0" in w["message"]
        for w in lint_missing["warnings"]
    ), lint_missing

    # Misordered restore: PLB pops the saved X byte and PLX pops the bank byte.
    # Both widths are 8-bit, so only the PHB/PLB count can catch it; base
    # counted the PLB as a bank restore and reported nothing.
    lint_misordered = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "MisorderedPhbPhxRestore:\n"
        "  SEP #$30\n"
        "  PHB\n"
        "  PHX\n"
        "  PLB\n"
        "  PLX\n"
        "  RTL\n",
    )
    assert any(
        "PHB/PLB imbalance" in w["message"] and "pushes=1, pulls=0" in w["message"]
        for w in lint_misordered["warnings"]
    ), lint_misordered


def test_pha_plb_controls_unmatched_phb_underflow_and_width_mismatch(
    z3asm_path: pathlib.Path,
) -> None:
    # Both-ways controls: real PHB/PLB bugs, underflows, and 16-bit push width
    # mismatches keep flagging on both unpatched and patched builds.
    lint_unmatched = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "UnmatchedPhb:\n"
        "  PHB\n"
        "  NOP\n"
        "  RTL\n",
    )
    assert any(
        "PHB/PLB imbalance" in w["message"] for w in lint_unmatched["warnings"]
    ), lint_unmatched

    lint_phb_phk_leaky = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PhbPhkMissingRestore:\n"
        "  PHB\n"
        "  PHK\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert any(
        "PHB/PLB imbalance" in w["message"] for w in lint_phb_phk_leaky["warnings"]
    ), lint_phb_phk_leaky

    lint_bare_plb = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "BarePlbUnderflow:\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert any(
        "Stack underflow" in w["message"] for w in lint_bare_plb["warnings"]
    ), lint_bare_plb
    assert any(
        "PHB/PLB imbalance" in w["message"] for w in lint_bare_plb["warnings"]
    ), lint_bare_plb

    lint_extra_plb = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "ExtraPlbAfterPhaPlbRestore:\n"
        "  SEP #$20\n"
        "  PHB\n"
        "  LDA.b #$00\n"
        "  PHA\n"
        "  PLB\n"
        "  PLB\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert any(
        "Stack underflow" in w["message"] for w in lint_extra_plb["warnings"]
    ), lint_extra_plb
    assert any(
        "PHB/PLB imbalance" in w["message"] for w in lint_extra_plb["warnings"]
    ), lint_extra_plb

    lint_wide_pha = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "WidePhaPlbMismatch:\n"
        "  REP #$20\n"
        "  LDA.w #$0000\n"
        "  PHA\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert lint_wide_pha["success"] is False, lint_wide_pha
    assert any(
        "Stack width mismatch at PLB" in e["message"] for e in lint_wide_pha["errors"]
    ), lint_wide_pha

    lint_wide_phx = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "WidePhxPlbMismatch:\n"
        "  REP #$10\n"
        "  LDX.w #$0000\n"
        "  PHX\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert lint_wide_phx["success"] is False, lint_wide_phx
    assert any(
        "Stack width mismatch at PLB" in e["message"] for e in lint_wide_phx["errors"]
    ), lint_wide_phx
