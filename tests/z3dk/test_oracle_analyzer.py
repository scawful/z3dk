#!/usr/bin/env python3
"""Tests for STAB-3: oracle_analyzer.py false-positive fixes, --sourcemap, and --baseline ratchet."""
from __future__ import annotations

import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

import pytest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
SCRIPTS_DIR = REPO_ROOT / "scripts"
sys.path.insert(0, str(SCRIPTS_DIR))

from oracle_analyzer import (  # noqa: E402
    build_baseline_payload,
    check_hook_abi,
    check_jsl_targets,
    check_phb_plb_pairing,
    compare_against_baseline,
    load_sourcemap_code_ranges,
)
from static_analyzer import RegisterState, StateTracker, snes_to_pc  # noqa: E402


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


def _make_rom(chunks: dict[int, bytes], size: int = 0x200000) -> bytes:
    rom = bytearray(size)
    for pc, data in chunks.items():
        rom[pc : pc + len(data)] = data
    return bytes(rom)


def test_nmi_phk_plb_and_rti_produce_zero_abi_and_phb_issues() -> None:
    """NMI prologue PHB : PHK : PLB ... PLB : RTI must produce 0 ABI & PHB/PLB issues."""
    # $0080C9: PHB (8B), PHK (4B), PLB (AB), NOP (EA), PLB (AB), RTI (40)
    nmi_addr = 0x0080C9
    nmi_pc = snes_to_pc(nmi_addr, "lorom")
    rom = _make_rom({nmi_pc: bytes.fromhex("8B 4B AB EA AB 40")}, size=0x10000)

    tracker = StateTracker(rom, "lorom")
    tracker.analyze_from(nmi_addr, RegisterState(m_flag=True, x_flag=True))

    labels = {nmi_addr: "NMI_Handler"}
    hooks = [(nmi_addr, "NMI_Handler", True, True, "NMI entry")]

    abi_issues = check_hook_abi(tracker, labels, hooks, {}, hook_meta={})
    assert abi_issues == [], abi_issues

    phb_issues = check_phb_plb_pairing(rom, tracker, labels)
    assert phb_issues == [], phb_issues


def test_real_phb_imbalance_still_detected() -> None:
    """A genuine unmatched PHB without PLB must still be flagged by both checks."""
    addr = 0x008100
    pc = snes_to_pc(addr, "lorom")
    # PHB (8B), NOP (EA), RTL (6B)
    rom = _make_rom({pc: bytes.fromhex("8B EA 6B")}, size=0x10000)

    tracker = StateTracker(rom, "lorom")
    tracker.analyze_from(addr, RegisterState(m_flag=True, x_flag=True))

    labels = {addr: "LeakyHook"}
    hooks = [(addr, "LeakyHook", True, True, "test")]

    abi_issues = check_hook_abi(tracker, labels, hooks, {}, hook_meta={})
    assert any("PHB/PLB imbalance" in i["message"] and "LeakyHook" in i["message"] for i in abi_issues), abi_issues

    phb_issues = check_phb_plb_pairing(rom, tracker, labels)
    assert len(phb_issues) == 1
    assert "PHB/PLB imbalance" in phb_issues[0]["message"]


def test_phk_per_synthetic_rtl_trampoline_not_flagged_as_phb_imbalance() -> None:
    """PHK : PER ... (synthetic RTL trampoline) must not produce PHB/PLB imbalance noise."""
    # $008120: PHK (4B), PER +3 (62 03 00), JMP $8128 (4C 28 81), RTL (6B)
    # $008128: NOP (EA), RTL (6B)
    entry_addr = 0x008120
    target_addr = 0x008128
    rom = _make_rom(
        {
            snes_to_pc(entry_addr, "lorom"): bytes.fromhex("4B 62 03 00 4C 28 81 6B"),
            snes_to_pc(target_addr, "lorom"): bytes.fromhex("EA 6B"),
        },
        size=0x10000,
    )
    tracker = StateTracker(rom, "lorom")
    tracker.analyze_from(entry_addr, RegisterState(m_flag=True, x_flag=True))

    labels = {entry_addr: "SyntheticRtlTrampoline", target_addr: "LongTarget"}
    hooks = [(entry_addr, "SyntheticRtlTrampoline", True, True, "trampoline")]

    abi_issues = check_hook_abi(tracker, labels, hooks, {}, hook_meta={})
    assert not any("PHB/PLB imbalance" in i["message"] for i in abi_issues), abi_issues

    phb_issues = check_phb_plb_pairing(rom, tracker, labels)
    assert phb_issues == [], phb_issues


def test_phb_phk_plb_missing_restore_plb_still_flagged() -> None:
    """PHB : PHK : PLB : RTL (forgot final PLB) must still report PHB/PLB imbalance."""
    addr = 0x008140
    rom = _make_rom({snes_to_pc(addr, "lorom"): bytes.fromhex("8B 4B AB 6B")}, size=0x10000)
    tracker = StateTracker(rom, "lorom")
    tracker.analyze_from(addr, RegisterState(m_flag=True, x_flag=True))

    labels = {addr: "ForgotRestorePlb"}
    phb_issues = check_phb_plb_pairing(rom, tracker, labels)
    assert len(phb_issues) == 1, phb_issues
    assert "PHB=2, PLB=1" in phb_issues[0]["message"]


def test_callee_does_not_inherit_caller_phb_prologue_and_pha_plb_passes() -> None:
    """Caller's unclosed PHB:PHK:PLB before JSL must not taint callee, and PHB:LDA#:PHA:PLB...PLB passes."""
    # Caller at $008160: PHB (8B), PHK (4B), PLB (AB), JSL $008180 (22 80 81 00), PLB (AB), RTL (6B)
    # Callee at $008180: PHB (8B), LDA #$7E (A9 7E), PHA (48), PLB (AB), PLB (AB), RTL (6B)
    caller_addr = 0x008160
    callee_addr = 0x008180
    rom = _make_rom(
        {
            snes_to_pc(caller_addr, "lorom"): bytes.fromhex("8B 4B AB 22 80 81 00 AB 6B"),
            snes_to_pc(callee_addr, "lorom"): bytes.fromhex("8B A9 7E 48 AB AB 6B"),
        },
        size=0x10000,
    )
    tracker = StateTracker(rom, "lorom")
    tracker.analyze_from(caller_addr, RegisterState(m_flag=True, x_flag=True))

    labels = {caller_addr: "CallerWithPrologue", callee_addr: "CalleeWithPhaPlb"}
    phb_issues = check_phb_plb_pairing(rom, tracker, labels)
    assert phb_issues == [], phb_issues


def test_non_returning_exemptions_and_name_fallback_without_hooks_json() -> None:
    """Reset/JumpTableLocal/APU_SyncWait are exempt; real unverified hooks preserve fallback name."""
    # Infinite loop (BRA -2 = 80 FE) at each address so no return states are recorded.
    loop = bytes.fromhex("80 FE")
    rom = _make_rom(
        {
            snes_to_pc(0x008000, "lorom"): loop,
            snes_to_pc(0x008781, "lorom"): loop,
            snes_to_pc(0x008891, "lorom"): loop,
            snes_to_pc(0x008200, "lorom"): loop,
        },
        size=0x10000,
    )
    tracker = StateTracker(rom, "lorom")
    hooks = [
        (0x008000, "Reset", True, True, "boot"),
        (0x008781, "JumpTableLocal", None, True, "dispatch"),
        (0x008891, "APU_SyncWait", True, True, "handshake"),
        (0x008200, "CustomHookNoReturn", True, True, "custom"),
    ]
    for addr, _name, m, x, _note in hooks:
        tracker.analyze_from(addr, RegisterState(m_flag=m if m is not None else True, x_flag=x if x is not None else True))

    labels = {
        0x008000: "Reset",
        0x008781: "JumpTableLocal",
        0x008891: "APU_SyncWait",
        0x008200: "CustomHookNoReturn",
    }
    abi_issues = check_hook_abi(tracker, labels, hooks, {}, hook_meta={})
    assert len(abi_issues) == 1, abi_issues
    assert "CustomHookNoReturn" in abi_issues[0]["message"]


def test_jsl_targets_sourcemap_and_bit15_filtering() -> None:
    """Raw 0x22 in data_ranges and bit-15==0 targets produce 0 warnings; broken JSL in code_ranges warns."""
    # $008000 (code): valid JSL $308000 (known), broken JSL $309000 (missing symbol), RTL
    # $008009 (code): LDA $22 (A5 22) : SEC (38) : SBC $3F (E5 3F) : RTL (6B)
    #   (if scanned naively from byte 0x22, looks like JSL $3FE538!)
    # $008020 (data): raw bytes 22 00 A0 30 (looks like JSL $30A000) and 22 34 12 30 (bit-15 == 0)
    code_1 = bytes.fromhex("22 00 80 30 22 00 90 30 6B")
    code_2 = bytes.fromhex("A5 22 38 E5 3F 6B")
    data_blob = bytes.fromhex("22 00 A0 30 22 34 12 30")

    rom = _make_rom(
        {
            snes_to_pc(0x008000, "lorom"): code_1,
            snes_to_pc(0x008009, "lorom"): code_2,
            snes_to_pc(0x008020, "lorom"): data_blob,
            snes_to_pc(0x308000, "lorom"): b"\x6B",
        },
        size=0x200000,
    )
    labels = {
        0x008000: "Caller",
        0x308000: "KnownTarget",
    }
    tracker = StateTracker(rom, "lorom")
    tracker.analyze_from(0x008009, RegisterState(m_flag=True, x_flag=True))

    code_ranges = [
        (snes_to_pc(0x008000, "lorom"), snes_to_pc(0x008000, "lorom") + len(code_1)),
        (snes_to_pc(0x008009, "lorom"), snes_to_pc(0x008009, "lorom") + len(code_2)),
    ]
    issues = check_jsl_targets(rom, labels, code_ranges=code_ranges, tracker=tracker)
    assert len(issues) == 1, issues
    assert issues[0]["context"]["target"] == "$309000"

    # Without code_ranges, bit-15==0 ($301234) and decoded operand (A5 22 -> $3FE538) are still filtered.
    issues_no_map = check_jsl_targets(rom, labels, code_ranges=None, tracker=tracker)
    targets_no_map = {i["context"]["target"] for i in issues_no_map}
    assert "$301234" not in targets_no_map
    assert "$3FE538" not in targets_no_map
    assert "$309000" in targets_no_map


def test_cli_sourcemap_and_baseline_ratchet_end_to_end() -> None:
    """End-to-end CLI test with z3asm sourcemap.json, --write-baseline, and --baseline ratchet."""
    z3asm = find_z3asm()
    if not z3asm:
        pytest.skip("z3asm not found (build z3dk or set Z3ASM)")

    analyzer = SCRIPTS_DIR / "oracle_analyzer.py"

    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        asm_path = root / "test.asm"
        rom_path = root / "test.sfc"
        sym_path = root / "test.sym"
        smap_path = root / "sourcemap.json"
        hooks_path = root / "hooks.json"
        baseline_path = root / "baseline.json"
        bin_path = root / "gfx.bin"

        # Binary blob with fake JSL $30A000 in data_ranges
        bin_path.write_bytes(bytes.fromhex("22 00 A0 30 22 00 B0 30"))

        hooks_path.write_text(
            json.dumps(
                {
                    "version": 1,
                    "hooks": [
                        {
                            "address": "0x0080C9",
                            "name": "NMI_Handler",
                            "kind": "jsl",
                            "expected_m": 8,
                            "expected_x": 8,
                        }
                    ],
                }
            )
        )

        asm_path.write_text(
            "lorom\n"
            "org $0080C9\n"
            "NMI_Handler:\n"
            "  PHB : PHK : PLB\n"
            "  JSL KnownRoutine\n"
            "  PLB : RTI\n"
            "GfxData:\n"
            "  incbin \"gfx.bin\"\n"
            "org $308000\n"
            "KnownRoutine:\n"
            "  RTL\n"
        )
        rom_path.write_bytes(b"\x00" * 0x200000)

        subprocess.check_call(
            [
                str(z3asm),
                str(asm_path),
                str(rom_path),
                "--symbols=wla",
                f"--symbols-path={sym_path}",
                "--emit=sourcemap.json",
            ],
            cwd=root,
        )
        assert load_sourcemap_code_ranges(smap_path)

        # Clean ROM + sourcemap: 0 JSL target warnings even though gfx.bin has raw 0x22 bytes
        proc = subprocess.run(
            [
                sys.executable,
                str(analyzer),
                str(rom_path),
                "--sym",
                str(sym_path),
                "--hooks",
                str(hooks_path),
                "--sourcemap",
                str(smap_path),
                "--check-jsl-targets",
                "--check-abi",
                "--json",
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        data = json.loads(proc.stdout)
        assert data["summary"]["jsl_target_issues"] == 0, data
        assert data["summary"]["hook_abi_issues"] == 0, data

        # Write baseline on a ROM with 1 existing PHB/PLB error, verify ratchet passes (exit 0)
        hooks_err_path = root / "hooks_err.json"
        hooks_err_path.write_text(
            json.dumps(
                {
                    "version": 1,
                    "hooks": [
                        {"address": "0x0080C9", "name": "NMI_Handler", "kind": "jsl", "expected_m": 8, "expected_x": 8},
                        {"address": "0x028364", "name": "BedCutscene_ColorFix", "kind": "jsl", "expected_m": 8, "expected_x": 8},
                    ],
                }
            )
        )
        asm_err1 = root / "err1.asm"
        rom_err1 = root / "err1.sfc"
        sym_err1 = root / "err1.sym"
        asm_err1.write_text(
            "lorom\n"
            "org $0080C9\n"
            "NMI_Handler:\n"
            "  PHB\n"
            "  RTL\n"
            "org $028364\n"
            "BedCutscene_ColorFix:\n"
            "  RTL\n"
        )
        rom_err1.write_bytes(b"\x00" * 0x200000)
        subprocess.check_call(
            [
                str(z3asm),
                str(asm_err1),
                str(rom_err1),
                "--symbols=wla",
                f"--symbols-path={sym_err1}",
            ],
            cwd=root,
        )

        # Write baseline (exits 0)
        subprocess.check_call(
            [
                sys.executable,
                str(analyzer),
                str(rom_err1),
                "--sym",
                str(sym_err1),
                "--hooks",
                str(hooks_err_path),
                "--check-phb-plb",
                "--write-baseline",
                str(baseline_path),
            ],
            cwd=root,
        )
        base_json = json.loads(baseline_path.read_text())
        assert base_json["counts"]["errors"] == 1

        # Re-run against baseline with unchanged error -> exit 0 (new_errors == 0)
        same_proc = subprocess.run(
            [
                sys.executable,
                str(analyzer),
                str(rom_err1),
                "--sym",
                str(sym_err1),
                "--hooks",
                str(hooks_err_path),
                "--check-phb-plb",
                "--baseline",
                str(baseline_path),
                "--json",
            ],
            capture_output=True,
            text=True,
        )
        assert same_proc.returncode == 0, same_proc.stdout + same_proc.stderr
        same_data = json.loads(same_proc.stdout)
        assert same_data["ratchet"]["baseline_errors"] == 1
        assert same_data["ratchet"]["current_errors"] == 1
        assert same_data["ratchet"]["new_errors"] == 0

        # Introduce a NEW error at a second hook -> ratchet must exit 1 (new_errors == 1)
        asm_err2 = root / "err2.asm"
        rom_err2 = root / "err2.sfc"
        sym_err2 = root / "err2.sym"
        asm_err2.write_text(
            "lorom\n"
            "org $0080C9\n"
            "NMI_Handler:\n"
            "  PHB\n"
            "  RTL\n"
            "org $028364\n"
            "BedCutscene_ColorFix:\n"
            "  PHB\n"
            "  RTL\n"
        )
        rom_err2.write_bytes(b"\x00" * 0x200000)
        subprocess.check_call(
            [
                str(z3asm),
                str(asm_err2),
                str(rom_err2),
                "--symbols=wla",
                f"--symbols-path={sym_err2}",
            ],
            cwd=root,
        )
        fail_proc = subprocess.run(
            [
                sys.executable,
                str(analyzer),
                str(rom_err2),
                "--sym",
                str(sym_err2),
                "--hooks",
                str(hooks_err_path),
                "--check-phb-plb",
                "--baseline",
                str(baseline_path),
                "--json",
            ],
            capture_output=True,
            text=True,
        )
        assert fail_proc.returncode == 1, fail_proc.stdout + fail_proc.stderr
        fail_data = json.loads(fail_proc.stdout)
        assert fail_data["ratchet"]["baseline_errors"] == 1
        assert fail_data["ratchet"]["current_errors"] == 2
        assert fail_data["ratchet"]["new_errors"] == 1


def test_baseline_ratchet_unit_resolved_and_new() -> None:
    d1 = {"severity": "error", "address": 0x008000, "message": "err A"}
    d2 = {"severity": "error", "address": 0x008010, "message": "err B"}
    baseline = build_baseline_payload([d1])
    cmp_same = compare_against_baseline([d1], baseline)
    assert cmp_same["new_errors"] == 0
    assert cmp_same["resolved_errors"] == 0

    cmp_new = compare_against_baseline([d1, d2], baseline)
    assert cmp_new["new_errors"] == 1
    assert cmp_new["resolved_errors"] == 0

    cmp_resolved = compare_against_baseline([], baseline)
    assert cmp_resolved["new_errors"] == 0
    assert cmp_resolved["resolved_errors"] == 1
