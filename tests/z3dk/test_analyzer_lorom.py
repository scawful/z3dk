"""Verify that the analyzer reads the same expanded LoROM bytes as the assembler."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from static_analyzer import RegisterState, StateTracker, pc_to_snes, snes_to_pc


def test_lorom_mapping_and_roundtrip():
    for bank in range(128):
        for offset in (0, 0x7FFF):
            pc = bank * 0x8000 + offset
            assert snes_to_pc(pc_to_snes(pc)) == pc
    assert snes_to_pc(0x69E000) == snes_to_pc(0xE9E000) == 0x34E000
    assert snes_to_pc(0x690000) == snes_to_pc(0x698000) == 0x348000
    for address in (-1, 0x1000000, 0x020001, 0x7EF320, 0x7F8000, 0xF07000):
        assert snes_to_pc(address) == -1
    for pc in (-1, 0x400000):
        assert pc_to_snes(pc) == -1


def test_traces_real_instructions_in_expanded_bank():
    image = bytearray(0x34E003)
    image[0x34E000:] = bytes.fromhex("C2 20 6B")  # REP #$20 / RTL
    for address in (0x69E000, 0xE9E000):
        tracker = StateTracker(image)
        tracker.analyze_from(address, RegisterState(m_flag=True))
        assert tracker.visited[address + 2].m_flag is False
