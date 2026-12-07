#!/usr/bin/env python3
"""Regression tests for Z3DK-1: reject silent literal-address branch truncation in z3asm."""
from __future__ import annotations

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


def _assemble(z3asm: pathlib.Path, source: str, rom_size: int = 0x80000) -> tuple[subprocess.CompletedProcess[str], bytes]:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        asm_path = root / "test.asm"
        rom_path = root / "test.sfc"
        asm_path.write_text(source)
        rom_path.write_bytes(b"\x00" * rom_size)
        proc = subprocess.run(
            [str(z3asm), str(asm_path), str(rom_path)],
            capture_output=True,
            text=True,
            cwd=root,
        )
        return proc, rom_path.read_bytes()


def _lorom_pc(snes_addr: int) -> int:
    bank = (snes_addr >> 16) & 0x7F
    offset = snes_addr & 0xFFFF
    assert offset >= 0x8000
    return bank * 0x8000 + (offset - 0x8000)


@pytest.mark.parametrize(
    "mnemonic",
    ["BCC", "BCS", "BEQ", "BNE", "BPL", "BMI", "BVC", "BVS", "BRA", "BRL"],
)
@pytest.mark.parametrize(
    "operand",
    ["$06ED9F", "$123456", "$ED9F", "$0000", "$000000"],
)
def test_branch_rejects_literal_addresses(
    z3asm_path: pathlib.Path, mnemonic: str, operand: str
) -> None:
    src = f"lorom\norg $06ED90\n{mnemonic} {operand}\n"
    proc, rom = _assemble(z3asm_path, src)
    assert proc.returncode != 0, f"{mnemonic} {operand} unexpectedly succeeded"
    combined = proc.stdout + proc.stderr
    assert "Ebranch_literal_address" in combined, combined
    assert operand in combined, combined
    pc = _lorom_pc(0x06ED90)
    assert rom[pc : pc + 4] == b"\x00\x00\x00\x00"


def test_branch_rejects_define_expanded_literal_address(z3asm_path: pathlib.Path) -> None:
    src = (
        "lorom\n"
        "!VanillaTarget = $06ED9F\n"
        "org $06ED90\n"
        "BNE !VanillaTarget\n"
    )
    proc, _ = _assemble(z3asm_path, src)
    assert proc.returncode != 0
    assert "Ebranch_literal_address" in (proc.stdout + proc.stderr)


def test_valid_label_local_and_explicit_modifier_branches(z3asm_path: pathlib.Path) -> None:
    src = (
        "lorom\n"
        "TargetEq = $06ED9F\n"
        "org $06ED90\n"
        "Routine:\n"
        "BNE TargetEq       ; +13 ($0D) -> D0 0D\n"
        "BNE.a $06ED9F      ; +11 ($0B) -> D0 0B\n"
        "BNE.r $04          ; raw +4    -> D0 04\n"
        "BRA $00            ; raw 0     -> 80 00\n"
        "BRL.a $06ED9F      ; +4 ($0004)-> 82 04 00\n"
        "BRL.r $ED9F        ; raw $ED9F -> 82 9F ED\n"
        "BNE +              ; +0        -> D0 00\n"
        "+\n"
        "-\n"
        "BEQ -              ; -2 ($FE)  -> F0 FE\n"
        "PER $0000          ; 62 00 00 (Asar compat)\n"
        "BNE .local         ; +1        -> D0 01\n"
        "NOP                ; EA\n"
        ".local\n"
        "RTL                ; 6B\n"
    )
    proc, rom = _assemble(z3asm_path, src)
    assert proc.returncode == 0, proc.stdout + proc.stderr
    pc = _lorom_pc(0x06ED90)
    expected = bytes.fromhex(
        "D0 0D"
        "D0 0B"
        "D0 04"
        "80 00"
        "82 04 00"
        "82 9F ED"
        "D0 00"
        "F0 FE"
        "62 00 00"
        "D0 01"
        "EA"
        "6B"
    )
    assert rom[pc : pc + len(expected)] == expected


def test_out_of_range_and_cross_bank_label_branches_fail(z3asm_path: pathlib.Path) -> None:
    cross_bank = (
        "lorom\n"
        "OtherBank = $078000\n"
        "org $068000\n"
        "BNE OtherBank\n"
    )
    proc, _ = _assemble(z3asm_path, cross_bank)
    assert proc.returncode != 0
    assert "Erelative_branch_out_of_bounds" in (proc.stdout + proc.stderr)

    far_same_bank = (
        "lorom\n"
        "org $068000\n"
        "BNE FarTarget\n"
        "fill $90\n"
        "FarTarget:\n"
        "RTL\n"
    )
    proc, _ = _assemble(z3asm_path, far_same_bank)
    assert proc.returncode != 0
    assert "Erelative_branch_out_of_bounds" in (proc.stdout + proc.stderr)
