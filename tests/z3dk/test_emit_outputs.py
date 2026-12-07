#!/usr/bin/env python3
"""Tests for z3asm emitted outputs (hooks.json + annotations.json)."""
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
    """Resolve z3asm binary: Z3ASM env, then build/bin/z3asm, then PATH."""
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
    return pathlib.Path(shutil.which("z3asm")) if shutil.which("z3asm") else None


@pytest.fixture(scope="module")
def z3asm_path() -> pathlib.Path:
    exe = find_z3asm()
    if not exe:
        pytest.skip("z3asm not found (build z3dk or set Z3ASM)")
    return exe


def _write_file(path: pathlib.Path, contents: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(contents)


def test_emit_hooks_and_annotations(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        asm_path = root / "main.asm"
        rom_path = root / "out.sfc"
        hooks_path = root / "hooks.json"
        annotations_path = root / "annotations.json"
        sourcemap_path = root / "sourcemap.json"

        _write_file(
            asm_path,
            "lorom\n"
            "org $008000 : JSL HookTarget ; @hook name=TestHook kind=jsl target=HookTarget expected_m=8 expected_x=8\n"
            "HookTarget:\n"
            "  RTL\n"
            "TestVar = $7E0010 ; @watch fmt=hex\n"
            "; @assert A == $00\n"
            "; @abi long_entry\n",
        )

        rom_path.write_bytes(b"\x00" * 0x200000)

        cmd = [
            str(z3asm_path),
            str(asm_path),
            str(rom_path),
            "--emit=hooks.json",
            "--emit=annotations.json",
            "--emit=sourcemap.json",
        ]
        subprocess.check_call(cmd, cwd=root)

        hooks = json.loads(hooks_path.read_text())
        hooks_list = hooks.get("hooks", [])
        # Addresses are emitted as written in the org ($00 bank, not $80).
        target = next((h for h in hooks_list if h.get("address") == "0x008000"), None)
        assert target is not None, "missing hook entry for $008000"
        assert target.get("name") == "TestHook"
        assert target.get("kind") == "jsl"
        assert target.get("target") == "HookTarget"
        assert target.get("expected_m") == 8
        assert target.get("expected_x") == 8

        annotations = json.loads(annotations_path.read_text())
        ann_list = annotations.get("annotations", [])
        watch = next((a for a in ann_list if a.get("type") == "watch"), None)
        assert watch is not None, "missing @watch annotation"
        assert watch.get("label") == "TestVar"
        assert watch.get("address") == "0x7E0010"
        assert watch.get("format") == "hex"

        assert any(a.get("type") == "assert" for a in ann_list), "missing @assert annotation"
        assert any(a.get("type") == "abi" for a in ann_list), "missing @abi annotation"

        assert sourcemap_path.exists(), "sourcemap.json missing"


def test_emit_hooks_infers_kind_target_and_splits_orgs(z3asm_path: pathlib.Path) -> None:
    """Hooks without @hook get kind/target from code; adjacent orgs split."""
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        (root / "src").mkdir()
        _write_file(
            root / "main.asm",
            "lorom\n"
            "incsrc \"src/hooks.asm\"\n",
        )
        _write_file(
            root / "src" / "hooks.asm",
            "org $008100\n"
            "  JSL.l LongRoutine\n"
            "org $008104 ; @abi m8x8\n"
            "  JML LongRoutine\n"
            "org $008108+$02\n"
            "Pool_Table:\n"
            "  db $01, $02\n"
            "org $008200\n"
            "#_008200: dw 32, -12\n"
            "org $208000\n"
            "LongRoutine:\n"
            "  RTL\n",
        )
        (root / "out.sfc").write_bytes(b"\x00" * 0x200000)
        subprocess.check_call(
            [str(z3asm_path), "main.asm", "out.sfc", "--emit=hooks.json"], cwd=root
        )
        hooks = {h["address"]: h for h in json.loads((root / "hooks.json").read_text())["hooks"]}

        jsl = hooks["0x008100"]
        assert jsl["kind"] == "jsl"
        assert jsl["target"] == "LongRoutine"
        assert jsl["size"] == 4
        assert jsl["source"] == "src/hooks.asm:1"
        assert jsl["module"] == "src"

        jml = hooks["0x008104"]
        assert jml["kind"] == "jml"
        assert jml["expected_m"] == 8 and jml["expected_x"] == 8
        assert jml["expected_exit_m"] == 8 and jml["expected_exit_x"] == 8
        assert jml["skip_abi"] is False

        # "#_addr:" labels are skipped: "dw 32, -12" is data even though its
        # first byte ($20) is the JSR opcode.
        addr_label_data = hooks["0x008200"]
        assert addr_label_data["kind"] == "data"
        assert addr_label_data["skip_abi"] is True

        data = hooks["0x00810A"]
        assert data["kind"] == "data"
        assert data["skip_abi"] is True


def test_emit_hooks_records_output_rom_hash(z3asm_path: pathlib.Path) -> None:
    """hooks.json carries the SHA-256 and size of the ROM this run wrote."""
    import hashlib

    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        _write_file(root / "main.asm", "lorom\norg $008000\n  JSL $208000\n")
        rom = root / "out.sfc"
        rom.write_bytes(b"\x00" * 0x200000)
        subprocess.check_call(
            [str(z3asm_path), "main.asm", "out.sfc", "--emit=hooks.json"], cwd=root
        )
        meta = json.loads((root / "hooks.json").read_text())["rom"]
        data = rom.read_bytes()
        assert meta["sha256"] == hashlib.sha256(data).hexdigest()
        assert meta["size"] == len(data)

        # A failed assembly writes no ROM. It must not emit a hash either:
        # either no hooks file, or one without rom.sha256.
        _write_file(root / "bad.asm", "lorom\norg $008000\n  JSL UndefinedLabel\n")
        rc = subprocess.call(
            [str(z3asm_path), "bad.asm", "bad.sfc", "--emit=bad_hooks.json"], cwd=root
        )
        assert rc != 0
        assert not (root / "bad.sfc").exists()
        bad_hooks = root / "bad_hooks.json"
        if bad_hooks.exists():
            assert "sha256" not in json.loads(bad_hooks.read_text()).get("rom", {})
