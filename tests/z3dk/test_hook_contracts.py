#!/usr/bin/env python3
"""Tests for Z3DK-4: automatic @hook protected_size contract enforcement in z3dk_core/lint.cc."""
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


def _run_lint(z3asm: pathlib.Path, source: str) -> tuple[dict, dict]:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        asm_path = root / "hook_test.asm"
        rom_path = root / "out.sfc"
        lint_path = root / "lint.json"
        hooks_path = root / "hooks.json"

        asm_path.write_text(source)
        rom_path.write_bytes(b"\x00" * 0x80000)

        subprocess.check_call(
            [
                str(z3asm),
                str(asm_path),
                str(rom_path),
                "--emit=lint.json",
                "--emit=hooks.json",
            ],
            cwd=root,
        )
        return json.loads(lint_path.read_text()), json.loads(hooks_path.read_text())


def test_hook_within_protected_size_passes(z3asm_path: pathlib.Path) -> None:
    lint, hooks = _run_lint(
        z3asm_path,
        "lorom\n"
        "org $008000 : JSL HookTarget ; @hook name=ExactHook protected_size=4\n"
        "org $009000\n"
        "HookTarget:\n"
        "  RTL\n",
    )
    assert lint["success"] is True, lint
    assert lint["errors"] == [], lint
    hook_entry = next((h for h in hooks["hooks"] if h.get("name") == "ExactHook"), None)
    assert hook_entry is not None, hooks
    assert hook_entry.get("protected_size") == 4


def test_hook_smaller_than_protected_size_passes(z3asm_path: pathlib.Path) -> None:
    lint, _ = _run_lint(
        z3asm_path,
        "lorom\n"
        "org $008000 ; @hook name=RoomyHook protected_size=6\n"
        "  JSL HookTarget\n"
        "org $009000\n"
        "HookTarget:\n"
        "  RTL\n",
    )
    assert lint["success"] is True, lint
    assert lint["errors"] == [], lint


def test_hook_exceeding_protected_size_fails_with_error(z3asm_path: pathlib.Path) -> None:
    lint, _ = _run_lint(
        z3asm_path,
        "lorom\n"
        "org $008000 ; @hook name=OverflowHook protected_size=4\n"
        "  JSL HookTarget\n"
        "  NOP\n"
        "org $009000\n"
        "HookTarget:\n"
        "  RTL\n",
    )
    assert lint["success"] is False, lint
    assert len(lint["errors"]) == 1, lint
    err = lint["errors"][0]
    assert "OverflowHook" in err["message"]
    assert "$008000" in err["message"]
    assert "wrote 5 bytes" in err["message"]
    assert "protected_size=4" in err["message"]
    assert "overflow by 1 byte(s)" in err["message"]
    assert err["line"] == 2


def test_hook_comment_above_org_enforces_protected_size(z3asm_path: pathlib.Path) -> None:
    lint, _ = _run_lint(
        z3asm_path,
        "lorom\n"
        "; @hook name=AboveHook protected_size=4\n"
        "org $008020\n"
        "  JSL HookTarget\n"
        "  NOP\n"
        "org $009000\n"
        "HookTarget:\n"
        "  RTL\n",
    )
    assert lint["success"] is False, lint
    assert any("AboveHook" in e["message"] and "protected_size=4" in e["message"] for e in lint["errors"]), lint


def test_adjacent_back_to_back_hooks_do_not_false_overflow(z3asm_path: pathlib.Path) -> None:
    lint, _ = _run_lint(
        z3asm_path,
        "lorom\n"
        "org $008000 : JSL TargetA ; @hook name=HookA protected_size=4\n"
        "org $008004 : JSL TargetB ; @hook name=HookB protected_size=4\n"
        "org $009000\n"
        "TargetA:\n"
        "  RTL\n"
        "TargetB:\n"
        "  RTL\n",
    )
    assert lint["success"] is True, lint
    assert lint["errors"] == [], lint
