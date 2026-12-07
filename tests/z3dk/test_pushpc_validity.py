"""Compatibility checks for saving an unset assembly program counter."""

import os
from pathlib import Path
import shutil
import subprocess

import pytest


ROOT = Path(__file__).resolve().parents[2]


@pytest.fixture
def z3asm():
    configured = os.environ.get("Z3ASM")
    if configured:
        executable = Path(configured)
        if not executable.is_file():
            pytest.fail(f"Z3ASM executable not found: {configured}")
        return executable.resolve()
    candidates = [
        ROOT / "build/bin/z3asm",
        ROOT / "build/src/z3asm/bin/z3asm",
    ]
    if shutil.which("z3asm"):
        candidates.append(Path(shutil.which("z3asm")))
    executable = next((path for path in candidates if path.is_file()), None)
    if executable is None:
        pytest.skip("z3asm executable not found")
    return executable


def assemble(z3asm, tmp_path, source):
    asm = tmp_path / "case.asm"
    rom = tmp_path / "case.sfc"
    asm.write_text(source)
    rom.write_bytes(bytes(0x100000))
    result = subprocess.run(
        [str(z3asm), "--no-summary", str(asm), str(rom)],
        cwd=tmp_path,
        capture_output=True,
        text=True,
        timeout=20,
    )
    return result, rom.read_bytes()


def test_push_before_first_org_restores_unset_counter(z3asm, tmp_path):
    result, rom = assemble(
        z3asm,
        tmp_path,
        "lorom\npushpc\norg $008000\ndb $12\npullpc\norg $008001\ndb $34\n",
    )
    assert result.returncode == 0, result.stdout + result.stderr
    assert rom[:2] == bytes([0x12, 0x34])


def test_nested_push_restores_outer_counter(z3asm, tmp_path):
    result, rom = assemble(
        z3asm,
        tmp_path,
        "lorom\norg $008000\npushpc\npushpc\norg $008010\ndb $12\n"
        "pullpc\norg $008011\ndb $34\npullpc\ndb $56\n",
    )
    assert result.returncode == 0, result.stdout + result.stderr
    assert rom[0] == 0x56
    assert rom[0x10:0x12] == bytes([0x12, 0x34])


def test_write_after_restoring_unset_counter_still_fails(z3asm, tmp_path):
    result, _ = assemble(
        z3asm,
        tmp_path,
        "lorom\npushpc\norg $008000\ndb $12\npullpc\ndb $34\n",
    )
    diagnostics = result.stdout + result.stderr
    assert result.returncode != 0
    assert "case.asm:6:" in diagnostics
    assert "Missing org or freespace command" in diagnostics
