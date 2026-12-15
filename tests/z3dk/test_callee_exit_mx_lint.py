#!/usr/bin/env python3
"""Tests for per-routine exit M/X summary propagation across JSR/JSL call sites."""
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
        asm_path = root / "callee_mx_test.asm"
        rom_path = root / "out.sfc"
        lint_path = root / "lint.json"
        asm_path.write_text(source)
        rom_path.write_bytes(b"\x00" * 0x80000)
        subprocess.check_call(
            [str(z3asm), str(asm_path), str(rom_path), "--emit=lint.json"],
            cwd=root,
        )
        return json.loads(lint_path.read_text())


def test_jsr_callee_returning_m16_clears_caller_immediate_mismatch(
    z3asm_path: pathlib.Path,
) -> None:
    # Example (Oracle Items/switch_hook.asm Beetle_PrepCamStep shape):
    # Caller enters JSR with M=8; callee exits with M=16; caller's 16-bit
    # immediates must no longer flag immediate-width-mismatch.
    lint_m16 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "CameraStep:\n"
        "  SEP #$20\n"
        "  JSR PrepCamStep\n"
        "  LDA.w #$0100\n"
        "  CMP.w #$0010\n"
        "  SEP #$20\n"
        "  RTS\n"
        "PrepCamStep:\n"
        "  REP #$20\n"
        "  LDA.w #$0000\n"
        "  RTS\n",
    )
    assert lint_m16["success"] is True, lint_m16
    assert lint_m16["errors"] == [], lint_m16

    # Companion 16->8 direction (Oracle Overworld/lyra_sea_quests.asm shape):
    # Caller enters JSR with M=16, X=16; callee exits with M=8, X=8.
    lint_mx8 = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "DrawQuest:\n"
        "  REP #$30\n"
        "  JSR DrawTileGuarded\n"
        "  LDA.b #$01\n"
        "  LDX.b #$02\n"
        "  RTS\n"
        "DrawTileGuarded:\n"
        "  SEP #$30\n"
        "  RTS\n",
    )
    assert lint_mx8["success"] is True, lint_mx8
    assert lint_mx8["errors"] == [], lint_mx8


def test_callee_defined_after_caller_and_multilevel_chain_propagates(
    z3asm_path: pathlib.Path,
) -> None:
    # Multi-level call chain (Oracle Menu/menu_debug.asm DrawHex16->DrawHex8->DrawNibble),
    # FastROM mirror JSL ($818000 -> $018000), and PHP/PLP-preserving wrapper.
    lint = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "TopCaller:\n"
        "  SEP #$20\n"
        "  JSR MidHelper\n"
        "  LDA.w #$1234\n"
        "  SEP #$20\n"
        "  JSR PreservingWrapper\n"
        "  LDA.b #$05\n"
        "  JSL FarM16Helper|$800000\n"
        "  LDA.w #$5678\n"
        "  SEP #$20\n"
        "  RTL\n"
        "MidHelper:\n"
        "  JSR LeafM16\n"
        "  RTS\n"
        "PreservingWrapper:\n"
        "  PHP\n"
        "  JSR LeafM16\n"
        "  PLP\n"
        "  RTS\n"
        "LeafM16:\n"
        "  REP #$20\n"
        "  RTS\n"
        "org $018000\n"
        "FarM16Helper:\n"
        "  REP #$20\n"
        "  RTL\n",
    )
    assert lint["success"] is True, lint
    assert lint["errors"] == [], lint


def test_callee_early_exit_preserved_plus_set8_agrees_only_when_caller_is_m8(
    z3asm_path: pathlib.Path,
) -> None:
    # Callee either exits early (preserving M) or enters M=16 and restores M=8.
    # For an M=8 caller both paths agree on M=8; for an M=16 caller M becomes unknown.
    lint_m8_caller = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "CallerM8:\n"
        "  SEP #$20\n"
        "  JSR MaybeWide\n"
        "  LDA.b #$01\n"
        "  RTS\n"
        "MaybeWide:\n"
        "  BEQ .early\n"
        "  REP #$20\n"
        "  LDA.w #$0001\n"
        "  SEP #$20\n"
        ".early\n"
        "  RTS\n",
    )
    assert lint_m8_caller["success"] is True, lint_m8_caller
    assert lint_m8_caller["errors"] == [], lint_m8_caller
    assert not any(
        "Immediate size depends on M flag" in w["message"]
        for w in lint_m8_caller["warnings"]
    ), lint_m8_caller

    lint_m16_caller = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "CallerM16:\n"
        "  REP #$20\n"
        "  JSR MaybeWide\n"
        "  LDA.b #$01\n"
        "  RTS\n"
        "MaybeWide:\n"
        "  BEQ .early\n"
        "  REP #$20\n"
        "  LDA.w #$0001\n"
        "  SEP #$20\n"
        ".early\n"
        "  RTS\n",
    )
    assert lint_m16_caller["errors"] == [], lint_m16_caller
    assert any(
        "Immediate size depends on M flag (unknown state)" in w["message"]
        for w in lint_m16_caller["warnings"]
    ), lint_m16_caller


def test_callee_hook_expected_exit_mx_respected_at_call_site(
    z3asm_path: pathlib.Path,
) -> None:
    # Callee dispatches via indirect JMP (no static RTS/RTL visible to CFG),
    # so @hook expected_exit_m/x must supply the exit M/X at the JSL call site.
    lint_ok = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "Caller:\n"
        "  SEP #$30\n"
        "  JSL JumpTableHelper\n"
        "  LDA.w #$1234\n"
        "  LDX.w #$5678\n"
        "  SEP #$30\n"
        "  RTL\n"
        "org $009000 ; @hook name=JumpTableHelper expected_exit_m=16 expected_exit_x=16\n"
        "JumpTableHelper:\n"
        "  JMP (.tbl, X)\n"
        ".tbl\n"
        "  dw .target\n"
        ".target\n"
        "  REP #$30\n"
        "  RTL\n",
    )
    assert lint_ok["success"] is True, lint_ok
    assert lint_ok["errors"] == [], lint_ok

    # Negative check: using an 8-bit immediate after an expected_exit_m=16 hook
    # must flag an immediate width mismatch (proving M=16 was applied, not unknown).
    lint_bad = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "BadCaller:\n"
        "  SEP #$30\n"
        "  JSL JumpTableHelper\n"
        "  LDA.b #$01\n"
        "  RTL\n"
        "org $009000 ; @hook name=JumpTableHelper expected_exit_m=16 expected_exit_x=16\n"
        "JumpTableHelper:\n"
        "  JMP (.tbl, X)\n"
        ".tbl\n"
        "  dw .target\n"
        ".target\n"
        "  REP #$30\n"
        "  RTL\n",
    )
    assert lint_bad["success"] is False, lint_bad
    assert any(
        "Immediate width mismatch" in e["message"]
        and "8-bit while M is 16-bit" in e["message"]
        for e in lint_bad["errors"]
    ), lint_bad


def test_control_real_8bit_immediate_under_m16_without_call_still_flags(
    z3asm_path: pathlib.Path,
) -> None:
    # Control 1: real 8-bit immediate under M=16 with no call still flags.
    lint_no_call = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "DirectBug:\n"
        "  REP #$20\n"
        "  LDA.b #$01\n"
        "  SEP #$20\n"
        "  RTL\n",
    )
    assert lint_no_call["success"] is False, lint_no_call
    assert any(
        "Immediate width mismatch" in e["message"]
        and "8-bit while M is 16-bit" in e["message"]
        for e in lint_no_call["errors"]
    ), lint_no_call

    # Control 2: real 8-bit immediate bug after calling an M=16-returning routine
    # is now caught instead of being masked by the pre-call SEP #$20.
    lint_post_call_bug = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "PostCallBug:\n"
        "  SEP #$20\n"
        "  JSR ReturnsM16\n"
        "  LDA.b #$01\n"
        "  SEP #$20\n"
        "  RTS\n"
        "ReturnsM16:\n"
        "  REP #$20\n"
        "  RTS\n",
    )
    assert lint_post_call_bug["success"] is False, lint_post_call_bug
    assert any(
        "Immediate width mismatch" in e["message"]
        and "8-bit while M is 16-bit" in e["message"]
        for e in lint_post_call_bug["errors"]
    ), lint_post_call_bug


def test_control_callee_with_disagreeing_exits_gives_unknown_not_guess(
    z3asm_path: pathlib.Path,
) -> None:
    # Control: a routine whose return paths disagree on M (one M=8, one M=16)
    # must make M unknown at the call site, not guess M=8 or M=16.
    for caller_body in (
        "  REP #$20\n  JSR DisagreeCallee\n  LDA.b #$01\n  RTS\n",
        "  SEP #$20\n  JSR DisagreeCallee\n  LDA.w #$1234\n  RTS\n",
    ):
        lint = _lint(
            z3asm_path,
            "lorom\n"
            "org $008000\n"
            "Caller:\n"
            + caller_body
            + "DisagreeCallee:\n"
            "  BEQ .wide\n"
            "  SEP #$20\n"
            "  RTS\n"
            ".wide\n"
            "  REP #$20\n"
            "  RTS\n",
        )
        assert lint["errors"] == [], lint
        assert any(
            "Immediate size depends on M flag (unknown state)" in w["message"]
            for w in lint["warnings"]
        ), lint


def test_callee_exit_mx_updates_stack_width_tracking(
    z3asm_path: pathlib.Path,
) -> None:
    # Caller pushes 16-bit A, enters M=8, calls M=16-returning callee, then pulls A:
    # must not emit a false Stack width mismatch.
    lint_ok = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "BalancedAcrossCall:\n"
        "  REP #$20\n"
        "  PHA\n"
        "  SEP #$20\n"
        "  JSR ReturnsM16\n"
        "  PLA\n"
        "  SEP #$20\n"
        "  RTS\n"
        "ReturnsM16:\n"
        "  REP #$20\n"
        "  RTS\n",
    )
    assert lint_ok["success"] is True, lint_ok
    assert lint_ok["errors"] == [], lint_ok

    # Control: pushing 8-bit A then pulling 16-bit A after M=16-returning callee
    # catches the real Stack width mismatch at PLA.
    lint_bad = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "MismatchedAcrossCall:\n"
        "  SEP #$20\n"
        "  PHA\n"
        "  JSR ReturnsM16\n"
        "  PLA\n"
        "  SEP #$20\n"
        "  RTS\n"
        "ReturnsM16:\n"
        "  REP #$20\n"
        "  RTS\n",
    )
    assert lint_bad["success"] is False, lint_bad
    assert any("Stack width mismatch at PLA" in e["message"] for e in lint_bad["errors"]), lint_bad


_SHARED_HELPER_WITH_SITE_CONTRACT = (
    "lorom\n"
    "org $008000 ; @hook name=SiteA kind=jsl target=Helper expected_m=16 "
    "expected_x=16 expected_exit_m=16 expected_exit_x=16\n"
    "  JSL Helper\n"
    "org $018000\n"
    "Caller:\n"
    "{caller}"
    "Helper:\n"
    "  LDA.l $7EF000,X\n"
    "  RTL\n"
)


def test_hook_site_contract_does_not_override_target_own_exit_summary(
    z3asm_path: pathlib.Path,
) -> None:
    # Example (Oracle Dungeons/expanded_rooms.asm OOSR2_ReadRoomFlags shape):
    # a hook site's expected_exit_m/x=16 is forwarded to its JSL target, but the
    # target preserves M/X. Another caller in M=8/X=8 keeps M=8 after the call.
    lint = _lint(
        z3asm_path,
        _SHARED_HELPER_WITH_SITE_CONTRACT.replace(
            "{caller}", "  SEP #$30\n  JSL Helper\n  LDA.b #$01\n  RTL\n"
        ),
    )
    assert lint["errors"] == [], lint


def test_control_hook_site_contract_target_keeps_m16_caller_checks(
    z3asm_path: pathlib.Path,
) -> None:
    # Control: an M=16 caller of the same preserving target still flags a real
    # 8-bit immediate after the call.
    lint = _lint(
        z3asm_path,
        _SHARED_HELPER_WITH_SITE_CONTRACT.replace(
            "{caller}", "  REP #$30\n  JSL Helper\n  LDA.b #$01\n  RTL\n"
        ),
    )
    assert any(
        "Immediate width mismatch" in e["message"]
        and "8-bit while M is 16-bit" in e["message"]
        for e in lint["errors"]
    ), lint
