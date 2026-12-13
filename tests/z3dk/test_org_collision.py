#!/usr/bin/env python3
"""Tests for real org-collision detection in z3dk_core/lint.cc."""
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


def _run_lint_files(
    z3asm: pathlib.Path,
    files: dict[str, str],
    extra_args: list[str] | None = None,
    entry: str = "main.asm",
) -> dict:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp).resolve()
        for rel_path, contents in files.items():
            target = root / rel_path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(contents)

        rom_path = root / "out.sfc"
        lint_path = root / "lint.json"
        rom_path.write_bytes(b"\x00" * 0x80000)

        cmd = [
            str(z3asm),
            str(root / entry),
            str(rom_path),
            f"--emit={lint_path}",
        ]
        if extra_args:
            cmd.extend(extra_args)

        proc = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
        assert proc.returncode == 0, proc.stdout + proc.stderr
        return json.loads(lint_path.read_text())


def _org_collisions(lint: dict) -> list[dict]:
    return [e for e in lint.get("errors", []) if e.get("rule_id") == "org-collision"]


def test_org_collision_two_files(z3asm_path: pathlib.Path) -> None:
    lint = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "a.asm"\n'
                'incsrc "b.asm"\n'
            ),
            "a.asm": (
                "org $008000\n"
                "  db $01, $02, $03, $04\n"
            ),
            "b.asm": (
                "org $008002\n"
                "  db $AA, $BB\n"
            ),
        },
    )
    assert lint["success"] is False, lint
    collisions = _org_collisions(lint)
    assert len(collisions) == 1, lint
    err = collisions[0]
    assert pathlib.Path(err["file"]).name == "b.asm", err
    assert err["line"] == 2, err
    assert "$008000-$008003" in err["message"], err
    assert "$008002-$008003" in err["message"], err
    assert "a.asm:2" in err["message"], err


def test_contiguous_org_across_two_lines_no_collision(
    z3asm_path: pathlib.Path,
) -> None:
    lint = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                "org $008000\n"
                "  db $01, $02\n"
                "  db $03, $04\n"
                'incsrc "tail.asm"\n'
                "org $008006\n"
                "  db $07, $08\n"
            ),
            "tail.asm": "  db $05, $06\n",
        },
    )
    assert lint["success"] is True, lint
    assert _org_collisions(lint) == [], lint


def test_org_collision_lorom_mirror_overlap(z3asm_path: pathlib.Path) -> None:
    lint = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "a.asm"\n'
                'incsrc "b.asm"\n'
            ),
            "a.asm": (
                "org $008000\n"
                "  db $01, $02, $03, $04\n"
            ),
            "b.asm": (
                "org $808002\n"
                "  db $AA, $BB\n"
            ),
        },
    )
    assert lint["success"] is False, lint
    collisions = _org_collisions(lint)
    assert len(collisions) == 1, lint
    err = collisions[0]
    assert pathlib.Path(err["file"]).name == "b.asm", err
    assert err["line"] == 2, err
    assert "a.asm:2" in err["message"], err


def test_org_collision_same_start_address(z3asm_path: pathlib.Path) -> None:
    lint = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "a.asm"\n'
                'incsrc "b.asm"\n'
                "org $009000\n"
                "Target:\n"
                "  RTL\n"
            ),
            "a.asm": (
                "org $008000\n"
                "  JSL Target\n"
            ),
            "b.asm": (
                "org $008000\n"
                "  NOP : NOP : NOP : NOP\n"
            ),
        },
    )
    assert lint["success"] is False, lint
    collisions = _org_collisions(lint)
    assert len(collisions) == 1, lint
    err = collisions[0]
    assert pathlib.Path(err["file"]).name == "b.asm", err
    assert err["line"] == 2, err
    assert "a.asm:2" in err["message"], err


def test_org_collision_multiple_overlaps_against_wider_org(
    z3asm_path: pathlib.Path,
) -> None:
    lint = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "base.asm"\n'
                'incsrc "patch1.asm"\n'
                'incsrc "patch2.asm"\n'
            ),
            "base.asm": (
                "org $008000\n"
                "  fillbyte $EA : fill 16\n"
            ),
            "patch1.asm": (
                "org $008002\n"
                "  db $11, $12\n"
            ),
            "patch2.asm": (
                "org $008008\n"
                "  db $21, $22\n"
            ),
        },
    )
    assert lint["success"] is False, lint
    collisions = _org_collisions(lint)
    assert len(collisions) == 2, lint
    files = {pathlib.Path(err["file"]).name for err in collisions}
    assert files == {"patch1.asm", "patch2.asm"}, collisions
    for err in collisions:
        assert "base.asm:2" in err["message"], err


def test_pushpc_pullpc_clean_and_colliding(z3asm_path: pathlib.Path) -> None:
    clean = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                "org $008000\n"
                "  db $01, $02\n"
                "  pushpc\n"
                "  org $009000\n"
                "    db $AA, $BB\n"
                "  pullpc\n"
                "  db $03, $04\n"
            ),
        },
    )
    assert clean["success"] is True, clean
    assert _org_collisions(clean) == [], clean

    colliding = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                "org $008000\n"
                "  db $01, $02, $03, $04\n"
                "  pushpc\n"
                "  org $008002\n"
                "    db $AA, $BB\n"
                "  pullpc\n"
            ),
        },
    )
    assert colliding["success"] is False, colliding
    collisions = _org_collisions(colliding)
    assert len(collisions) == 1, colliding
    assert collisions[0]["line"] == 6, collisions


def test_org_collision_suppressed_by_cli_and_config(
    z3asm_path: pathlib.Path,
) -> None:
    files = {
        "main.asm": (
            "lorom\n"
            'incsrc "a.asm"\n'
            'incsrc "b.asm"\n'
        ),
        "a.asm": (
            "org $008000\n"
            "  db $01, $02, $03, $04\n"
        ),
        "b.asm": (
            "org $008002\n"
            "  db $AA, $BB\n"
        ),
    }

    cli_off = _run_lint_files(z3asm_path, files, extra_args=["--lint-no-org"])
    assert cli_off["success"] is True, cli_off
    assert _org_collisions(cli_off) == [], cli_off

    files_with_config = dict(files)
    files_with_config["z3dk.toml"] = "warn_org_collision = false\n"
    cfg_off = _run_lint_files(z3asm_path, files_with_config)
    assert cfg_off["success"] is True, cfg_off
    assert _org_collisions(cfg_off) == [], cfg_off


def test_chained_prot_no_false_org_collision(z3asm_path: pathlib.Path) -> None:
    lint = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                "org $008000\n"
                "  autoclean JSL MainCode\n"
                "freedata\n"
                "DataA:\n"
                "  db $01, $02\n"
                "freedata\n"
                "DataB:\n"
                "  db $03, $04\n"
                "freecode\n"
                "  prot DataA\n"
                "  prot DataB\n"
                "MainCode:\n"
                "  RTL\n"
            ),
        },
    )
    assert lint["success"] is True, lint
    assert _org_collisions(lint) == [], lint
