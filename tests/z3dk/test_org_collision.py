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


def test_org_override_inline_and_preceding_comment(z3asm_path: pathlib.Path) -> None:
    marked = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "a.asm"\n'
                'incsrc "b.asm"\n'
            ),
            "a.asm": (
                "org $008000\n"
                "  db $01, $02, $03, $04, $05, $06, $07, $08\n"
            ),
            "b.asm": (
                "org $008000 ; @org-override\n"
                "  db $AA, $BB\n"
                "; @ORG-OVERRIDE\n"
                "; Intentional layered table override\n"
                "org $008004\n"
                "  db $CC, $DD\n"
            ),
        },
    )
    assert marked["success"] is True, marked
    assert _org_collisions(marked) == [], marked

    unmarked = _run_lint_files(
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
                "org $008000 ; @org-override-nope\n"
                "  db $AA, $BB\n"
            ),
        },
    )
    assert unmarked["success"] is False, unmarked
    collisions = _org_collisions(unmarked)
    assert len(collisions) == 1, unmarked
    assert pathlib.Path(collisions[0]["file"]).name == "b.asm", collisions
    assert collisions[0]["line"] == 2, collisions
    assert "a.asm:2" in collisions[0]["message"], collisions


def test_org_override_colon_separated_and_scope_reset(
    z3asm_path: pathlib.Path,
) -> None:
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
                "assert read1($008000) == $00 : org $008000 : db $AA ; @org-override\n"
                "org $008001 : db $BB\n"
                "; @org-override\n"
                "\n"
                "org $008002 : db $CC\n"
                "if 0\n"
                "  ; @org-override\n"
                "endif\n"
                "org $008003 : db $DD\n"
            ),
        },
    )
    assert lint["success"] is False, lint
    collisions = _org_collisions(lint)
    assert len(collisions) == 3, lint
    lines = [c["line"] for c in collisions]
    assert lines == [2, 5, 9], collisions


def test_org_override_pushpc_scope(z3asm_path: pathlib.Path) -> None:
    lint = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                "org $008000\n"
                "  db $01, $02, $03, $04, $05, $06, $07, $08\n"
                "org $008010\n"
                "  db $10, $11\n"
                "pushpc ; @org-override\n"
                "  org $008000\n"
                "    db $AA, $BB\n"
                "  org $008004\n"
                "    db $CC, $DD\n"
                "pullpc\n"
                "org $008002\n"
                "  db $EE\n"
                "org $008006 ; @org-override\n"
                "  db $FF\n"
                "  pushpc\n"
                "    org $008010\n"
                "      db $99\n"
                "  pullpc\n"
            ),
        },
    )
    assert lint["success"] is False, lint
    collisions = _org_collisions(lint)
    assert len(collisions) == 2, lint
    lines = sorted(c["line"] for c in collisions)
    assert lines == [13, 18], collisions


def test_org_override_asymmetry_earlier_marked_later_unmarked(
    z3asm_path: pathlib.Path,
) -> None:
    lint = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "a.asm"\n'
                'incsrc "b.asm"\n'
            ),
            "a.asm": (
                "org $008000 ; @org-override\n"
                "  db $01, $02, $03, $04\n"
            ),
            "b.asm": (
                "org $008000\n"
                "  db $AA, $BB\n"
            ),
        },
    )
    assert lint["success"] is False, lint
    collisions = _org_collisions(lint)
    assert len(collisions) == 1, lint
    assert pathlib.Path(collisions[0]["file"]).name == "b.asm", collisions
    assert collisions[0]["line"] == 2, collisions
    assert "a.asm:2" in collisions[0]["message"], collisions


def test_org_override_wide_marked_does_not_mask_unmarked_collision(
    z3asm_path: pathlib.Path,
) -> None:
    lint = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "a.asm"\n'
                'incsrc "b.asm"\n'
                'incsrc "c.asm"\n'
            ),
            "a.asm": (
                "org $008000\n"
                "  fillbyte $11 : fill 8\n"
            ),
            "b.asm": (
                "org $008002\n"
                "  db $22, $23, $24, $25\n"
            ),
            "c.asm": (
                "org $008000 ; @org-override\n"
                "  fillbyte $33 : fill 16\n"
            ),
        },
    )
    assert lint["success"] is False, lint
    collisions = _org_collisions(lint)
    assert len(collisions) == 1, lint
    assert pathlib.Path(collisions[0]["file"]).name == "b.asm", collisions
    assert collisions[0]["line"] == 2, collisions
    assert "a.asm:2" in collisions[0]["message"], collisions


def test_org_collision_macro_reports_call_site_and_body_note(
    z3asm_path: pathlib.Path,
) -> None:
    lint = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "macros.asm"\n'
                'incsrc "base.asm"\n'
                'incsrc "caller.asm"\n'
                'incsrc "first.asm"\n'
                'incsrc "second.asm"\n'
            ),
            "macros.asm": (
                "macro PatchByte(addr, val)\n"
                "  org <addr>\n"
                "  db <val>\n"
                "endmacro\n"
                "macro OuterSlot(addr, val)\n"
                "  %PatchByte(<addr>, <val>)\n"
                "endmacro\n"
            ),
            "base.asm": (
                "org $008000\n"
                "  db $01, $02, $03, $04\n"
            ),
            "caller.asm": (
                "; line 1\n"
                "; line 2\n"
                "; line 3\n"
                "; line 4\n"
                "%PatchByte($008002, $AA)\n"
            ),
            "first.asm": (
                "; line 1\n"
                "; line 2\n"
                "; line 3\n"
                "%OuterSlot($008010, $11)\n"
            ),
            "second.asm": (
                "; line 1\n"
                "; line 2\n"
                "; line 3\n"
                "; line 4\n"
                "; line 5\n"
                "; line 6\n"
                "%OuterSlot($008010, $22)\n"
            ),
        },
    )
    assert lint["success"] is False, lint
    collisions = _org_collisions(lint)
    assert len(collisions) == 2, lint
    by_file = {pathlib.Path(c["file"]).name: c for c in collisions}
    assert set(by_file) == {"caller.asm", "second.asm"}, collisions

    c_single = by_file["caller.asm"]
    assert c_single["line"] == 5, c_single
    assert "base.asm:2" in c_single["message"], c_single
    assert "macros.asm:3" in c_single["message"], c_single

    c_nested = by_file["second.asm"]
    assert c_nested["line"] == 7, c_nested
    assert "first.asm:4" in c_nested["message"], c_nested
    assert "macros.asm:3" in c_nested["message"], c_nested


def test_org_override_macro_body_def_and_call_site(
    z3asm_path: pathlib.Path,
) -> None:
    lint = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "macros.asm"\n'
                'incsrc "base.asm"\n'
                'incsrc "calls.asm"\n'
            ),
            "macros.asm": (
                "macro SetTwoTables(slot, a, b)\n"
                "  org $008000+<slot> ; @org-override\n"
                "  db <a>\n"
                "  org $008100+<slot>\n"
                "  db <b>\n"
                "endmacro\n"
                "macro WriteOne(addr, val)\n"
                "  org <addr>\n"
                "  db <val>\n"
                "endmacro\n"
                "macro OverrideOne(addr, val) ; @org-override\n"
                "  org <addr>\n"
                "  db <val>\n"
                "endmacro\n"
            ),
            "base.asm": (
                "org $008000\n"
                "  db $01, $02\n"
                "org $008100\n"
                "  db $03, $04\n"
            ),
            "calls.asm": (
                "%SetTwoTables(0, $AA, $BB)\n"
                "%WriteOne($008001, $CC) ; @org-override\n"
                "%WriteOne($008101, $DD)\n"
                "%OverrideOne($008101, $EE)\n"
            ),
        },
    )
    assert lint["success"] is False, lint
    collisions = _org_collisions(lint)
    assert len(collisions) == 2, lint
    lines = sorted(c["line"] for c in collisions)
    assert lines == [1, 3], collisions
    assert all(pathlib.Path(c["file"]).name == "calls.asm" for c in collisions), collisions
    assert "macros.asm:5" in [c for c in collisions if c["line"] == 1][0]["message"], collisions
    assert "macros.asm:9" in [c for c in collisions if c["line"] == 3][0]["message"], collisions


def _run_diagnostics_files(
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
        diag_path = root / "diagnostics.json"
        rom_path.write_bytes(b"\x00" * 0x80000)

        cmd = [
            str(z3asm),
            str(root / entry),
            str(rom_path),
            f"--emit={diag_path}",
        ]
        if extra_args:
            cmd.extend(extra_args)

        proc = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
        assert proc.returncode == 0, proc.stdout + proc.stderr
        return json.loads(diag_path.read_text())


def test_org_collision_folds_consecutive_macro_fanout(
    z3asm_path: pathlib.Path,
) -> None:
    # Example: alternating plain writes and macro calls under one colliding org
    # (same pattern as Oracle Music/lost_woods_v2.asm) fold into one diagnostic.
    folded = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "macros.asm"\n'
                'incsrc "base.asm"\n'
                'incsrc "song.asm"\n'
            ),
            "macros.asm": (
                "macro Note(val)\n"
                "  db <val>\n"
                "endmacro\n"
            ),
            "base.asm": (
                "org $008000\n"
                "  fillbyte $00 : fill 16\n"
            ),
            "song.asm": (
                "org $008000\n"
                "  dw $1234\n"
                "  %Note($10)\n"
                "  %Note($20)\n"
                "  db $30\n"
                "  %Note($40)\n"
                "  db $50\n"
            ),
        },
    )
    assert folded["success"] is False, folded
    collisions = _org_collisions(folded)
    assert len(collisions) == 1, folded
    err = collisions[0]
    assert pathlib.Path(err["file"]).name == "song.asm", err
    assert err["line"] == 2, err
    assert "$008000-$00800F" in err["message"], err
    assert "$008000-$008006" in err["message"], err
    assert "base.asm:2" in err["message"], err
    assert "first call " in err["message"], err
    assert "song.asm:2, +5 more through " in err["message"], err
    assert "song.asm:7" in err["message"], err

    # Control A: marking the colliding org with @org-override suppresses it.
    clean = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "macros.asm"\n'
                'incsrc "base.asm"\n'
                'incsrc "song.asm"\n'
            ),
            "macros.asm": (
                "macro Note(val)\n"
                "  db <val>\n"
                "endmacro\n"
            ),
            "base.asm": (
                "org $008000\n"
                "  fillbyte $00 : fill 16\n"
            ),
            "song.asm": (
                "org $008000 ; @org-override\n"
                "  dw $1234\n"
                "  %Note($10)\n"
                "  %Note($20)\n"
                "  db $30\n"
                "  %Note($40)\n"
                "  db $50\n"
            ),
        },
    )
    assert clean["success"] is True, clean
    assert _org_collisions(clean) == [], clean

    # Control B: an intervening overridden call breaks folding into two hits.
    split = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "macros.asm"\n'
                'incsrc "base.asm"\n'
                'incsrc "calls.asm"\n'
            ),
            "macros.asm": (
                "macro Note(val)\n"
                "  db <val>\n"
                "endmacro\n"
            ),
            "base.asm": (
                "org $008000\n"
                "  fillbyte $00 : fill 16\n"
            ),
            "calls.asm": (
                "org $008000\n"
                "  %Note($10)\n"
                "  %Note($20) ; @org-override\n"
                "  %Note($30)\n"
            ),
        },
    )
    assert split["success"] is False, split
    split_collisions = _org_collisions(split)
    assert len(split_collisions) == 2, split
    assert [c["line"] for c in split_collisions] == [2, 4], split_collisions
    assert all("first call " not in c["message"] for c in split_collisions), split_collisions


def test_org_override_resets_at_incsrc_return(
    z3asm_path: pathlib.Path,
) -> None:
    # Example A: org ; @org-override inside an included file must not leak out
    # to subsequent writes in the caller after incsrc returns.
    leaked = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "base.asm"\n'
                'incsrc "child_override.asm"\n'
                "db $BB\n"
            ),
            "base.asm": (
                "org $008000\n"
                "  db $01, $02, $03, $04\n"
            ),
            "child_override.asm": (
                "org $008000 ; @org-override\n"
                "  db $AA\n"
            ),
        },
    )
    assert leaked["success"] is False, leaked
    collisions = _org_collisions(leaked)
    assert len(collisions) == 1, leaked
    err = collisions[0]
    assert pathlib.Path(err["file"]).name == "main.asm", err
    assert err["line"] == 4, err
    assert "$008001-$008001" in err["message"], err
    assert "base.asm:2" in err["message"], err

    # Example B: parent had org ; @org-override, child re-orgs elsewhere; after
    # incsrc returns, parent continuation at the child's PC is not overridden.
    reorged = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "base.asm"\n'
                "org $008000 ; @org-override\n"
                "  db $AA\n"
                'incsrc "reorg.asm"\n'
                "db $DD\n"
            ),
            "base.asm": (
                "org $008000\n"
                "  db $01, $02\n"
                "org $008100\n"
                "  db $03, $04\n"
            ),
            "reorg.asm": (
                "org $008100 ; @org-override\n"
                "  db $CC\n"
            ),
        },
    )
    assert reorged["success"] is False, reorged
    reorg_collisions = _org_collisions(reorged)
    assert len(reorg_collisions) == 1, reorged
    assert pathlib.Path(reorg_collisions[0]["file"]).name == "main.asm", reorg_collisions
    assert reorg_collisions[0]["line"] == 6, reorg_collisions
    assert "$008101-$008101" in reorg_collisions[0]["message"], reorg_collisions

    # Control: pure data fragment incsrc (no org inside child) preserves the
    # caller's active org ; @org-override across the include.
    clean = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "base.asm"\n'
                "org $008000 ; @org-override\n"
                '  incsrc "data_chunk.asm"\n'
                "  db $BB\n"
            ),
            "base.asm": (
                "org $008000\n"
                "  db $01, $02, $03\n"
            ),
            "data_chunk.asm": (
                "db $AA\n"
            ),
        },
    )
    assert clean["success"] is True, clean
    assert _org_collisions(clean) == [], clean


def test_org_override_eum_masking_order(z3asm_path: pathlib.Path) -> None:
    # Example: E unmarked $8000-$8001, then U unmarked $8001, then M marked
    # $8000-$8007. A later marked wide write must not mask U colliding with E.
    colliding = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "e.asm"\n'
                'incsrc "u.asm"\n'
                'incsrc "m.asm"\n'
            ),
            "e.asm": (
                "org $008000\n"
                "  db $01, $02\n"
            ),
            "u.asm": (
                "org $008001\n"
                "  db $22\n"
            ),
            "m.asm": (
                "org $008000 ; @org-override\n"
                "  fillbyte $33 : fill 8\n"
            ),
        },
    )
    assert colliding["success"] is False, colliding
    collisions = _org_collisions(colliding)
    assert len(collisions) == 1, colliding
    err = collisions[0]
    assert pathlib.Path(err["file"]).name == "u.asm", err
    assert err["line"] == 2, err
    assert "$008000-$008001" in err["message"], err
    assert "$008001-$008001" in err["message"], err
    assert "e.asm:2" in err["message"], err

    # Control: when U is also marked with @org-override, no collision remains.
    clean = _run_lint_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                'incsrc "e.asm"\n'
                'incsrc "u.asm"\n'
                'incsrc "m.asm"\n'
            ),
            "e.asm": (
                "org $008000\n"
                "  db $01, $02\n"
            ),
            "u.asm": (
                "org $008001 ; @org-override\n"
                "  db $22\n"
            ),
            "m.asm": (
                "org $008000 ; @org-override\n"
                "  fillbyte $33 : fill 8\n"
            ),
        },
    )
    assert clean["success"] is True, clean
    assert _org_collisions(clean) == [], clean


def test_org_override_unsupported_placement_warns(
    z3asm_path: pathlib.Path,
) -> None:
    # Example: unsupported placements (db, incsrc, above if, blank line, EOF)
    # emit Wunused_org_override (asar-wunused-org-override).
    warned = _run_diagnostics_files(
        z3asm_path,
        {
            "inc.asm": "db $00\n",
            "main.asm": (
                "lorom\n"
                "org $008000\n"
                "  db $01 ; @org-override\n"
                'incsrc "inc.asm" ; @org-override\n'
                "; @org-override\n"
                "if 1\n"
                "  db $02\n"
                "endif\n"
                "; @org-override\n"
                "\n"
                "db $03\n"
                "; @org-override\n"
            ),
        },
    )
    assert warned["success"] is True, warned
    unused = [
        w for w in warned.get("warnings", [])
        if w.get("rule_id") == "asar-wunused-org-override"
    ]
    assert len(unused) == 5, warned
    raws = [w.get("raw", "") for w in unused]
    assert any("main.asm:3:" in r for r in raws), raws
    assert any("main.asm:4:" in r for r in raws), raws
    assert any("main.asm:6:" in r for r in raws), raws
    assert any("main.asm:10:" in r for r in raws), raws
    assert all("main.asm" in r for r in raws), raws

    # Control: all four supported placements and disabled if 0 emit zero warnings.
    clean = _run_diagnostics_files(
        z3asm_path,
        {
            "main.asm": (
                "lorom\n"
                "macro WriteVal(v) ; @org-override\n"
                "  db <v>\n"
                "endmacro\n"
                "macro PlainVal(v)\n"
                "  db <v>\n"
                "endmacro\n"
                "org $008000 ; @org-override\n"
                "  db $01\n"
                "; @org-override\n"
                "org $008001\n"
                "  db $02\n"
                "pushpc ; @org-override\n"
                "  org $008002\n"
                "  db $03\n"
                "pullpc\n"
                "org $008003\n"
                "  %WriteVal($04)\n"
                "  %PlainVal($05) ; @org-override\n"
                "if 0\n"
                "  db $FF ; @org-override\n"
                "  ; @org-override\n"
                "endif\n"
            ),
        },
    )
    assert clean["success"] is True, clean
    clean_unused = [
        w for w in clean.get("warnings", [])
        if w.get("rule_id") == "asar-wunused-org-override"
    ]
    assert clean_unused == [], clean
