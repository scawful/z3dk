#!/usr/bin/env python3
"""Tests for Z3DK-6: --stdin / - assembly, --blank-rom / --rom-size, and symbols.json emission."""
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


def test_stdin_with_include_and_blank_rom(z3asm_path: pathlib.Path) -> None:
    """Pipe 65816 ASM via --stdin + -I <dir> incsrc onto a blank 512K ROM and check bytes."""
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        inc_dir = root / "includes"
        sprite_dir = inc_dir / "Sprites"
        sprite_dir.mkdir(parents=True)
        (sprite_dir / "helper.asm").write_text(
            "org $018004\n"
            "SpriteHelper:\n"
            "  LDA #$42\n"
            "  RTL\n"
        )

        rom_path = root / "out.sfc"
        # Pre-seed with non-zero bytes to prove --blank-rom resets cleanly to zeros.
        rom_path.write_bytes(b"\xFF" * 16)

        asm_src = (
            "lorom\n"
            "org $008000\n"
            "Entry:\n"
            "  JSL SpriteHelper\n"
            "  RTL\n"
            'incsrc "Sprites/helper.asm"\n'
        )

        proc = subprocess.run(
            [
                str(z3asm_path),
                "--stdin",
                "-I",
                str(inc_dir),
                "--blank-rom",
                "512K",
                str(rom_path),
            ],
            input=asm_src,
            text=True,
            capture_output=True,
            cwd=root,
        )
        assert proc.returncode == 0, proc.stderr

        rom_bytes = rom_path.read_bytes()
        assert len(rom_bytes) == 512 * 1024
        # At $008000 (LoROM PC 0x000000): JSL $018004 (22 04 80 01) + RTL (6B)
        assert rom_bytes[0x000000:0x000005] == bytes([0x22, 0x04, 0x80, 0x01, 0x6B])
        # Untouched region after Entry must be zero-filled (not 0xFF from old file)
        assert rom_bytes[0x000005:0x000010] == b"\x00" * 11
        # At $018004 (LoROM PC 0x008004): LDA #$42 (A9 42) + RTL (6B)
        assert rom_bytes[0x008004:0x008007] == bytes([0xA9, 0x42, 0x6B])


def test_dash_as_patch_path_and_rom_size(z3asm_path: pathlib.Path) -> None:
    """Use '-' as the patch path with --rom-size and verify assembled bytes."""
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        rom_path = root / "dash_out.sfc"
        asm_src = (
            "lorom\n"
            "org $008000\n"
            "Start:\n"
            "  NOP\n"
            "  LDA #$99\n"
            "  RTL\n"
        )

        proc = subprocess.run(
            [
                str(z3asm_path),
                "--rom-size=0x80000",
                "-",
                str(rom_path),
            ],
            input=asm_src,
            text=True,
            capture_output=True,
            cwd=root,
        )
        assert proc.returncode == 0, proc.stderr
        rom_bytes = rom_path.read_bytes()
        assert len(rom_bytes) == 0x80000
        assert rom_bytes[0:4] == bytes([0xEA, 0xA9, 0x99, 0x6B])


def test_symbols_json_lorom_schema_and_determinism(z3asm_path: pathlib.Path) -> None:
    """Verify symbols.json schema, LoROM PC offsets, WRAM null PC, by_name, and determinism."""
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        sym_via_emit = root / "symbols.json"
        sym_via_flag = root / "custom_syms.json"

        asm_order_a = (
            "lorom\n"
            "WramVar = $7E0010\n"
            "org $018004\n"
            "ZetaRoutine:\n"
            "  LDA WramVar\n"
            "  RTL\n"
            "org $008000\n"
            "AlphaEntry:\n"
            "  JSL ZetaRoutine\n"
            "  RTL\n"
            "UnusedLabel:\n"
            "  NOP\n"
        )
        # Same symbols defined in opposite order in source to verify deterministic sorting.
        asm_order_b = (
            "lorom\n"
            "org $008000\n"
            "AlphaEntry:\n"
            "  JSL ZetaRoutine\n"
            "  RTL\n"
            "UnusedLabel:\n"
            "  NOP\n"
            "org $018004\n"
            "ZetaRoutine:\n"
            "  LDA WramVar\n"
            "  RTL\n"
            "WramVar = $7E0010\n"
        )

        proc_a = subprocess.run(
            [
                str(z3asm_path),
                "--stdin",
                "--blank-rom=512K",
                "--emit=symbols.json",
            ],
            input=asm_order_a,
            text=True,
            capture_output=True,
            cwd=root,
        )
        assert proc_a.returncode == 0, proc_a.stderr
        raw_a = sym_via_emit.read_text()

        proc_b = subprocess.run(
            [
                str(z3asm_path),
                "--stdin",
                "--blank-rom",
                "512K",
                "--emit-symbols-json",
                str(sym_via_flag),
            ],
            input=asm_order_b,
            text=True,
            capture_output=True,
            cwd=root,
        )
        assert proc_b.returncode == 0, proc_b.stderr
        raw_b = sym_via_flag.read_text()

        # Byte-for-byte identical deterministic output regardless of declaration order.
        assert raw_a == raw_b

        data = json.loads(raw_a)
        assert data["version"] == 1
        assert data["mapper"] == "lorom"

        expected_symbols = [
            {
                "name": "AlphaEntry",
                "address": "0x008000",
                "snes": "$00:8000",
                "pc": "0x000000",
                "used": False,
            },
            {
                "name": "UnusedLabel",
                "address": "0x008005",
                "snes": "$00:8005",
                "pc": "0x000005",
                "used": False,
            },
            {
                "name": "ZetaRoutine",
                "address": "0x018004",
                "snes": "$01:8004",
                "pc": "0x008004",
                "used": True,
            },
            {
                "name": "WramVar",
                "address": "0x7E0010",
                "snes": "$7E:0010",
                "pc": None,
                "used": True,
            },
        ]
        assert data["symbols"] == expected_symbols

        # Verify by_name lookup is sorted lexicographically and matches symbol fields.
        assert list(data["by_name"].keys()) == sorted(data["by_name"].keys())
        for sym in expected_symbols:
            entry = data["by_name"][sym["name"]]
            assert entry == {
                "address": sym["address"],
                "snes": sym["snes"],
                "pc": sym["pc"],
                "used": sym["used"],
            }


def test_symbols_json_hirom_mapper(z3asm_path: pathlib.Path) -> None:
    """Verify symbols.json computes HiROM PC offsets accurately."""
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        sym_path = root / "hirom_syms.json"
        asm_src = (
            "hirom\n"
            "org $C08000\n"
            "HiEntry:\n"
            "  RTL\n"
        )

        proc = subprocess.run(
            [
                str(z3asm_path),
                "--stdin",
                "--blank-rom=1M",
                f"--emit=symbols-json:{sym_path}",
            ],
            input=asm_src,
            text=True,
            capture_output=True,
            cwd=root,
        )
        assert proc.returncode == 0, proc.stderr
        data = json.loads(sym_path.read_text())
        assert data["mapper"] == "hirom"
        assert data["by_name"]["HiEntry"] == {
            "address": "0xC08000",
            "snes": "$C0:8000",
            "pc": "0x008000",
            "used": False,
        }


def test_stdin_error_diagnostics_point_to_stdin(z3asm_path: pathlib.Path) -> None:
    """Bad ASM on stdin exits non-zero and attributes diagnostics to <stdin> (or --stdin-name)."""
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        diag_path = root / "diagnostics.json"
        bad_asm = (
            "lorom\n"
            "org $008000\n"
            "  INVALID_OPCODE_XYZ #$12\n"
        )

        proc = subprocess.run(
            [
                str(z3asm_path),
                "--stdin",
                "--blank-rom=512K",
                "--emit=diagnostics.json",
            ],
            input=bad_asm,
            text=True,
            capture_output=True,
            cwd=root,
        )
        assert proc.returncode != 0
        assert "<stdin>" in proc.stderr
        assert ":3:" in proc.stderr

        diag = json.loads(diag_path.read_text())
        assert diag["success"] is False
        assert len(diag["errors"]) >= 1
        assert "<stdin>" in diag["errors"][0].get("file", "")
        assert "<stdin>:3:" in diag["errors"][0].get("raw", "")
        # Asar's errordata.line is 0-based (line 3 in source => 2).
        assert diag["errors"][0].get("line") == 2

        # Custom --stdin-name should appear in diagnostics instead of <stdin>.
        proc_named = subprocess.run(
            [
                str(z3asm_path),
                "--stdin",
                "--stdin-name",
                "micro_test.asm",
                "--blank-rom=512K",
            ],
            input=bad_asm,
            text=True,
            capture_output=True,
            cwd=root,
        )
        assert proc_named.returncode != 0
        assert "micro_test.asm" in proc_named.stderr
        assert ":3:" in proc_named.stderr


def test_stdin_with_inject_snes_registers(z3asm_path: pathlib.Path) -> None:
    """--stdin works together with --inject-snes-registers."""
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        rom_path = root / "regs.sfc"
        asm_src = (
            "lorom\n"
            "org $008000\n"
            "  LDA #$80\n"
            "  STA !OAMADDL\n"
            "  RTL\n"
        )

        proc = subprocess.run(
            [
                str(z3asm_path),
                "--stdin",
                "--inject-snes-registers",
                "--blank-rom=512K",
                str(rom_path),
            ],
            input=asm_src,
            text=True,
            capture_output=True,
            cwd=root,
        )
        assert proc.returncode == 0, proc.stderr
        rom_bytes = rom_path.read_bytes()
        # LDA #$80 (A9 80), STA $2102 (8D 02 21), RTL (6B)
        assert rom_bytes[0:6] == bytes([0xA9, 0x80, 0x8D, 0x02, 0x21, 0x6B])


def test_invalid_cli_arguments_rejected(z3asm_path: pathlib.Path) -> None:
    """Invalid --blank-rom sizes and conflicting stdin positional args return non-zero."""
    for bad_size in ("0", "abc", "32M", "-512K"):
        proc = subprocess.run(
            [str(z3asm_path), "--stdin", f"--blank-rom={bad_size}"],
            input="lorom\n",
            text=True,
            capture_output=True,
        )
        assert proc.returncode != 0, f"expected failure for --blank-rom={bad_size}"

    proc_extra = subprocess.run(
        [str(z3asm_path), "--stdin", "a.asm", "b.sfc"],
        input="lorom\n",
        text=True,
        capture_output=True,
    )
    assert proc_extra.returncode != 0
