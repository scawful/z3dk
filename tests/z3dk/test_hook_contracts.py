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


def _run_lint_files(
    z3asm: pathlib.Path, files: dict[str, str], entry: str = "main.asm"
) -> tuple[dict, dict]:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp).resolve()
        for rel_path, contents in files.items():
            target = root / rel_path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(contents)

        rom_path = root / "out.sfc"
        lint_path = root / "lint.json"
        hooks_path = root / "hooks.json"
        rom_path.write_bytes(b"\x00" * 0x80000)

        subprocess.check_call(
            [
                str(z3asm),
                str(root / entry),
                str(rom_path),
                f"--emit={lint_path}",
                f"--emit={hooks_path}",
            ],
            cwd=root,
        )
        return json.loads(lint_path.read_text()), json.loads(hooks_path.read_text())


def test_adjacent_unannotated_org_does_not_false_overflow(
    z3asm_path: pathlib.Path,
) -> None:
    # Weather JML (4 B at $02A4C9) immediately followed by an adjacent
    # unannotated org at hook+4 ($02A4CD, ZSCustomOverworld shape).
    lint, _ = _run_lint(
        z3asm_path,
        "lorom\n"
        "org $02A4C9 : JML WeatherHook ; @hook name=WeatherHook kind=jml protected_size=4\n"
        "org $02A4CD\n"
        "  LDA #$01\n"
        "  STA $7E0000\n"
        "  LDA #$02\n"
        "  STA $7E0001\n"
        "  RTS\n"
        "org $009000\n"
        "WeatherHook:\n"
        "  RTL\n",
    )
    assert lint["success"] is True, lint
    assert lint["errors"] == [], lint


def test_sparse_table_override_uses_own_write_region_with_controls(
    z3asm_path: pathlib.Path,
) -> None:
    # Example: 1-byte table overrides (mid-table and offset 0) inside an
    # earlier larger table must measure only each override's own write region.
    lint_ok, _ = _run_lint_files(
        z3asm_path,
        {
            "main.asm": 'lorom\nincsrc "base_table.asm"\nincsrc "overrides.asm"\n',
            "base_table.asm": "org $008100\n  fillbyte $00 : fill 32\n",
            "overrides.asm": (
                "org $008106 ; @org-override @hook name=SparseMid kind=data protected_size=1\n"
                "  db $99\n"
                "org $008100 ; @org-override @hook name=SparseZero kind=data protected_size=1\n"
                "  db $42\n"
            ),
        },
    )
    assert lint_ok["success"] is True, lint_ok
    assert lint_ok["errors"] == [], lint_ok

    # Control A: a real hook with protected_size=4 writing 6 bytes in one org still flags.
    lint_overflow, _ = _run_lint(
        z3asm_path,
        "lorom\n"
        "org $008000 ; @hook name=Overflow6 protected_size=4\n"
        "  JSL HookTarget\n"
        "  NOP\n"
        "  NOP\n"
        "org $009000\n"
        "HookTarget:\n"
        "  RTL\n",
    )
    assert lint_overflow["success"] is False, lint_overflow
    assert any(
        e.get("rule_id") == "hook-protected-size"
        and "Overflow6" in e["message"]
        and "wrote 6 bytes" in e["message"]
        and "protected_size=4" in e["message"]
        for e in lint_overflow["errors"]
    ), lint_overflow

    # Control B: a 2-byte override against protected_size=1 still flags.
    lint_sparse_overflow, _ = _run_lint_files(
        z3asm_path,
        {
            "main.asm": 'lorom\nincsrc "base_table.asm"\nincsrc "overrides.asm"\n',
            "base_table.asm": "org $008100\n  fillbyte $00 : fill 32\n",
            "overrides.asm": (
                "org $008106 ; @org-override @hook name=SparseOverflow kind=data protected_size=1\n"
                "  db $99, $AA\n"
            ),
        },
    )
    assert lint_sparse_overflow["success"] is False, lint_sparse_overflow
    assert any(
        e.get("rule_id") == "hook-protected-size"
        and "SparseOverflow" in e["message"]
        and "wrote 2 bytes" in e["message"]
        and "protected_size=1" in e["message"]
        for e in lint_sparse_overflow["errors"]
    ), lint_sparse_overflow


def test_disabled_if_branch_hooks_are_dropped_with_control(
    z3asm_path: pathlib.Path,
) -> None:
    # Example: literal org hook over an earlier table (`sheet_overrides.asm:824`
    # shape), symbolic org hook (`abyss_tile16_bank.asm:103` shape), and
    # comment-above-org hook inside `if 0` must produce no contracts.
    lint_disabled, _ = _run_lint_files(
        z3asm_path,
        {
            "main.asm": 'lorom\nincsrc "base_table.asm"\nincsrc "hooks.asm"\n',
            "base_table.asm": "org $008100\n  fillbyte $00 : fill 32\n",
            "hooks.asm": (
                "!DISABLED_ADDR = $008200\n"
                "if 0\n"
                "org $008106 ; @hook name=DeadLit kind=data protected_size=1\n"
                "  db $C3\n"
                "org !DISABLED_ADDR ; @hook name=DeadSym kind=data protected_size=4\n"
                "  db $01, $02, $03, $04\n"
                "; @hook name=DeadAbove protected_size=4\n"
                "org $008300\n"
                "  JSL LiveTarget\n"
                "endif\n"
                "org $008400 : JSL LiveTarget\n"
                "org $009000\n"
                "LiveTarget:\n"
                "  RTL\n"
            ),
        },
    )
    assert lint_disabled["success"] is True, lint_disabled
    assert lint_disabled["errors"] == [], lint_disabled

    # Control: the same literal and symbolic hooks inside `if 1` produce
    # contracts and catch protected_size overflows.
    lint_enabled, _ = _run_lint_files(
        z3asm_path,
        {
            "main.asm": 'lorom\nincsrc "base_table.asm"\nincsrc "hooks.asm"\n',
            "base_table.asm": "org $008100\n  fillbyte $00 : fill 32\n",
            "hooks.asm": (
                "!ENABLED_ADDR = $008200\n"
                "if 1\n"
                "org $008106 ; @org-override @hook name=LiveLit kind=data protected_size=1\n"
                "  db $C3, $C4\n"
                "org !ENABLED_ADDR ; @hook name=LiveSym kind=data protected_size=2\n"
                "  db $01, $02, $03\n"
                "endif\n"
            ),
        },
    )
    assert lint_enabled["success"] is False, lint_enabled
    assert any(
        e.get("rule_id") == "hook-protected-size" and "LiveLit" in e["message"]
        for e in lint_enabled["errors"]
    ), lint_enabled
    assert any(
        e.get("rule_id") == "hook-protected-size" and "LiveSym" in e["message"]
        for e in lint_enabled["errors"]
    ), lint_enabled


def test_incsrc_body_hook_enforces_protected_size_with_control(
    z3asm_path: pathlib.Path,
) -> None:
    # Example (`Dungeons/sky_room_sky.asm:45` shape): an org-line @hook whose
    # body comes from an incsrc (zero bytes emitted directly in the hook file)
    # must keep its contract and catch protected_size overflows.
    lint_live, _ = _run_lint_files(
        z3asm_path,
        {
            "main.asm": 'lorom\nincsrc "hook.asm"\n',
            "hook.asm": (
                "org $008200 ; @hook name=IncsrcData kind=data protected_size=4\n"
                '  incsrc "body.asm"\n'
            ),
            "body.asm": "  db $01, $02, $03, $04, $05\n",
        },
    )
    assert lint_live["success"] is False, lint_live
    assert any(
        e.get("rule_id") == "hook-protected-size"
        and "IncsrcData" in e["message"]
        and "$008200" in e["message"]
        and "wrote 5 bytes" in e["message"]
        and "protected_size=4" in e["message"]
        for e in lint_live["errors"]
    ), lint_live

    # Control: the same incsrc hook inside `if 0` (even when an earlier file
    # already wrote bytes at $008200 and the hook file has a later live org)
    # must produce no contract.
    lint_disabled, _ = _run_lint_files(
        z3asm_path,
        {
            "main.asm": 'lorom\nincsrc "base.asm"\nincsrc "hook.asm"\n',
            "base.asm": "org $008200\n  fillbyte $00 : fill 16\n",
            "hook.asm": (
                "if 0\n"
                "org $008200 ; @hook name=DeadIncsrc kind=data protected_size=4\n"
                '  incsrc "body.asm"\n'
                "endif\n"
                "org $008300\n"
                "  db $00\n"
            ),
            "body.asm": "  db $01, $02, $03, $04, $05\n",
        },
    )
    assert lint_disabled["success"] is True, lint_disabled
    assert lint_disabled["errors"] == [], lint_disabled


def test_if_else_selected_org_with_body_after_endif_with_control(
    z3asm_path: pathlib.Path,
) -> None:
    # Example (`Dungeons/sky_pit_damage.asm:68-76` shape): org chosen by
    # if/else with shared body emitted after endif must keep the active
    # branch's contract and drop the inactive branch's contract.
    lint_live, _ = _run_lint(
        z3asm_path,
        "lorom\n"
        "!USE_ALT = 1\n"
        "if !USE_ALT\n"
        "  org $008200 ; @hook name=AltPit protected_size=4\n"
        "else\n"
        "  org $008240 ; @hook name=MainPit protected_size=1\n"
        "endif\n"
        "  JSL PitTarget\n"
        "  NOP\n"
        "org $009000\n"
        "PitTarget:\n"
        "  RTL\n",
    )
    assert lint_live["success"] is False, lint_live
    assert any(
        e.get("rule_id") == "hook-protected-size"
        and "AltPit" in e["message"]
        and "$008200" in e["message"]
        and "wrote 5 bytes" in e["message"]
        and "protected_size=4" in e["message"]
        for e in lint_live["errors"]
    ), lint_live
    assert not any(
        "MainPit" in e["message"] for e in lint_live["errors"]
    ), lint_live

    # Control: when the `if` branch is disabled (`if 0`), its stricter contract
    # does not attach to either pre-existing bytes at $008200 or the `else` body.
    lint_disabled, _ = _run_lint(
        z3asm_path,
        "lorom\n"
        "org $008200\n"
        "  fillbyte $00 : fill 16\n"
        "if 0\n"
        "  org $008200 ; @hook name=DeadAltPit protected_size=1\n"
        "else\n"
        "  org $008240 ; @hook name=LiveMainPit protected_size=6\n"
        "endif\n"
        "  JSL PitTarget\n"
        "  NOP\n"
        "org $009000\n"
        "PitTarget:\n"
        "  RTL\n",
    )
    assert lint_disabled["success"] is True, lint_disabled
    assert lint_disabled["errors"] == [], lint_disabled


def test_label_only_hook_keeps_contract_with_control(
    z3asm_path: pathlib.Path,
) -> None:
    # Example (`Sprites/Objects/minecart.asm:1728` shape): a label-only org
    # hook in a file with zero emitted bytes must still bind its ABI contract
    # (`expected_exit_m=16`) for callers.
    lint_live, _ = _run_lint_files(
        z3asm_path,
        {
            "main.asm": 'lorom\nincsrc "externs.asm"\nincsrc "caller.asm"\n',
            "externs.asm": (
                "org $0DFA68 ; @hook name=RebuildHUD_Keys expected_exit_m=16\n"
                "RebuildHUD_Keys:\n"
            ),
            "caller.asm": (
                "org $009000\n"
                "Caller:\n"
                "  SEP #$20\n"
                "  JSL RebuildHUD_Keys\n"
                "  LDA.b #$01\n"
                "  RTL\n"
            ),
        },
    )
    assert lint_live["success"] is False, lint_live
    assert any(
        "Immediate width mismatch" in e["message"]
        and "8-bit while M is 16-bit" in e["message"]
        for e in lint_live["errors"]
    ), lint_live

    # Control: the same label-only hook inside `if 0` (with another live org in
    # the same file so `externs.asm` is still scanned) must be dropped.
    lint_disabled, _ = _run_lint_files(
        z3asm_path,
        {
            "main.asm": 'lorom\nincsrc "externs.asm"\nincsrc "caller.asm"\n',
            "externs.asm": (
                "if 0\n"
                "org $0DFA68 ; @hook name=RebuildHUD_Keys expected_exit_m=16\n"
                "RebuildHUD_Keys:\n"
                "endif\n"
                "RebuildHUD_Keys = $0DFA68\n"
                "org $008500\n"
                "OtherExtern:\n"
            ),
            "caller.asm": (
                "org $009000\n"
                "Caller:\n"
                "  SEP #$20\n"
                "  JSL RebuildHUD_Keys\n"
                "  LDA.b #$01\n"
                "  RTL\n"
            ),
        },
    )
    assert lint_disabled["success"] is True, lint_disabled
    assert lint_disabled["errors"] == [], lint_disabled


def test_expression_org_hook_enforces_protected_size_with_control(
    z3asm_path: pathlib.Path,
) -> None:
    # Example: expression org (`!BASE_ADDR+(!STRIDE*2)` -> `$008106`) resolves
    # via pass-2 executed orgs and catches protected_size overflows.
    lint_live, _ = _run_lint(
        z3asm_path,
        "lorom\n"
        "!BASE_ADDR = $008100\n"
        "!STRIDE = $03\n"
        "org !BASE_ADDR+(!STRIDE*2) ; @hook name=ExprHook kind=data protected_size=2\n"
        "  db $11, $22, $33\n",
    )
    assert lint_live["success"] is False, lint_live
    assert any(
        e.get("rule_id") == "hook-protected-size"
        and "ExprHook" in e["message"]
        and "$008106" in e["message"]
        and "wrote 3 bytes" in e["message"]
        and "protected_size=2" in e["message"]
        for e in lint_live["errors"]
    ), lint_live

    # Control: expression org inside `if 0` over an earlier table produces no contract.
    lint_disabled, _ = _run_lint(
        z3asm_path,
        "lorom\n"
        "!BASE_ADDR = $008100\n"
        "!STRIDE = $03\n"
        "org $008100\n"
        "  fillbyte $00 : fill 16\n"
        "if 0\n"
        "org !BASE_ADDR+(!STRIDE*2) ; @hook name=DeadExprHook kind=data protected_size=1\n"
        "  db $11, $22\n"
        "endif\n",
    )
    assert lint_disabled["success"] is True, lint_disabled
    assert lint_disabled["errors"] == [], lint_disabled


def test_comment_above_org_incsrc_hook_enforces_protected_size_with_control(
    z3asm_path: pathlib.Path,
) -> None:
    # Comment-only `; @hook` above an `org` whose body is an `incsrc` must also
    # resolve from the executed org record, while an `if 0` control is dropped.
    lint_live, _ = _run_lint_files(
        z3asm_path,
        {
            "main.asm": 'lorom\nincsrc "hook.asm"\n',
            "hook.asm": (
                "; @hook name=AboveIncsrc kind=data protected_size=4\n"
                "org $008200\n"
                '  incsrc "body.asm"\n'
            ),
            "body.asm": "  db $01, $02, $03, $04, $05\n",
        },
    )
    assert lint_live["success"] is False, lint_live
    assert any(
        e.get("rule_id") == "hook-protected-size"
        and "AboveIncsrc" in e["message"]
        and "$008200" in e["message"]
        for e in lint_live["errors"]
    ), lint_live

    lint_disabled, _ = _run_lint_files(
        z3asm_path,
        {
            "main.asm": 'lorom\nincsrc "base.asm"\nincsrc "hook.asm"\n',
            "base.asm": "org $008200\n  fillbyte $00 : fill 16\n",
            "hook.asm": (
                "if 0\n"
                "; @hook name=DeadAboveIncsrc kind=data protected_size=4\n"
                "org $008200\n"
                '  incsrc "body.asm"\n'
                "endif\n"
                "org $008300\n"
                "  db $00\n"
            ),
            "body.asm": "  db $01, $02, $03, $04, $05\n",
        },
    )
    assert lint_disabled["success"] is True, lint_disabled
    assert lint_disabled["errors"] == [], lint_disabled


def test_if_else_live_else_branch_org_enforces_protected_size(
    z3asm_path: pathlib.Path,
) -> None:
    # Oracle's live shape (`Dungeons/sky_pit_damage.asm:68-72` with
    # `ENABLE_D5_GLACIA_CHUTES = 0`): the `else` org is the executed one and
    # its body follows `endif`. Only its contract may attach.
    lint_live, _ = _run_lint(
        z3asm_path,
        "lorom\n"
        "if 0\n"
        "  org $008200 ; @hook name=DeadIfPit kind=data protected_size=1\n"
        "else\n"
        "  org $008200 ; @hook name=LiveElsePit kind=data protected_size=2\n"
        "endif\n"
        "  db $01, $02, $03\n",
    )
    messages = [
        e["message"]
        for e in lint_live["errors"]
        if e.get("rule_id") == "hook-protected-size"
    ]
    assert any(
        "LiveElsePit" in m and "wrote 3 bytes" in m and "protected_size=2" in m
        for m in messages
    ), lint_live
    assert not any("DeadIfPit" in m for m in messages), lint_live
