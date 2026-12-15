#!/usr/bin/env python3
"""Tests for Z3DK-3: intra-procedural M/X width, stack-balance, call/return, and @hook exit CFG linter."""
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


def _lint(
    z3asm: pathlib.Path, source: str, extra_args: list[str] | None = None
) -> dict:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        asm_path = root / "cfg_test.asm"
        rom_path = root / "out.sfc"
        lint_path = root / "lint.json"
        asm_path.write_text(source)
        rom_path.write_bytes(b"\x00" * 0x80000)
        cmd = [str(z3asm), str(asm_path), str(rom_path), "--emit=lint.json"]
        if extra_args:
            cmd.extend(extra_args)
        subprocess.check_call(cmd, cwd=root)
        return json.loads(lint_path.read_text())


def test_stack_width_mismatch_pha_pla_and_phy_ply_caught(z3asm_path: pathlib.Path) -> None:
    lint = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "BadA:\n"
        "  REP #$20\n"
        "  PHA\n"
        "  SEP #$20\n"
        "  PLA\n"
        "  RTL\n",
    )
    assert lint["success"] is False, lint
    assert any("Stack width mismatch at PLA" in e["message"] for e in lint["errors"]), lint

    lint_x = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "BadY:\n"
        "  REP #$10\n"
        "  PHY\n"
        "  SEP #$10\n"
        "  PLY\n"
        "  RTL\n",
    )
    assert lint_x["success"] is False, lint_x
    assert any("Stack width mismatch at PLY" in e["message"] for e in lint_x["errors"]), lint_x

    # Matching 16-bit push and pull must pass cleanly.
    lint_ok = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "GoodA:\n"
        "  REP #$20\n"
        "  PHA\n"
        "  PLA\n"
        "  SEP #$20\n"
        "  RTL\n",
    )
    assert lint_ok["success"] is True, lint_ok
    assert lint_ok["errors"] == [], lint_ok


def test_immediate_width_desync_caught_for_m_and_x(z3asm_path: pathlib.Path) -> None:
    # 16-bit immediate under M=8
    lint_m8 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "  SEP #$20\n"
        "  LDA #$1234\n"
        "  RTL\n",
    )
    assert lint_m8["success"] is False, lint_m8
    assert any(
        "Immediate width mismatch" in e["message"] and "16-bit while M is 8-bit" in e["message"]
        for e in lint_m8["errors"]
    ), lint_m8

    # 8-bit immediate under M=16
    lint_m16 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "  REP #$20\n"
        "  LDA #$01\n"
        "  SEP #$20\n"
        "  RTL\n",
    )
    assert lint_m16["success"] is False, lint_m16
    assert any(
        "Immediate width mismatch" in e["message"] and "8-bit while M is 16-bit" in e["message"]
        for e in lint_m16["errors"]
    ), lint_m16

    # 16-bit immediate under X=8
    lint_x8 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "  SEP #$10\n"
        "  LDX #$1234\n"
        "  RTL\n",
    )
    assert lint_x8["success"] is False, lint_x8
    assert any(
        "Immediate width mismatch" in e["message"] and "16-bit while X is 8-bit" in e["message"]
        for e in lint_x8["errors"]
    ), lint_x8

    # Matching widths must produce 0 errors
    lint_ok = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "  REP #$30\n"
        "  LDA #$1234\n"
        "  LDX #$5678\n"
        "  SEP #$30\n"
        "  LDA #$01\n"
        "  LDX #$02\n"
        "  RTL\n",
    )
    assert lint_ok["success"] is True, lint_ok
    assert lint_ok["errors"] == [], lint_ok


def test_phb_plb_phk_and_phk_per_handling(z3asm_path: pathlib.Path) -> None:
    # Unbalanced PHB without PLB -> warning
    lint_bad = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "Leaky:\n"
        "  PHB\n"
        "  NOP\n"
        "  RTL\n",
    )
    assert any("PHB/PLB imbalance" in w["message"] for w in lint_bad["warnings"]), lint_bad

    # Balanced PHB : PHK : PLB ... PLB -> no PHB/PLB or stack warnings
    lint_good = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "GoodBank:\n"
        "  PHB\n"
        "  PHK\n"
        "  PLB\n"
        "  NOP\n"
        "  PLB\n"
        "  RTL\n",
    )
    assert lint_good["errors"] == [], lint_good
    assert not any(
        "PHB/PLB" in w["message"] or "Stack" in w["message"]
        for w in lint_good["warnings"]
    ), lint_good

    # PHK : PER synthetic RTL trampoline -> no PHB/PLB or stack warnings
    lint_trampoline = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "Trampoline:\n"
        "  PHK\n"
        "  PER .ret-1\n"
        "  JMP LongSub\n"
        ".ret\n"
        "  RTL\n"
        "LongSub:\n"
        "  NOP\n"
        "  RTL\n",
    )
    assert lint_trampoline["errors"] == [], lint_trampoline
    assert not any(
        "PHB/PLB" in w["message"] or "Stack" in w["message"]
        for w in lint_trampoline["warnings"]
    ), lint_trampoline


def test_call_return_kind_mismatch_caught(z3asm_path: pathlib.Path) -> None:
    # JSR -> RTL routine must error
    lint_jsr_rtl = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "Caller:\n"
        "  JSR LongCallee\n"
        "  RTL\n"
        "LongCallee:\n"
        "  NOP\n"
        "  RTL\n",
    )
    assert lint_jsr_rtl["success"] is False, lint_jsr_rtl
    assert any("JSR targets" in e["message"] and "RTL instead of RTS" in e["message"] for e in lint_jsr_rtl["errors"]), lint_jsr_rtl

    # JSL -> RTS routine must error
    lint_jsl_rts = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "Caller:\n"
        "  JSL NearCallee\n"
        "  RTL\n"
        "NearCallee:\n"
        "  NOP\n"
        "  RTS\n",
    )
    assert lint_jsl_rts["success"] is False, lint_jsl_rts
    assert any("JSL targets" in e["message"] and "RTS instead of RTL" in e["message"] for e in lint_jsl_rts["errors"]), lint_jsl_rts

    # Matching JSR->RTS and JSL->RTL must pass
    lint_ok = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "Caller:\n"
        "  JSR NearCallee\n"
        "  JSL LongCallee\n"
        "  RTL\n"
        "NearCallee:\n"
        "  RTS\n"
        "LongCallee:\n"
        "  RTL\n",
    )
    assert lint_ok["success"] is True, lint_ok
    assert lint_ok["errors"] == [], lint_ok


def test_hook_expected_exit_m_and_x_contracts(z3asm_path: pathlib.Path) -> None:
    # Hook stub JSL -> routine exits with M=16 when expected_exit_m=8 -> error
    lint_fail = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000 : JSL MyHook ; @hook name=MyHook expected_m=8 expected_exit_m=8\n"
        "org $009000\n"
        "MyHook:\n"
        "  REP #$20\n"
        "  LDA #$1234\n"
        "  RTL\n",
    )
    assert lint_fail["success"] is False, lint_fail
    assert any(
        "MyHook" in e["message"] and "M=16-bit" in e["message"] and "expected_exit_m=8" in e["message"]
        for e in lint_fail["errors"]
    ), lint_fail

    # Restoring M=8 via SEP #$20 passes
    lint_ok_sep = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000 : JSL MyHook ; @hook name=MyHook expected_m=8 expected_exit_m=8\n"
        "org $009000\n"
        "MyHook:\n"
        "  REP #$20\n"
        "  LDA #$1234\n"
        "  SEP #$20\n"
        "  RTL\n",
    )
    assert lint_ok_sep["success"] is True, lint_ok_sep
    assert lint_ok_sep["errors"] == [], lint_ok_sep

    # Restoring M=8 via PHP / PLP passes
    lint_ok_plp = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000 : JSL MyHook ; @hook name=MyHook expected_m=8 expected_exit_m=8\n"
        "org $009000\n"
        "MyHook:\n"
        "  PHP\n"
        "  REP #$20\n"
        "  LDA #$1234\n"
        "  PLP\n"
        "  RTL\n",
    )
    assert lint_ok_plp["success"] is True, lint_ok_plp
    assert lint_ok_plp["errors"] == [], lint_ok_plp

    # Branching path where only one branch exits with M=16 still gets caught
    lint_branch_fail = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000 ; @hook name=BranchHook expected_m=8 expected_exit_m=8\n"
        "BranchHook:\n"
        "  CMP #$00\n"
        "  BEQ .bad_path\n"
        "  RTL\n"
        ".bad_path\n"
        "  REP #$20\n"
        "  RTL\n",
    )
    assert lint_branch_fail["success"] is False, lint_branch_fail
    assert any(
        "BranchHook" in e["message"] and "M=16-bit" in e["message"]
        for e in lint_branch_fail["errors"]
    ), lint_branch_fail


def test_unannotated_entry_immediates_suppress_false_positives(
    z3asm_path: pathlib.Path,
) -> None:
    # Pattern 1 (false-positive fix): unannotated helper/vanilla entries and
    # PHP/PLP restoring an unexplicit entry width must not trigger spurious
    # immediate-width-mismatch errors on 16-bit immediates.
    lint_unannotated = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "Caller:\n"
        "  REP #$30\n"
        "  JSR Helper16\n"
        "  SEP #$30\n"
        "  RTL\n"
        "Helper16:\n"
        "  LDA.w #$00FF\n"
        "  CMP.w #$0065\n"
        "  LDX.w #$42A0\n"
        "  RTS\n"
        "org $009000\n"
        "UnannotatedVanillaPatch:\n"
        "  PHP\n"
        "  REP #$20\n"
        "  LDA.w #$1234\n"
        "  PLP\n"
        "  LDA.w #$5678\n"
        "  RTL\n",
    )
    assert lint_unannotated["success"] is True, lint_unannotated
    assert lint_unannotated["errors"] == [], lint_unannotated


def test_explicit_width_immediate_mismatch_controls(
    z3asm_path: pathlib.Path,
) -> None:
    # Control 1 (real bug shape from Oracle Menu/menu_hud_cache.asm:293-300):
    # CFG join reached with M=8 on one edge and explicit REP #$20 (M=16) on the
    # fallthrough edge must still flag an 8-bit immediate mismatch.
    lint_join_bug = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "HudRupeeJoinBug:\n"
        "  SEP #$20\n"
        "  LDA.l $7EC9D0\n"
        "  CMP.b #$5A\n"
        "  BNE .draw\n"
        "  REP #$20\n"
        "  LDA.l $7EF362\n"
        "  CMP.l $7EC9D2\n"
        "  BEQ .done\n"
        ".draw\n"
        "  LDA.b #$01\n"
        "  STA.l $7EC9D7\n"
        "  REP #$30\n"
        ".done\n"
        "  SEP #$30\n"
        "  RTL\n",
    )
    assert lint_join_bug["success"] is False, lint_join_bug
    assert any(
        "Immediate width mismatch" in e["message"]
        and "8-bit while M is 16-bit" in e["message"]
        for e in lint_join_bug["errors"]
    ), lint_join_bug

    # Control 2: explicit @hook expected_m=8 still flags a 16-bit immediate.
    lint_hook_mismatch = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000 : JSL BadHook ; @hook name=BadHook expected_m=8\n"
        "org $009000\n"
        "BadHook:\n"
        "  LDA.w #$1234\n"
        "  RTL\n",
    )
    assert lint_hook_mismatch["success"] is False, lint_hook_mismatch
    assert any(
        "Immediate width mismatch" in e["message"]
        and "16-bit while M is 8-bit" in e["message"]
        for e in lint_hook_mismatch["errors"]
    ), lint_hook_mismatch

    # Control 3: explicit SEP #$20 restored across PHP/REP/PLP still flags.
    lint_plp_mismatch = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "ExplicitPlpMismatch:\n"
        "  SEP #$20\n"
        "  PHP\n"
        "  REP #$20\n"
        "  LDA.w #$1234\n"
        "  PLP\n"
        "  LDA.w #$5678\n"
        "  RTL\n",
    )
    assert lint_plp_mismatch["success"] is False, lint_plp_mismatch
    assert any(
        "Immediate width mismatch" in e["message"]
        and "16-bit while M is 8-bit" in e["message"]
        for e in lint_plp_mismatch["errors"]
    ), lint_plp_mismatch


def test_cli_lint_width_flags_count_as_explicit_at_entry(
    z3asm_path: pathlib.Path,
) -> None:
    # Example (L439 item 1): user-passed --lint-m-width / --lint-x-width count
    # as explicit widths at routine entry and catch immediate-width mismatches.
    lint_m8 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "EntryM8:\n"
        "  LDA.w #$1234\n"
        "  RTL\n",
        extra_args=["--lint-m-width=8"],
    )
    assert lint_m8["success"] is False, lint_m8
    assert any(
        "Immediate width mismatch" in e["message"]
        and "16-bit while M is 8-bit" in e["message"]
        for e in lint_m8["errors"]
    ), lint_m8

    lint_m16 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "EntryM16:\n"
        "  LDA.b #$01\n"
        "  RTL\n",
        extra_args=["--lint-m-width=16"],
    )
    assert lint_m16["success"] is False, lint_m16
    assert any(
        "Immediate width mismatch" in e["message"]
        and "8-bit while M is 16-bit" in e["message"]
        for e in lint_m16["errors"]
    ), lint_m16

    lint_x8 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "EntryX8:\n"
        "  LDX.w #$1234\n"
        "  RTL\n",
        extra_args=["--lint-x-width=8"],
    )
    assert lint_x8["success"] is False, lint_x8
    assert any(
        "Immediate width mismatch" in e["message"]
        and "16-bit while X is 8-bit" in e["message"]
        for e in lint_x8["errors"]
    ), lint_x8

    lint_x16 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "EntryX16:\n"
        "  LDX.b #$01\n"
        "  RTL\n",
        extra_args=["--lint-x-width=16"],
    )
    assert lint_x16["success"] is False, lint_x16
    assert any(
        "Immediate width mismatch" in e["message"]
        and "8-bit while X is 16-bit" in e["message"]
        for e in lint_x16["errors"]
    ), lint_x16

    # Explicit CLI entry width survives PHP / REP / PLP restoration.
    lint_plp = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "EntryM8Plp:\n"
        "  PHP\n"
        "  REP #$20\n"
        "  LDA.w #$1234\n"
        "  PLP\n"
        "  LDA.w #$5678\n"
        "  RTL\n",
        extra_args=["--lint-m-width=8"],
    )
    assert lint_plp["success"] is False, lint_plp
    assert any(
        "Immediate width mismatch" in e["message"]
        and "16-bit while M is 8-bit" in e["message"]
        for e in lint_plp["errors"]
    ), lint_plp


def test_cli_lint_width_flags_matching_and_default_controls(
    z3asm_path: pathlib.Path,
) -> None:
    # Control (both-ways): matching --lint-m-width/--lint-x-width, omitted CLI
    # flags (unannotated entry), and @hook override all remain clean.
    src = (
        "lorom\n"
        "org $008000\n"
        "WideEntry:\n"
        "  LDA.w #$1234\n"
        "  LDX.w #$5678\n"
        "  RTL\n"
    )
    lint_matching = _lint(
        z3asm_path, src, extra_args=["--lint-m-width=16", "--lint-x-width=16"]
    )
    assert lint_matching["success"] is True, lint_matching
    assert lint_matching["errors"] == [], lint_matching

    lint_default = _lint(z3asm_path, src)
    assert lint_default["success"] is True, lint_default
    assert lint_default["errors"] == [], lint_default

    lint_hook_override = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000 : JSL WideHook ; @hook name=WideHook expected_m=16\n"
        "org $009000\n"
        "WideHook:\n"
        "  LDA.w #$1234\n"
        "  RTL\n",
        extra_args=["--lint-m-width=8"],
    )
    assert lint_hook_override["success"] is True, lint_hook_override
    assert lint_hook_override["errors"] == [], lint_hook_override


def test_jsl_stub_with_post_call_code_checks_stub_exit_not_callee(
    z3asm_path: pathlib.Path,
) -> None:
    # Example A (Oracle Dungeons/sky_elevation.asm:58-61 shape):
    # kind=jsl stub restores M=8 via `SEP #$20 : RTS` after JSL; the callee's
    # RTL exits M=16 by design and must not be flagged against expected_exit_m=8.
    lint_ok = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000 ; @hook name=SkyStub kind=jsl expected_m=8 expected_exit_m=8 protected_size=10\n"
        "  JSL SkyCallee\n"
        "  SEP #$20\n"
        "  RTS\n"
        "  NOP #3\n"
        "org $009000\n"
        "SkyCallee:\n"
        "  REP #$20\n"
        "  LDA #$1234\n"
        "  RTL\n",
    )
    assert lint_ok["success"] is True, lint_ok
    assert lint_ok["errors"] == [], lint_ok

    # Example B: the stub's own exit is still checked against expected_exit_m=8.
    lint_bad_stub = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000 ; @hook name=BadStubExit kind=jsl expected_m=8 expected_exit_m=8\n"
        "  JSL CleanCallee\n"
        "  REP #$20\n"
        "  RTS\n"
        "org $009000\n"
        "CleanCallee:\n"
        "  RTL\n",
    )
    assert lint_bad_stub["success"] is False, lint_bad_stub
    assert any(
        "BadStubExit" in e["message"]
        and "$008006" in e["message"]
        and "M=16-bit" in e["message"]
        and "expected_exit_m=8" in e["message"]
        for e in lint_bad_stub["errors"]
    ), lint_bad_stub

    # Control A: direct kind=jsl stub with no post-call code still enforces
    # expected_exit_m=8 on the callee's RTL.
    lint_direct = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000 : JSL BadCallee ; @hook name=DirectJsl kind=jsl expected_m=8 expected_exit_m=8\n"
        "org $009000\n"
        "BadCallee:\n"
        "  REP #$20\n"
        "  LDA #$1234\n"
        "  RTL\n",
    )
    assert lint_direct["success"] is False, lint_direct
    assert any(
        "DirectJsl" in e["message"]
        and "M=16-bit" in e["message"]
        and "expected_exit_m=8" in e["message"]
        for e in lint_direct["errors"]
    ), lint_direct

    # Control B: an adjacent unannotated org right at hook+4 must not be
    # mistaken for post-call code of a 4-byte JSL stub.
    lint_adjacent = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000 : JSL BadCallee ; @hook name=AdjJsl kind=jsl expected_m=8 expected_exit_m=8\n"
        "org $008004\n"
        "  LDA #$01\n"
        "org $009000\n"
        "BadCallee:\n"
        "  REP #$20\n"
        "  LDA #$1234\n"
        "  RTL\n",
    )
    assert lint_adjacent["success"] is False, lint_adjacent
    assert any(
        "AdjJsl" in e["message"]
        and "M=16-bit" in e["message"]
        and "expected_exit_m=8" in e["message"]
        for e in lint_adjacent["errors"]
    ), lint_adjacent

    # Control C: NOP padding after JSL is not post-call exit-restoring code.
    lint_nop_pad = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000 ; @hook name=NopPadJsl kind=jsl expected_m=8 expected_exit_m=8\n"
        "  JSL BadCallee\n"
        "  NOP #4\n"
        "org $009000\n"
        "BadCallee:\n"
        "  REP #$20\n"
        "  LDA #$1234\n"
        "  RTL\n",
    )
    assert lint_nop_pad["success"] is False, lint_nop_pad
    assert any(
        "NopPadJsl" in e["message"]
        and "M=16-bit" in e["message"]
        and "expected_exit_m=8" in e["message"]
        for e in lint_nop_pad["errors"]
    ), lint_nop_pad
