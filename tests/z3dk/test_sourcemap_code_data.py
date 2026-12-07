#!/usr/bin/env python3
"""Tests for Z3DK-2: code-vs-data region tracking in sourcemap.json and lint.cc."""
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


def test_sourcemap_distinguishes_code_db_and_incbin(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        asm_path = root / "main.asm"
        rom_path = root / "out.sfc"
        bin_path = root / "gfx.bin"
        sourcemap_path = root / "sourcemap.json"
        lint_path = root / "lint.json"

        # Binary blob filled with bytes that look like 65816 opcodes if mis-decoded:
        # 0x28 (PLP -> unknown M/X), 0xA9 0x00 (LDA #imm -> unknown width warning),
        # 0x80 0x80 (BRA -128 -> branch outside bank at $008000), 0x22 0x77 0x77 0x77 (JSL),
        # 0x68 (PLA -> stack underflow).
        bin_path.write_bytes(bytes.fromhex("28 A9 00 80 80 22 77 77 77 68 00 00 00 00 00 00"))

        asm_path.write_text(
            "lorom\n"
            "org $008000\n"
            "Entry:\n"
            "  LDA #$01\n"       # 2 bytes: $008000-$008002 (code)
            "  JSL Helper\n"     # 4 bytes: $008002-$008006 (code)
            "  RTL\n"            # 1 byte:  $008006-$008007 (code) -> 7 bytes total
            "TableData:\n"
            "  db $28, $A9, $00\n"  # 3 bytes: $008007-$00800A (data)
            "  dw $1234\n"          # 2 bytes: $00800A-$00800C (data)
            "  dl $06ED9F\n"        # 3 bytes: $00800C-$00800F (data)
            "  incbin \"gfx.bin\"\n"  # 16 bytes: $00800F-$00801F (data) -> 24 bytes data total
            "Helper:\n"
            "  NOP\n"            # 1 byte:  $00801F-$008020 (code)
            "  RTL\n"            # 1 byte:  $008020-$008021 (code) -> 2 bytes code
        )
        rom_path.write_bytes(b"\x00" * 0x80000)

        cmd = [
            str(z3asm_path),
            str(asm_path),
            str(rom_path),
            "--emit=sourcemap.json",
            "--emit=lint.json",
        ]
        subprocess.check_call(cmd, cwd=root)

        smap = json.loads(sourcemap_path.read_text())
        assert smap["version"] == 1
        assert smap["files"]
        assert smap["entries"]

        assert smap["spans"] == [
            {"start": "0x008000", "end": "0x008007", "pc_start": "0x000000", "size": 7, "kind": "code"},
            {"start": "0x008007", "end": "0x00801F", "pc_start": "0x000007", "size": 24, "kind": "data"},
            {"start": "0x00801F", "end": "0x008021", "pc_start": "0x00001F", "size": 2, "kind": "code"},
        ]
        assert smap["code_ranges"] == [
            {"start": "0x008000", "end": "0x008007", "pc_start": "0x000000", "size": 7},
            {"start": "0x00801F", "end": "0x008021", "pc_start": "0x00001F", "size": 2},
        ]
        assert smap["data_ranges"] == [
            {"start": "0x008007", "end": "0x00801F", "pc_start": "0x000007", "size": 24},
        ]

        # Data spans containing opcode-like bytes must not trigger false opcode-level lint warnings
        # (such as unknown M/X width, branch outside bank, or stack underflow).
        lint = json.loads(lint_path.read_text())
        assert lint["success"] is True
        assert lint["errors"] == []
        opcode_warnings = [
            w for w in lint["warnings"]
            if any(
                needle in w.get("message", "")
                for needle in (
                    "Immediate size depends",
                    "Branch target leaves current bank",
                    "Stack underflow",
                    "Stack imbalance",
                )
            )
        ]
        assert opcode_warnings == [], opcode_warnings


def test_sourcemap_overwrite_splits_data_span_cleanly(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        asm_path = root / "overwrite.asm"
        rom_path = root / "out.sfc"
        sourcemap_path = root / "sourcemap.json"

        asm_path.write_text(
            "lorom\n"
            "org $018000\n"
            "  fill $10\n"       # $018000-$018010 data
            "org $018004\n"
            "  LDA #$42\n"       # $018004-$018006 code
            "  RTL\n"            # $018006-$018007 code
        )
        rom_path.write_bytes(b"\x00" * 0x80000)

        subprocess.check_call(
            [str(z3asm_path), str(asm_path), str(rom_path), "--emit=sourcemap.json"],
            cwd=root,
        )

        smap = json.loads(sourcemap_path.read_text())
        assert smap["spans"] == [
            {"start": "0x018000", "end": "0x018004", "pc_start": "0x008000", "size": 4, "kind": "data"},
            {"start": "0x018004", "end": "0x018007", "pc_start": "0x008004", "size": 3, "kind": "code"},
            {"start": "0x018007", "end": "0x018010", "pc_start": "0x008007", "size": 9, "kind": "data"},
        ]
        assert smap["code_ranges"] == [
            {"start": "0x018004", "end": "0x018007", "pc_start": "0x008004", "size": 3},
        ]
        assert smap["data_ranges"] == [
            {"start": "0x018000", "end": "0x018004", "pc_start": "0x008000", "size": 4},
            {"start": "0x018007", "end": "0x018010", "pc_start": "0x008007", "size": 9},
        ]


def test_sourcemap_marks_freecode_rats_tag_and_spcblock_as_data(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        asm_path = root / "freecode_spc.asm"
        rom_path = root / "out.sfc"
        sourcemap_path = root / "sourcemap.json"

        asm_path.write_text(
            "lorom\n"
            "org $008000\n"
            "  autoclean JSL MyFreeCode\n"
            "  RTL\n"
            "org $028000\n"
            "  spcblock $0200 nspc\n"
            "    mov a, #$00\n"
            "    ret\n"
            "  endspcblock\n"
            "freecode\n"
            "MyFreeCode:\n"
            "  NOP\n"
            "  RTL\n"
        )
        rom_path.write_bytes(b"\x00" * 0x100000)

        subprocess.check_call(
            [str(z3asm_path), str(asm_path), str(rom_path), "--emit=sourcemap.json"],
            cwd=root,
        )

        smap = json.loads(sourcemap_path.read_text())
        code_ranges = smap["code_ranges"]
        data_ranges = smap["data_ranges"]

        # $008000-$008005 is 65816 code (JSL + RTL)
        assert any(r["start"] == "0x008000" and r["size"] == 5 for r in code_ranges), code_ranges

        # spcblock at $028000 must be data, not 65816 code
        assert not any(r["start"].startswith("0x0280") for r in code_ranges), code_ranges
        assert any(r["start"] == "0x028000" for r in data_ranges), data_ranges

        # freecode must have an 8-byte RATS tag data span immediately followed by 2-byte code span
        free_code = next((r for r in code_ranges if r["size"] == 2 and r["start"] != "0x008000"), None)
        assert free_code is not None, code_ranges
        free_start = int(free_code["start"], 16)
        expected_rats = f"0x{free_start - 8:06X}"
        assert any(r["start"] == expected_rats and r["size"] == 8 for r in data_ranges), data_ranges
