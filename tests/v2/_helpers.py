"""Shared helpers for v2 decoder/cfg/ir tests."""
import pathlib
import sys

REPO = pathlib.Path(__file__).resolve().parent.parent.parent
if str(REPO / 'recompiler') not in sys.path:
    sys.path.insert(0, str(REPO / 'recompiler'))


def has_bus_access(src: str, bare_text: str) -> bool:
    """True if `bare_text` (a plain cpu_read*/cpu_write* call rendering) or its
    region-paced twin appears in `src`. Under SNESRECOMP_AOT_PACE (default on)
    block bodies route bus accesses through cpu_*_paced; prologue/epilogue and
    unpaced-fallback blocks keep the plain form. Addressing-shape assertions
    should accept either so they pin the address expression, not the pace."""
    if bare_text in src:
        return True
    for base in ('cpu_read8', 'cpu_read16', 'cpu_write8', 'cpu_write16'):
        if base + '(' in bare_text:
            paced = bare_text.replace(base + '(', base + '_paced(', 1)
            if paced in src:
                return True
            break
    return False


def make_lorom_bank0(blobs: dict) -> bytes:
    """Build a 32KB LoROM bank-0 image. `blobs` maps local PC ($8000+)
    to the bytes that should appear there. Padding is zero."""
    rom = bytearray(0x8000)
    for pc, blob in blobs.items():
        assert 0x8000 <= pc <= 0xFFFF, f"PC ${pc:04X} out of LoROM bank-0 range"
        off = pc - 0x8000
        end = off + len(blob)
        assert end <= 0x8000, f"blob at ${pc:04X} overruns bank end"
        rom[off:end] = blob
    return bytes(rom)
