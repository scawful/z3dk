"""Asar 1.91 compatibility regressions for Oracle of Secrets master constructs.

Covers the three z3asm gaps (four Oracle master source sites) tracked in QUEUE380:
1. Nested define expansion inside quoted strings (Core/sprite_macros.asm:4)
2. Legacy `warnpc` directive (Core/credits_text.asm:59 and :384)
3. Legacy `incbin "file":start-end` range syntax (Sprites/Bosses/king_dodongo_chamber.asm:490)
"""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess

import pytest


ROOT = Path(__file__).resolve().parents[2]


@pytest.fixture(scope="module")
def z3asm() -> Path:
    configured = os.environ.get("Z3ASM")
    if configured:
        executable = Path(configured)
        if not executable.is_file():
            pytest.fail(f"Z3ASM executable not found: {configured}")
        return executable.resolve()
    candidates = [
        ROOT / "build" / "bin" / "z3asm",
        ROOT / "build" / "src" / "z3asm" / "z3asm",
        ROOT / "build" / "src" / "z3asm" / "bin" / "z3asm",
    ]
    which = shutil.which("z3asm")
    if which:
        candidates.append(Path(which))
    executable = next((path for path in candidates if path.is_file()), None)
    if executable is None:
        pytest.skip("z3asm executable not found (build z3dk or set Z3ASM)")
    return executable


def _assemble(z3asm: Path, tmp_path: Path, source: str) -> tuple[subprocess.CompletedProcess[str], bytes]:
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


# --- Construct 1: Nested define expansion inside quoted strings ---


def test_nested_define_inside_quoted_string_in_macro_assert(z3asm: Path, tmp_path: Path) -> None:
    """Example: matches Core/sprite_macros.asm:4 with !SPRID = !Sprite_Ferryman."""
    source = (
        "lorom\n"
        "macro Set_Sprite_Properties(name)\n"
        "  assert !SPRID <= $F2, \"Sprite ID !SPRID exceeds vanilla table limit ($F2 max).\"\n"
        "  org $008000+!SPRID\n"
        "  db $AA\n"
        "endmacro\n"
        "!Sprite_Ferryman = $D6\n"
        "!SPRID = !Sprite_Ferryman\n"
        "%Set_Sprite_Properties(\"Ferryman\")\n"
        "!A = $10\n"
        "!B = !A\n"
        "!C = !B\n"
        "org $008100\n"
        "db \"ID=!C\"\n"
    )
    result, rom = _assemble(z3asm, tmp_path, source)
    assert result.returncode == 0, result.stdout + result.stderr
    assert rom[0xD6] == 0xAA
    assert rom[0x100:0x106] == b"ID=$10"


def test_nested_define_mismatched_quote_still_errors(z3asm: Path, tmp_path: Path) -> None:
    """Control: nested define expanding to an unbalanced quote still fails."""
    source = (
        "lorom\n"
        "!INNER = \"a\"\"b\"\n"
        "!OUTER = !INNER\n"
        "print \"!OUTER\"\n"
    )
    result, _ = _assemble(z3asm, tmp_path, source)
    diagnostics = result.stdout + result.stderr
    assert result.returncode != 0
    assert "Mismatched quotes" in diagnostics


def test_nested_define_macro_assert_failure_still_errors(z3asm: Path, tmp_path: Path) -> None:
    """Control: assert failure with nested define in message still errors with expanded value."""
    source = (
        "lorom\n"
        "macro Set_Sprite_Properties(name)\n"
        "  assert !SPRID <= $F2, \"Sprite ID !SPRID exceeds vanilla table limit ($F2 max).\"\n"
        "endmacro\n"
        "!Bad_Sprite = $F3\n"
        "!SPRID = !Bad_Sprite\n"
        "%Set_Sprite_Properties(\"Bad\")\n"
    )
    result, _ = _assemble(z3asm, tmp_path, source)
    diagnostics = result.stdout + result.stderr
    assert result.returncode != 0
    assert "Sprite ID $F3 exceeds vanilla table limit" in diagnostics


# --- Construct 2: Legacy warnpc directive ---


def test_warnpc_under_and_exact_limit_passes(z3asm: Path, tmp_path: Path) -> None:
    """Example: matches Core/credits_text.asm:59 (PC < limit) and :384 (PC == limit)."""
    source = (
        "lorom\n"
        "org $0EB178\n"
        "db $01, $02, $03\n"
        "warnpc $0EB178+$057D\n"
        "warnpc $0EB178 + $057D\n"
        "warnpc EndMarker\n"
        "EndMarker:\n"
        "org $0EB93D\n"
        "fill 644\n"
        "warnpc $0EB93D+(322*2)\n"
    )
    result, _ = _assemble(z3asm, tmp_path, source)
    assert result.returncode == 0, result.stdout + result.stderr


def test_warnpc_overflow_fails(z3asm: Path, tmp_path: Path) -> None:
    """Control: warnpc fails when current PC exceeds end position by 1 byte."""
    source = (
        "lorom\n"
        "org $0EB93D\n"
        "fill 645\n"
        "warnpc $0EB93D+(322*2)\n"
    )
    result, _ = _assemble(z3asm, tmp_path, source)
    diagnostics = result.stdout + result.stderr
    assert result.returncode != 0
    assert "warnpc failed" in diagnostics


def test_warnpc_in_freespace_fails(z3asm: Path, tmp_path: Path) -> None:
    """Control: warnpc inside freecode fails with warnpc_in_freespace."""
    source = (
        "lorom\n"
        "freecode\n"
        "nop\n"
        "warnpc $108000\n"
    )
    result, _ = _assemble(z3asm, tmp_path, source)
    diagnostics = result.stdout + result.stderr
    assert result.returncode != 0
    assert "warnpc used in freespace" in diagnostics


def test_warnpc_missing_param_fails(z3asm: Path, tmp_path: Path) -> None:
    """Control: bare warnpc without an address expression fails."""
    source = "lorom\norg $008000\nwarnpc\n"
    result, _ = _assemble(z3asm, tmp_path, source)
    diagnostics = result.stdout + result.stderr
    assert result.returncode != 0
    assert "Broken warnpc parameter" in diagnostics


# --- Construct 3: Legacy incbin :start-end range syntax ---


def test_incbin_legacy_dash_range_hex_and_parens(z3asm: Path, tmp_path: Path) -> None:
    """Example: matches Sprites/Bosses/king_dodongo_chamber.asm:490 (:2-0E) and Asar 1.91 docs."""
    (tmp_path / "lava_row7.pal").write_bytes(bytes(range(32)))
    source = (
        "lorom\n"
        "org $008000\n"
        "incbin \"lava_row7.pal\":2-0E\n"
        "dw $5F9F\n"
        "org $008020\n"
        "incbin \"lava_row7.pal\":($F-$E)-(2+3)\n"
        "org $008040\n"
        "incbin \"lava_row7.pal\":1C-0\n"
    )
    result, rom = _assemble(z3asm, tmp_path, source)
    assert result.returncode == 0, result.stdout + result.stderr
    assert rom[0x00:0x0E] == bytes(range(0x02, 0x0E)) + bytes([0x9F, 0x5F])
    assert rom[0x20:0x24] == bytes(range(0x01, 0x05))
    assert rom[0x40:0x44] == bytes(range(0x1C, 0x20))


def test_incbin_legacy_dash_inverted_range_fails(z3asm: Path, tmp_path: Path) -> None:
    """Control: inverted legacy dash range (start > end) fails."""
    (tmp_path / "lava_row7.pal").write_bytes(bytes(range(32)))
    source = "lorom\norg $008000\nincbin \"lava_row7.pal\":0E-2\n"
    result, _ = _assemble(z3asm, tmp_path, source)
    diagnostics = result.stdout + result.stderr
    assert result.returncode != 0
    assert "Broken incbin" in diagnostics


def test_incbin_legacy_dash_invalid_hex_fails(z3asm: Path, tmp_path: Path) -> None:
    """Control: non-hex end bound in legacy dash range fails."""
    (tmp_path / "lava_row7.pal").write_bytes(bytes(range(32)))
    source = "lorom\norg $008000\nincbin \"lava_row7.pal\":2-ZZ\n"
    result, _ = _assemble(z3asm, tmp_path, source)
    assert result.returncode != 0


def test_incbin_legacy_dash_non_range_expr_still_errors(z3asm: Path, tmp_path: Path) -> None:
    """Control: mirrors tests/asar/incbin_error.asm so invalid math is not misparsed as a range."""
    (tmp_path / "lava_row7.pal").write_bytes(bytes(range(32)))
    source = "lorom\norg $008000\nincbin \"lava_row7.pal\":(2+2)+(1+3)-($8000)\n"
    result, _ = _assemble(z3asm, tmp_path, source)
    diagnostics = result.stdout + result.stderr
    assert result.returncode != 0
    assert "Broken incbin" in diagnostics
