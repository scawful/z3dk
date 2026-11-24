"""65816 instruction boundaries and relative branches in the static analyzer."""
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
from static_analyzer import RegisterState, StateTracker, get_operand_size


def test_all_operand_lengths_match_compiled_opcode_table(tmp_path):
    compiler = shutil.which("c++") or shutil.which("clang++") or shutil.which("g++")
    if not compiler:
        pytest.skip("C++ compiler needed for independent opcode table comparison")
    driver = tmp_path / "lengths.cc"
    driver.write_text(
        '#include "z3dk_core/opcode_table.h"\n'
        '#include <cstdio>\n'
        'int main() {\n'
        '  for (int m = 1; m <= 2; ++m)\n'
        '    for (int x = 1; x <= 2; ++x)\n'
        '      for (int op = 0; op < 256; ++op)\n'
        '        std::printf("%d\\n", z3dk::OperandSizeBytes(z3dk::GetOpcodeInfo(op).mode, m, x));\n'
        '}\n'
    )
    exe = tmp_path / "lengths.exe"
    subprocess.run([compiler, "-std=c++17", "-I", ROOT / "src", driver,
                    ROOT / "src/z3dk_core/opcode_table.cc", "-o", exe], check=True)
    reference = list(map(int, subprocess.check_output([exe]).splitlines()))
    actual = [get_operand_size(op, m, x) for m in (1, 2) for x in (1, 2) for op in range(256)]
    assert actual == reference


def test_unconditional_and_conditional_successors():
    for code, visited in (
        ("82 01 00 6B 6B", {0x8000, 0x8004}),
        ("82 FD FF", {0x8000}),
        ("80 01 6B 6B", {0x8000, 0x8003}),
        ("D0 01 6B 6B", {0x8000, 0x8002, 0x8003}),
    ):
        tracker = StateTracker(bytes.fromhex(code))
        tracker.analyze_from(0x8000, RegisterState())
        assert set(tracker.visited) == visited


def test_truncated_displacements_do_not_produce_edges():
    for code in ("82", "82 01", "80", "F0"):
        tracker = StateTracker(bytes.fromhex(code))
        tracker.analyze_from(0x8000, RegisterState())
        assert tracker.cross_refs == []


def test_room_flag_and_sprite_accesses_stay_on_instruction_boundaries():
    # LDY #$0100, STZ $0123, STA $0D00,Y, LDA [$00], CMP #$1234, RTL.
    code = bytes.fromhex("A0 00 01 9C 23 01 99 00 0D A7 00 C9 34 12 6B")
    tracker = StateTracker(code)
    tracker.analyze_from(0x8000, RegisterState(m_flag=False, x_flag=False))
    assert set(tracker.visited) == {0x8000 + i for i in (0, 3, 6, 9, 11, 14)}
