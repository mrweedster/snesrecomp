"""Bus-transfer decomposition of the static cost model (snes_cycles):
instr_static_cycles == fetch_bytes + data_transfers + internal_cycles.
This is the identity the bus-exact AOT master charge (SNESRECOMP_AOT_PACE,
emit_function._block_bus_split / _pi_bus) leans on: the emitter prices
fetch bytes at code-region speed and internal cycles at 6, while the data/
stack transfers ride the region-paced accessors — so the sum must equal the
same static_cycles the aggregate `cycles * code_speed` used, term by term.

Ground truth fitted against the LLE bus dump (interp_bridge.c
SNESRECOMP_BUS_TRACE, bus_full.txt): per-opcode fetch/transfer/internal
counts as `cyc` / `xfers` / (cyc - xfers). Notably MVN per-byte = 7 cycles
= 3 operand re-fetch + 1 rd + 1 wr + 2 internal (the length-blind
_BLOCK_MOVE_OPS shortcut used to return 3 — dump $809EB7 proved 2)."""
import pytest

import snes65816 as s65816
from snes_cycles import (
    bus_data_transfers, bus_internal_cycles, instr_static_cycles,
)


# Dump-fitted per-opcode expectations: opcode -> (rd+wr transfers, internal).
# (op, xfers, cyc) triples from bus_full.txt; internal = cyc - xfers.
_DUMP_FITTED = [
    (0x78, 0, 1),   # SEI   cyc 2, xfers 1 (fetch)          -> internal 1
    (0xca, 0, 1),   # DEX   cyc 2, xfers 1                  -> internal 1
    (0xa9, 0, 0),   # LDA # cyc 2, xfers 2 (fetch only)     -> internal 0
    (0xad, 1, 0),   # LDA abs cyc 4, xfers 3                -> internal 0
    (0x8d, 1, 0),   # STA abs cyc 4, xfers 3                -> internal 0
    (0x9c, 1, 0),   # STZ long cyc 4, xfers 3               -> internal 0
    (0x9d, 1, 1),   # STA abs,X cyc 5, xfers 4              -> internal 1
    (0xcf, 1, 0),   # CMP long cyc 5, xfers 4               -> internal 0
    (0x7f, 1, 0),   # ADC long cyc 5, xfers 4               -> internal 0
    (0x20, 2, 1),   # JSR   cyc 6, xfers 5 (1 fetch + 2 wr) -> internal 1
    (0x60, 2, 3),   # RTS   cyc 6, xfers 3 (1 fetch + 2 rd) -> internal 3
    (0x6b, 3, 2),   # RTL   cyc 6, xfers 4 (1 fetch + 3 rd) -> internal 2
    (0xf0, 0, 0),   # BEQ nt cyc 2, xfers 2 (folds the taken +1)
    (0x18, 0, 1),   # CLC   cyc 2, xfers 1                  -> internal 1
    (0x54, 2, 2),   # MVN   cyc 7, xfers 5 (3 fetch + rd + wr) -> internal 2
]


@pytest.mark.parametrize('op,rdwr,internal', _DUMP_FITTED)
def test_dump_fitted_transfer_and_internal_counts(op, rdwr, internal):
    length = 3 if op == 0x54 else None
    xfers = bus_data_transfers(op, 1, 1)
    if length is None:
        info = s65816.opcode_table()[op]
        ln = info[2]
        length = ln(1, 1) if callable(ln) else ln
    assert xfers is not None
    assert xfers[0] + xfers[1] == rdwr, f'op ${op:02X} transfers'
    it = bus_internal_cycles(op, length, 1, 1)
    assert it == internal, f'op ${op:02X} internal {it} != {internal}'


def test_blockmove_per_byte_decomposition():
    """MVN repeated byte: 7 cycles = 3 operand re-fetch + rd + wr + 2 internal.
    The old length-blind blockmove special case returned internal=3 and
    silently mis-priced every MVN byte in the AOT master timeline."""
    it = bus_internal_cycles(0x54, 3, 1, 1)
    assert it == 2
    xf = bus_data_transfers(0x54, 1, 1)
    assert xf[0] + xf[1] == 2
    static = instr_static_cycles(0x54, 1, 1)
    assert static == 3 + 2 + it


def test_full_table_invariant_cycles_equals_fetch_plus_transfers_plus_internal():
    """For every decodable opcode and every (m,x) width state:
    static == length + rd + wr + internal. A None from bus_data_transfers /
    bus_internal_cycles marks an insn the emitter falls back to the legacy
    aggregate for (BRK/COP and the two modes the dump never reached); those
    are enumerated explicitly so a NEW None cannot sneak in unreviewed."""
    table = s65816.opcode_table()
    known_none = {0x00, 0x02, 0xB4, 0xF2}   # BRK, COP, (dp),Y-short?, SBC — dump-unconfirmed
    for op in range(256):
        info = table.get(op)
        if info is None:
            continue
        _mnem, _mode, length = info
        for m, x in ((1, 1), (0, 1), (1, 0), (0, 0)):
            ln = length(m, x) if callable(length) else length
            xf = bus_data_transfers(op, m, x)
            it = bus_internal_cycles(op, ln, m, x)
            if op in known_none:
                assert xf is None and it is None, f'op ${op:02X} unexpectedly None'
                continue
            assert xf is not None and it is not None, f'op ${op:02X} m={m} x={x}'
            assert it >= 0
            static = instr_static_cycles(op, m, x)
            assert static == ln + xf[0] + xf[1] + it, (
                f'op ${op:02X} m={m} x={x}: static {static} != '
                f'len {ln} + rdwr {xf} + internal {it}')
