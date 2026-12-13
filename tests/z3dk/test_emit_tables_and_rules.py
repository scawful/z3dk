#!/usr/bin/env python3
"""Tests for @table annotations (--emit=tables.json) and diagnostic rule_ids."""
from __future__ import annotations

import hashlib
import json
import pathlib
import subprocess
import tempfile

import pytest

from test_emit_outputs import find_z3asm


@pytest.fixture(scope="module")
def z3asm_path() -> pathlib.Path:
    exe = find_z3asm()
    if not exe:
        pytest.skip("z3asm not found (build z3dk or set Z3ASM)")
    return exe


def _write_file(path: pathlib.Path, contents: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(contents)


def test_emit_tables_fixed_terminated_and_namespaced(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        asm_path = root / "main.asm"
        rom_path = root / "out.sfc"
        tables_path = root / "tables.json"

        _write_file(
            asm_path,
            "lorom\n"
            "namespace Oracle\n"
            "org $208000\n"
            "; @table name=BiomeTable stride=1 count=4 fields=biome:u8 note=\"Per-area biome\"\n"
            "BiomeTable:\n"
            "  db $01, $02, $03, $04\n"
            "\n"
            "; @table name=SwapTable stride=4 terminator=$FF fields=req:u8,src:u8,dst:u8,tier:u8\n"
            "SwapTable:\n"
            "  db $7F, $08, $0F, $02\n"
            "  db $8B, $08, $0F, $02\n"
            "  db $FF\n"
            "\n"
            "; @table name=CastTable stride=7 terminator=$FF fields=area:u8,sub:u8,flags:u8,wx:u16,wy:u16\n"
            "CastTable:\n"
            "  db $A6, $08, $00 : dw $0E70, $0B70\n"
            "  db $FF\n"
            "namespace off\n"
            "org $208100\n"
            "CursorTable: ; @table stride=2 count=3 fields=offset:u16\n"
            "  dw $0182, $0188, $018E\n",
        )
        rom_path.write_bytes(b"\x00" * 0x200000)

        subprocess.check_call(
            [str(z3asm_path), str(asm_path), str(rom_path), "--emit=tables.json"],
            cwd=root,
        )

        payload = json.loads(tables_path.read_text())
        assert payload["version"] == 1
        assert payload["mapper"] == "lorom"
        rom_bytes = rom_path.read_bytes()
        assert payload["rom"]["sha256"] == hashlib.sha256(rom_bytes).hexdigest()
        assert payload["rom"]["size"] == len(rom_bytes)

        by_name = {t["name"]: t for t in payload["tables"]}
        assert set(by_name) == {"BiomeTable", "SwapTable", "CastTable", "CursorTable"}

        biome = by_name["BiomeTable"]
        assert biome["symbol"] == "Oracle_BiomeTable"
        assert biome["address"] == "0x208000"
        assert biome["snes"] == "$20:8000"
        assert biome["pc"] == "0x100000"
        assert biome["stride"] == 1
        assert biome["count"] == 4
        assert biome["total_bytes"] == 4
        assert biome["note"] == "Per-area biome"
        assert biome["fields"] == [{"name": "biome", "type": "u8", "width": 1, "offset": 0}]
        assert "terminator" not in biome

        swap = by_name["SwapTable"]
        assert swap["symbol"] == "Oracle_SwapTable"
        assert swap["address"] == "0x208004"
        assert swap["stride"] == 4
        assert swap["terminator"] == "0xFF"
        assert swap["terminator_width"] == 1
        assert swap["measured_count"] == 2
        assert swap["total_bytes"] == 9
        assert "count" not in swap
        assert [(f["name"], f["width"], f["offset"]) for f in swap["fields"]] == [
            ("req", 1, 0),
            ("src", 1, 1),
            ("dst", 1, 2),
            ("tier", 1, 3),
        ]

        cast = by_name["CastTable"]
        assert cast["stride"] == 7
        assert cast["measured_count"] == 1
        assert cast["total_bytes"] == 8
        assert [(f["name"], f["type"], f["width"], f["offset"]) for f in cast["fields"]] == [
            ("area", "u8", 1, 0),
            ("sub", "u8", 1, 1),
            ("flags", "u8", 1, 2),
            ("wx", "u16", 2, 3),
            ("wy", "u16", 2, 5),
        ]

        cursor = by_name["CursorTable"]
        assert cursor["symbol"] == "CursorTable"
        assert cursor["address"] == "0x208100"
        assert cursor["stride"] == 2
        assert cursor["count"] == 3
        assert cursor["total_bytes"] == 6
        assert cursor["fields"] == [{"name": "offset", "type": "u16", "width": 2, "offset": 0}]


def test_emit_tables_config_and_custom_path(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        _write_file(
            root / "z3dk.toml",
            'emit = ["tables.json"]\n',
        )
        _write_file(
            root / "main.asm",
            "lorom\n"
            "org $008000\n"
            "; @table name=SmallTable stride=2 count=2 fields=a:u8,b:u8\n"
            "SmallTable:\n"
            "  db $01, $02, $03, $04\n",
        )
        rom_path = root / "out.sfc"
        rom_path.write_bytes(b"\x00" * 0x80000)

        subprocess.check_call(
            [
                str(z3asm_path),
                f"--config={root / 'z3dk.toml'}",
                "--emit=tables:custom_tables.json",
                str(root / "main.asm"),
                str(rom_path),
            ],
            cwd=root,
        )
        assert (root / "tables.json").exists()
        assert (root / "custom_tables.json").exists()
        data = json.loads((root / "custom_tables.json").read_text())
        assert len(data["tables"]) == 1
        assert data["tables"][0]["name"] == "SmallTable"


def test_emit_tables_failed_assembly_omits_rom_hash(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        _write_file(
            root / "bad.asm",
            "lorom\norg $008000\n  JSL MissingTarget\n",
        )
        rc = subprocess.call(
            [str(z3asm_path), "bad.asm", "bad.sfc", "--emit=tables:bad_tables.json"],
            cwd=root,
        )
        assert rc != 0
        assert not (root / "bad.sfc").exists()
        out = json.loads((root / "bad_tables.json").read_text())
        assert "sha256" not in out.get("rom", {})


def test_table_annotation_lint_rules(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        _write_file(
            root / "main.asm",
            "lorom\n"
            "org $008000\n"
            "; @table name=BadStride stride=4 count=2 fields=a:u8,b:u16\n"
            "BadStride:\n"
            "  db $00, $00, $00, $00\n"
            "; @table name=MissingBound stride=2 fields=a:u16\n"
            "MissingBound:\n"
            "  dw $0000\n",
        )
        rom_path = root / "out.sfc"
        rom_path.write_bytes(b"\x00" * 0x80000)
        subprocess.check_call(
            [str(z3asm_path), "main.asm", "out.sfc", "--emit=lint.json"],
            cwd=root,
        )
        lint = json.loads((root / "lint.json").read_text())
        rule_ids = {w["rule_id"] for w in lint["warnings"]}
        assert "table-stride-mismatch" in rule_ids
        assert "table-annotation-invalid" in rule_ids


def test_diagnostics_and_lint_have_stable_rule_ids(z3asm_path: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        # 1. Assembly error -> diagnostics.json carries stable asar-* rule_id.
        _write_file(root / "err.asm", "lorom\norg $008000\n  JSL UndefinedLabel\n")
        rc = subprocess.call(
            [str(z3asm_path), "err.asm", "err.sfc", "--emit=diagnostics.json"],
            cwd=root,
        )
        assert rc != 0
        diag_json = json.loads((root / "diagnostics.json").read_text())
        assert diag_json["errors"], "expected assembly error"
        for err in diag_json["errors"]:
            assert err["rule_id"].startswith("asar-")

        # 2. Lint diagnostics -> lint.json carries stable rule_ids for both
        #    classic lint checks and bracketed peephole rules.
        _write_file(
            root / "lint_case.asm",
            "lorom\n"
            "org $008000 ; @hook name=OverflowHook protected_size=4\n"
            "  JSL LongCallee\n"
            "  NOP\n"
            "org $008020\n"
            "Caller:\n"
            "  JSR LongCallee\n"
            "  REP #$20\n"
            "  PHA\n"
            "  SEP #$20\n"
            "  PLA\n"
            "  STA.b $0D40\n"
            "  RTL\n"
            "org $008040\n"
            "LongCallee:\n"
            "  RTL\n",
        )
        rom_path = root / "lint.sfc"
        rom_path.write_bytes(b"\x00" * 0x80000)
        subprocess.check_call(
            [str(z3asm_path), "lint_case.asm", "lint.sfc", "--emit=lint.json"],
            cwd=root,
        )
        lint_json = json.loads((root / "lint.json").read_text())
        assert lint_json["success"] is False, lint_json
        error_rules = {e["rule_id"] for e in lint_json["errors"]}
        warning_rules = {w["rule_id"] for w in lint_json["warnings"]}
        assert "hook-protected-size" in error_rules, lint_json
        assert "stack-width-mismatch" in error_rules, lint_json
        assert "call-return-mismatch" in error_rules, lint_json
        assert "unused-symbol" in warning_rules, lint_json
        assert "forced-width-truncation" in warning_rules, lint_json
        for item in lint_json["errors"] + lint_json["warnings"]:
            assert isinstance(item.get("rule_id"), str) and item["rule_id"]
