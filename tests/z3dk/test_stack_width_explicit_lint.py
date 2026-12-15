#!/usr/bin/env python3
"""Regression tests for explicitness-aware stack-width-mismatch lint (L473)."""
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
        asm_path = root / "stack_explicit_test.asm"
        rom_path = root / "out.sfc"
        lint_path = root / "lint.json"
        asm_path.write_text(source)
        rom_path.write_bytes(b"\x00" * 0x80000)
        cmd = [str(z3asm), str(asm_path), str(rom_path), "--emit=lint.json"]
        if extra_args:
            cmd.extend(extra_args)
        subprocess.check_call(cmd, cwd=root)
        return json.loads(lint_path.read_text())


def test_default_width_pha_pulled_after_explicit_m16_callee_or_rep(
    z3asm_path: pathlib.Path,
) -> None:
    # Example (Oracle Masks/mask_routines.asm:2225-2261 and
    # Dungeons/Objects/minecart_track_objects.asm:243-247 shape):
    # PHA at default (non-explicit) entry width pulled after a callee that
    # exits with explicit M=16 must not report stack-width-mismatch.
    lint_callee = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "HelperM16:\n"
        "  LDA.b $00\n"
        "  PHA\n"
        "  JSR CalleeReturnsM16\n"
        "  PLA\n"
        "  STA.b $00\n"
        "  RTL\n"
        "CalleeReturnsM16:\n"
        "  REP #$20\n"
        "  RTS\n",
    )
    assert lint_callee["success"] is True, lint_callee
    assert lint_callee["errors"] == [], lint_callee
    assert not any(
        "Stack" in w["message"] for w in lint_callee["warnings"]
    ), lint_callee

    # Same rule for a default-width PHA followed by direct REP #$20 : PLA.
    lint_rep = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "UnannotatedRepThenPla:\n"
        "  PHA\n"
        "  REP #$20\n"
        "  PLA\n"
        "  RTL\n",
    )
    assert lint_rep["success"] is True, lint_rep
    assert lint_rep["errors"] == [], lint_rep
    assert not any(
        "Stack" in w["message"] for w in lint_rep["warnings"]
    ), lint_rep


def test_default_width_phx_phy_pulled_after_explicit_x16(
    z3asm_path: pathlib.Path,
) -> None:
    # PHX/PHY track x_explicit independently of m_explicit: SEP #$20 makes M
    # explicit while X stays at its default non-explicit entry width.
    lint_rep_x = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "UnannotatedXySave:\n"
        "  SEP #$20\n"
        "  PHX\n"
        "  PHY\n"
        "  REP #$10\n"
        "  PLY\n"
        "  PLX\n"
        "  RTL\n",
    )
    assert lint_rep_x["success"] is True, lint_rep_x
    assert lint_rep_x["errors"] == [], lint_rep_x
    assert not any(
        "Stack" in w["message"] for w in lint_rep_x["warnings"]
    ), lint_rep_x

    lint_callee_x = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "CallerDefaultX:\n"
        "  PHX\n"
        "  JSR CalleeReturnsX16\n"
        "  PLX\n"
        "  RTL\n"
        "CalleeReturnsX16:\n"
        "  REP #$10\n"
        "  RTS\n",
    )
    assert lint_callee_x["success"] is True, lint_callee_x
    assert lint_callee_x["errors"] == [], lint_callee_x
    assert not any(
        "Stack" in w["message"] for w in lint_callee_x["warnings"]
    ), lint_callee_x


def test_explicit_push_pulled_at_non_explicit_width_suppressed(
    z3asm_path: pathlib.Path,
) -> None:
    # Symmetric requirement: both push and pull must be explicit.
    # Case A: fixed-width 2-byte PEI popped by PLA at default non-explicit M.
    lint_pei = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "UnannotatedPeiPla:\n"
        "  PEI ($0A)\n"
        "  PLA\n"
        "  STA.b $0A\n"
        "  RTL\n",
    )
    assert lint_pei["success"] is True, lint_pei
    assert lint_pei["errors"] == [], lint_pei
    assert not any(
        "Stack" in w["message"] for w in lint_pei["warnings"]
    ), lint_pei

    # Case B: explicit 16-bit PHA popped after a callee whose return paths
    # disagree on M (leaving M unknown/non-explicit).
    lint_unknown_pull = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "ExplicitPushUnknownPull:\n"
        "  REP #$20\n"
        "  PHA\n"
        "  JSR DisagreeM\n"
        "  PLA\n"
        "  RTL\n"
        "DisagreeM:\n"
        "  BEQ .wide\n"
        "  SEP #$20\n"
        "  RTS\n"
        ".wide\n"
        "  REP #$20\n"
        "  RTS\n",
    )
    assert lint_unknown_pull["success"] is True, lint_unknown_pull
    assert lint_unknown_pull["errors"] == [], lint_unknown_pull
    assert not any(
        "Stack" in w["message"] for w in lint_unknown_pull["warnings"]
    ), lint_unknown_pull


def test_phk_phb_pla_requires_equal_width_to_consume_bank_push(
    z3asm_path: pathlib.Path,
) -> None:
    # After a disagreeing callee under --lint-m-width=16, PLA falls back to
    # non-explicit 16-bit width (2 bytes != 1 byte bank push): must not flag
    # stack-width-mismatch, and must NOT consume the PHB/PHK push either.
    for op_name in ("PHB", "PHK"):
        lint = _lint(
            z3asm_path,
            "lorom\n"
            "org $008000\n"
            f"{op_name}UnknownM16Pla:\n"
            f"  {op_name}\n"
            "  JSR DisagreeM\n"
            "  PLA\n"
            "  RTL\n"
            "DisagreeM:\n"
            "  BEQ .wide\n"
            "  SEP #$20\n"
            "  RTS\n"
            ".wide\n"
            "  REP #$20\n"
            "  RTS\n",
            extra_args=["--lint-m-width=16"],
        )
        assert lint["success"] is True, lint
        assert lint["errors"] == [], lint
        assert any(
            "PHB/PLB imbalance" in w["message"] for w in lint["warnings"]
        ), lint


def test_counted_loop_respects_width_explicitness_and_shared_pull_check(
    z3asm_path: pathlib.Path,
) -> None:
    # Loop push at default non-explicit M pulled in an explicit M=16 loop:
    # both first-iteration and fast-forwarded iterations must stay clean.
    lint_default_push_loop = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "DefaultPushLoopExplicitPopLoop:\n"
        "  SEP #$10\n"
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
    assert lint_default_push_loop["success"] is True, lint_default_push_loop
    assert lint_default_push_loop["errors"] == [], lint_default_push_loop
    assert not any(
        "Stack" in w["message"] for w in lint_default_push_loop["warnings"]
    ), lint_default_push_loop

    # Loop pull at unknown/non-explicit M after an explicit M=16 push loop.
    lint_unknown_pop_loop = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "ExplicitPushLoopUnknownPopLoop:\n"
        "  SEP #$10\n"
        "  REP #$20\n"
        "  LDX.b #$03\n"
        ".save\n"
        "  LDA.b $00, X\n"
        "  PHA\n"
        "  DEX\n"
        "  BPL .save\n"
        "  JSR DisagreeM\n"
        "  LDX.b #$03\n"
        ".rest\n"
        "  PLA\n"
        "  STA.b $00, X\n"
        "  DEX\n"
        "  BPL .rest\n"
        "  RTL\n"
        "DisagreeM:\n"
        "  BEQ .wide\n"
        "  SEP #$20\n"
        "  RTS\n"
        ".wide\n"
        "  REP #$20\n"
        "  RTS\n",
    )
    assert lint_unknown_pop_loop["success"] is True, lint_unknown_pop_loop
    assert lint_unknown_pop_loop["errors"] == [], lint_unknown_pop_loop
    assert not any(
        "Stack" in w["message"] for w in lint_unknown_pop_loop["warnings"]
    ), lint_unknown_pop_loop

    # Shared pull helper (row 439 finding 3): counted loop PLA popping
    # pre-loop PHK/PHB entries at matching 8-bit width consumes both pushes.
    lint_loop_bank = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "LoopConsumesBankPushes:\n"
        "  SEP #$30\n"
        "  PHB\n"
        "  PHK\n"
        "  PHB\n"
        "  LDX.b #$02\n"
        ".pop_loop\n"
        "  PLA\n"
        "  DEX\n"
        "  BPL .pop_loop\n"
        "  RTL\n",
    )
    assert lint_loop_bank["success"] is True, lint_loop_bank
    assert lint_loop_bank["errors"] == [], lint_loop_bank
    assert not any(
        "PHB/PLB" in w["message"] or "Stack" in w["message"]
        for w in lint_loop_bank["warnings"]
    ), lint_loop_bank


def test_control_both_explicit_stack_width_mismatch_still_flags(
    z3asm_path: pathlib.Path,
) -> None:
    # Both-ways controls: when both push and pull widths are explicit, every
    # mismatch shape still emits stack-width-mismatch on both base and patched.
    cases = [
        (
            "SEP #$20 : PHA : JSR ReturnsM16 : PLA",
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
            None,
            "Stack width mismatch at PLA",
        ),
        (
            "REP #$10 : PHX : SEP #$10 : PLX",
            "lorom\n"
            "org $008000\n"
            "ExplicitPhxPlx:\n"
            "  REP #$10\n"
            "  PHX\n"
            "  SEP #$10\n"
            "  PLX\n"
            "  RTL\n",
            None,
            "Stack width mismatch at PLX",
        ),
        (
            "@hook expected_m=8 PHA then REP #$20 PLA",
            "lorom\n"
            "org $008000 : JSL HookEntry ; @hook name=HookEntry expected_m=8\n"
            "org $009000\n"
            "HookEntry:\n"
            "  PHA\n"
            "  REP #$20\n"
            "  PLA\n"
            "  SEP #$20\n"
            "  RTL\n",
            None,
            "Stack width mismatch at PLA",
        ),
        (
            "--lint-m-width=8 PHA then REP #$20 PLA",
            "lorom\n"
            "org $008000\n"
            "CliExplicitEntry:\n"
            "  PHA\n"
            "  REP #$20\n"
            "  PLA\n"
            "  SEP #$20\n"
            "  RTL\n",
            ["--lint-m-width=8"],
            "Stack width mismatch at PLA",
        ),
        (
            "REP #$20 PHB/PHK pulled by 16-bit PLA",
            "lorom\n"
            "org $008000\n"
            "FixedBankPushMismatch:\n"
            "  REP #$20\n"
            "  PHB\n"
            "  PLA\n"
            "  SEP #$20\n"
            "  RTL\n",
            None,
            "Stack width mismatch at PLA",
        ),
        (
            "SEP #$20 PEI pulled by 8-bit PLA",
            "lorom\n"
            "org $008000\n"
            "FixedPeiPushMismatch:\n"
            "  SEP #$20\n"
            "  PEI ($0A)\n"
            "  PLA\n"
            "  RTL\n",
            None,
            "Stack width mismatch at PLA",
        ),
        (
            "Counted loop explicit SEP #$30 push vs explicit REP #$20 pull",
            "lorom\n"
            "org $008000\n"
            "ExplicitLoopMismatch:\n"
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
            None,
            "Stack width mismatch at PLA",
        ),
    ]
    for label, src, extra_args, needle in cases:
        lint = _lint(z3asm_path, src, extra_args=extra_args)
        assert lint["success"] is False, (label, lint)
        assert any(
            e.get("rule_id") == "stack-width-mismatch" and needle in e["message"]
            for e in lint["errors"]
        ), (label, lint)


def test_control_hud_rupee_m16_immediate_mismatch_still_flags(
    z3asm_path: pathlib.Path,
) -> None:
    # Both-ways control (Oracle Menu/menu_hud_cache.asm:293-300):
    # real 8-bit immediate reached with explicit M=16 keeps immediate-width-mismatch.
    lint = _lint(
        z3asm_path,
        "lorom\n"
        "org $008000\n"
        "HudRupeeM16Bug:\n"
        "  SEP #$20\n"
        "  LDA.l $7EC9D0\n"
        "  CMP.b #$5A\n"
        "  BNE .draw_rupees\n"
        "  REP #$20\n"
        "  LDA.l $7EF362\n"
        "  CMP.l $7EC9D2\n"
        "  BEQ .rupees_done\n"
        ".draw_rupees\n"
        "  LDA.b #$01\n"
        "  STA.l $7EC9D7\n"
        "  REP #$30\n"
        ".rupees_done\n"
        "  SEP #$30\n"
        "  RTL\n",
    )
    assert lint["success"] is False, lint
    assert any(
        e.get("rule_id") == "immediate-width-mismatch"
        and "Immediate width mismatch" in e["message"]
        and "8-bit while M is 16-bit" in e["message"]
        for e in lint["errors"]
    ), lint
