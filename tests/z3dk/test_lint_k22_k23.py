"""K22 poof-guard-missing and K23 cross-file-pushpc-pullpc."""
from __future__ import annotations

import json
import pathlib
import subprocess
import tempfile

import pytest

from test_emit_outputs import find_z3asm

POOF_HEADER = (
    "lorom\n"
    "SprState = $0DD0\n"
    "org $068000\n"
    "Sprite_CheckActive:\n"
    "  RTL\n"
    "org $018000\n"
)


@pytest.fixture(scope="module")
def z3asm_path() -> pathlib.Path:
    exe = find_z3asm()
    if not exe:
        pytest.skip("z3asm not found (build z3dk or set Z3ASM)")
    return exe


def rule_lines(z3asm: pathlib.Path, files: dict[str, str], rule: str,
               toml: str = "") -> list[tuple[str, int]]:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        if toml:
            (root / "z3dk.toml").write_text(toml)
        for name, text in files.items():
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        lint = root / "lint.json"
        cmd = [str(z3asm)]
        if toml:
            cmd.append(f"--config={root / 'z3dk.toml'}")
        cmd += [f"--emit={lint}", str(root / "main.asm"), str(root / "out.sfc")]
        proc = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
        assert proc.returncode == 0, proc.stdout + proc.stderr
        data = json.loads(lint.read_text())
    hits = []
    prefix = f"[{rule}]"
    for warning in data["warnings"]:
        if warning["message"].startswith(prefix):
            hits.append((pathlib.Path(warning["file"]).name, warning["line"]))
    return hits


def test_poof_guard_missing_when_draw_precedes_check(z3asm_path):
    files = {
        "main.asm": POOF_HEADER + (
            "Sprite_Bug_Long:\n"
            "  JSR Sprite_Bug_Draw\n"
            "  JSL Sprite_CheckActive\n"
            "  RTL\n"
            "Sprite_Bug_Draw:\n"
            "  RTS\n"
        ),
    }
    assert rule_lines(z3asm_path, files, "poof-guard-missing") == [("main.asm", 8)]


def test_poof_guard_present_is_silent(z3asm_path):
    files = {
        "main.asm": POOF_HEADER + (
            "Sprite_Ok_Long:\n"
            "  LDA.w SprState, X : CMP.b #$06 : BEQ .dying\n"
            "  JSR Sprite_Ok_Draw\n"
            ".dying\n"
            "  JSL Sprite_CheckActive\n"
            "  RTL\n"
            "Sprite_Ok_Draw:\n"
            "  RTS\n"
        ),
    }
    assert rule_lines(z3asm_path, files, "poof-guard-missing") == []


def test_poof_guard_draw_after_check_active_is_silent(z3asm_path):
    files = {
        "main.asm": POOF_HEADER + (
            "Sprite_Late_Long:\n"
            "  JSL Sprite_CheckActive : BCC .off\n"
            "  JSR Sprite_Late_Draw\n"
            ".off\n"
            "  RTL\n"
            "Sprite_Late_Draw:\n"
            "  RTS\n"
        ),
    }
    assert rule_lines(z3asm_path, files, "poof-guard-missing") == []


def test_poof_guard_death_animation_off_and_suppress(z3asm_path):
    files = {
        "main.asm": POOF_HEADER + (
            "!DeathAnimation = 01\n"
            "Sprite_Quiet_Long:\n"
            "  JSR Sprite_Quiet_Draw\n"
            "  JSL Sprite_CheckActive\n"
            "  RTL\n"
            "Sprite_Quiet_Draw:\n"
            "  RTS\n"
            "Sprite_Allowed_Long:\n"
            "  JSR Sprite_Allowed_Draw ; lint: allow poof-guard-missing\n"
            "  JSL Sprite_CheckActive\n"
            "  RTL\n"
            "Sprite_Allowed_Draw:\n"
            "  RTS\n"
        ),
    }
    assert rule_lines(z3asm_path, files, "poof-guard-missing") == []
    files["main.asm"] = POOF_HEADER + (
        "Sprite_Bug_Long:\n"
        "  JSR Sprite_Bug_Draw\n"
        "  JSL Sprite_CheckActive\n"
        "  RTL\n"
        "Sprite_Bug_Draw:\n"
        "  RTS\n"
    )
    assert rule_lines(
        z3asm_path, files, "poof-guard-missing",
        "warn_poof_guard_missing = false\n") == []


def test_cross_file_pushpc_pullpc(z3asm_path):
    files = {
        "main.asm": "lorom\norg $008000\ndb $00\npushpc\nincsrc \"child.asm\"\n",
        "child.asm": "pullpc\norg $018000\ndb $01\n",
    }
    hits = rule_lines(z3asm_path, files, "cross-file-pushpc-pullpc")
    assert ("main.asm", 4) in hits
    assert ("child.asm", 1) in hits


def test_balanced_pushpc_and_macro_are_silent(z3asm_path):
    files = {
        "main.asm": (
            "lorom\n"
            "macro wrapped()\n"
            "  pushpc\n"
            "endmacro\n"
            "org $008000\n"
            "pushpc : org $018000 : db $11 : pullpc\n"
            "db $22\n"
            "pushbase\n"
            "pullbase\n"
        ),
    }
    assert rule_lines(z3asm_path, files, "cross-file-pushpc-pullpc") == []


def test_cross_file_pushpc_can_be_suppressed(z3asm_path):
    files = {
        "main.asm": (
            "lorom\norg $008000\ndb $00\n"
            "pushpc ; lint: allow cross-file-pushpc-pullpc\n"
            "incsrc \"child.asm\"\n"
        ),
        "child.asm": "pullpc ; lint: allow cross-file-pushpc-pullpc\ndb $01\n",
    }
    assert rule_lines(z3asm_path, files, "cross-file-pushpc-pullpc") == []
