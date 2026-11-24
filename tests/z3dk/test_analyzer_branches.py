"""65816 relative branch control flow in the static analyzer."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from static_analyzer import RegisterState, StateTracker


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
