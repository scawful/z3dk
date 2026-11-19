#!/usr/bin/env python3
"""Tests for nested z3dk.toml config parsing, unknown-key warnings,
--lint-strict / --lint-error CLI flags, and --version embedded git SHA.
"""
from __future__ import annotations

import json
import pathlib
import re
import subprocess
import tempfile

import pytest

from test_emit_outputs import REPO_ROOT, find_z3asm


@pytest.fixture(scope="module")
def z3asm_path() -> pathlib.Path:
    exe = find_z3asm()
    if not exe:
        pytest.skip("z3asm not found (build z3dk or set Z3ASM)")
    return exe


CLEAN_ASM = (
    "lorom\n"
    "org $008000\n"
    "_Entry:\n"
    "  SEP #$30\n"
    "  LDA #$01\n"
    "  RTL\n"
)

K1_BUG_ASM = (
    "lorom\n"
    "SprXSpeed = $0D50\n"
    "org $008000\n"
    "_Entry:\n"
    "  SEP #$30\n"
    "  LDA SprXSpeed\n"
    "  RTL\n"
)


def test_version_embeds_git_sha(z3asm_path: pathlib.Path) -> None:
    proc = subprocess.run([str(z3asm_path), "--version"], capture_output=True, text=True)
    assert proc.returncode == 0, proc.stderr
    out = proc.stdout.strip()
    assert out.startswith("z3asm (Z3DK ") and out.endswith(")"), out
    sha = out[len("z3asm (Z3DK "):-1]
    assert re.fullmatch(r"[0-9a-f]{7,40}", sha), f"expected git short SHA, got {out!r}"
    git_proc = subprocess.run(
        ["git", "-C", str(REPO_ROOT), "rev-parse", "--short", "HEAD"],
        capture_output=True, text=True,
    )
    if git_proc.returncode == 0 and git_proc.stdout.strip():
        assert sha == git_proc.stdout.strip()


def test_nested_toml_lint_and_memory_sections(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        (root / "inc").mkdir()
        (root / "inc" / "defs.asm").write_text("SprXSpeed = $0D50\n")
        (root / "main.asm").write_text(
            "lorom\n"
            "incsrc \"defs.asm\"\n"
            "if !ENABLED == 1\n"
            "org $008000\n"
            "_Entry:\n"
            "  SEP #$30\n"
            "  LDA SprXSpeed\n"
            "  RTL\n"
            "endif\n"
        )
        toml_path = root / "z3dk.toml"
        toml_path.write_text(
            "[project]\n"
            "preset = \"alttp\"\n"
            "mapper = \"lorom\"\n"
            "\n"
            "[project.defines]\n"
            "ENABLED = \"1\"\n"
            "\n"
            "[project.include_paths]\n"
            "paths = [\"inc\"]\n"
            "\n"
            "[emit]\n"
            "lint = \"lint.json\"\n"
            "\n"
            "[lint]\n"
            "warn_unauthorized_hook = false\n"
            "warn_unused_symbols = false\n"
            "warn_unindexed_slot_table = true\n"
            "\n"
            "[memory]\n"
            "prohibited_memory_ranges = [\"$808000-$80800F: reserved slot\"]\n"
        )
        proc = subprocess.run(
            [str(z3asm_path), f"--config={toml_path}", str(root / "main.asm"),
             str(root / "out.sfc")],
            capture_output=True, text=True,
        )
        assert proc.returncode == 0, proc.stdout + proc.stderr
        assert "unknown config key" not in proc.stderr
        lint_data = json.loads((root / "lint.json").read_text())
        assert any("[unindexed-slot-table]" in w["message"] for w in lint_data["warnings"])
        assert any("reserved slot" in e["message"] for e in lint_data["errors"])
        assert lint_data["success"] is False


def test_nested_project_lint_disables_rules(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        (root / "main.asm").write_text(K1_BUG_ASM)
        toml_path = root / "z3dk.toml"
        toml_path.write_text(
            "[project]\n"
            "preset = \"alttp\"\n"
            "\n"
            "[project.lint]\n"
            "unindexed_slot_table = false\n"
            "unauthorized_hook = false\n"
            "unused_symbols = false\n"
        )
        lint = root / "lint.json"
        proc = subprocess.run(
            [str(z3asm_path), f"--config={toml_path}", f"--emit={lint}",
             "--lint-strict", str(root / "main.asm"), str(root / "out.sfc")],
            capture_output=True, text=True,
        )
        assert proc.returncode == 0, proc.stdout + proc.stderr
        data = json.loads(lint.read_text())
        assert data["success"] is True
        assert data["warnings"] == []
        assert data["errors"] == []


def test_unknown_config_keys_emit_explicit_warnings(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        (root / "main.asm").write_text(CLEAN_ASM)
        toml_path = root / "z3dk.toml"
        toml_path.write_text(
            "[project]\n"
            "preset = \"alttp\"\n"
            "\n"
            "[lint]\n"
            "strict = false\n"
            "check_hooks = true\n"
            "find_mx = true\n"
            "\n"
            "[hooks]\n"
            "root = \".\"\n"
            "\n"
            "top_level_typo = 123\n"
        )
        proc = subprocess.run(
            [str(z3asm_path), f"--config={toml_path}", str(root / "main.asm"),
             str(root / "out.sfc")],
            capture_output=True, text=True,
        )
        assert proc.returncode == 0, proc.stdout + proc.stderr
        assert "unknown config key 'lint.check_hooks'" in proc.stderr
        assert "unknown config key 'lint.find_mx'" in proc.stderr
        assert "unknown config key 'hooks.root'" in proc.stderr
        assert "unknown config key 'hooks.top_level_typo'" in proc.stderr
        assert f"{toml_path}:6: warning:" in proc.stderr


def test_lint_strict_and_lint_error_fail_build(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        asm = root / "main.asm"
        asm.write_text(K1_BUG_ASM)
        toml_path = root / "z3dk.toml"
        toml_path.write_text(
            "[project]\n"
            "preset = \"alttp\"\n"
            "\n"
            "[lint]\n"
            "warn_unauthorized_hook = false\n"
            "warn_unused_symbols = false\n"
        )

        # 1. --lint-strict fails even without --emit=lint.json and does not write ROM.
        out_strict = root / "strict.sfc"
        proc = subprocess.run(
            [str(z3asm_path), f"--config={toml_path}", "--lint-strict",
             str(asm), str(out_strict)],
            capture_output=True, text=True,
        )
        assert proc.returncode != 0
        assert "[unindexed-slot-table]" in proc.stderr
        assert not out_strict.exists()

        # 2. --lint-error (bare) fails and marks lint.json success=false.
        lint_json = root / "lint_error.json"
        proc = subprocess.run(
            [str(z3asm_path), f"--config={toml_path}", "--lint-error",
             f"--emit=lint:{lint_json}", str(asm), str(root / "err.sfc")],
            capture_output=True, text=True,
        )
        assert proc.returncode != 0
        data = json.loads(lint_json.read_text())
        assert data["success"] is False
        assert any("[unindexed-slot-table]" in e["message"] for e in data["errors"])

        # 3. --lint-error=<non-matching-rule> passes (only promoted rules fail).
        out_other = root / "other.sfc"
        proc = subprocess.run(
            [str(z3asm_path), f"--config={toml_path}",
             "--lint-error=forced-width-truncation",
             str(asm), str(out_other)],
            capture_output=True, text=True,
        )
        assert proc.returncode == 0, proc.stdout + proc.stderr
        assert out_other.exists()

        # 4. --lint-error=unindexed-slot-table fails on K1 specifically.
        proc = subprocess.run(
            [str(z3asm_path), f"--config={toml_path}",
             "--lint-error=unindexed-slot-table",
             str(asm), str(root / "k1.sfc")],
            capture_output=True, text=True,
        )
        assert proc.returncode != 0
        assert "[unindexed-slot-table]" in proc.stderr


def test_lint_strict_from_config_and_cli_override(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        asm = root / "main.asm"
        asm.write_text(K1_BUG_ASM)
        toml_path = root / "z3dk.toml"
        toml_path.write_text(
            "[project]\n"
            "preset = \"alttp\"\n"
            "\n"
            "[lint]\n"
            "strict = true\n"
            "warn_unauthorized_hook = false\n"
            "warn_unused_symbols = false\n"
        )
        proc = subprocess.run(
            [str(z3asm_path), f"--config={toml_path}", str(asm), str(root / "a.sfc")],
            capture_output=True, text=True,
        )
        assert proc.returncode != 0
        assert "[unindexed-slot-table]" in proc.stderr

        # --no-lint-strict overrides config [lint] strict = true.
        proc = subprocess.run(
            [str(z3asm_path), f"--config={toml_path}", "--no-lint-strict",
             str(asm), str(root / "b.sfc")],
            capture_output=True, text=True,
        )
        assert proc.returncode == 0, proc.stdout + proc.stderr
        assert (root / "b.sfc").exists()


def test_config_wires_prohibited_range_map_to_lint(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        asm = root / "main.asm"
        asm.write_text(CLEAN_ASM)
        toml_path = root / "z3dk.toml"
        toml_path.write_text(
            "[lint]\n"
            "warn_unauthorized_hook = false\n"
            "warn_unused_symbols = false\n"
            "\n"
            "[lint.prohibited_memory_ranges]\n"
            "\"$808000-$808010\" = \"protected header\"\n"
        )
        proc = subprocess.run(
            [str(z3asm_path), f"--config={toml_path}", "--lint-strict",
             str(asm), str(root / "out.sfc")],
            capture_output=True, text=True,
        )
        assert proc.returncode != 0
        assert "protected header" in proc.stderr
