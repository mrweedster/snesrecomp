"""Axis-2 step C: the v2 emitter charges each block's static 65816 CPU
cycles through the shared cost model (recompiler/snes_cycles.py). Since the
insn-granularity deadline work the default shape is a PER-INSTRUCTION charge
(each insn's instr_static_cycles slice, so the between-insn deadline polls
see accurate timestamps); the sums per block equal the old aggregate constant
exactly. Since the bus-pace work (2018-11-05 plan §6a) the default MASTER
shape is bus-exact: fetch bytes at code-region speed + internal*6, with the
data/stack/pointer transfers riding the paced accessors. SNESRECOMP_AOT_INSN_
DEADLINE=0 restores the per-block aggregate charge; SNESRECOMP_AOT_PACE=0
restores the legacy `cycles * code_speed` master shape with unpaced accesses.
Guards the cost-model -> emitter wiring in all shapes."""
import re

import pytest

from _helpers import make_lorom_bank0  # noqa: E402
from v2.emit_function import emit_function  # noqa: E402


@pytest.fixture(autouse=True)
def _insn_deadline_default(monkeypatch):
    """Pin the documented default so expectations don't follow an ambient
    SNESRECOMP_AOT_INSN_DEADLINE; the split-vs-legacy test flips it locally."""
    monkeypatch.setenv('SNESRECOMP_AOT_INSN_DEADLINE', '1')


@pytest.fixture(autouse=True)
def _bus_pace_default(monkeypatch):
    """Pin the documented default (SNESRECOMP_AOT_PACE=1, bus-exact master);
    the legacy-shape tests flip it locally."""
    monkeypatch.setenv('SNESRECOMP_AOT_PACE', '1')


# A standalone per-block static charge: `    cpu->cycles += N;` on its own
# line (the dynamic charges are `if (...) cpu->cycles += 1; /* ... */`).
_STATIC_CHARGE = re.compile(r'^\s*cpu->cycles \+= (\d+);\s*$', re.M)


def test_linear_block_charges_static_cycles():
    # LDA #$05 (2) ; STA $00 (dp, 3) ; RTS (6) -> one block, 11 static cycles
    # (plus a runtime D.l!=0 dynamic charge for the dp store).
    rom = make_lorom_bank0({0x8000: bytes([0xA9, 0x05, 0x85, 0x00, 0x60])})
    src = emit_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=1)
    charges = _STATIC_CHARGE.findall(src)
    assert charges == ['2', '3', '6'], \
        f'expected per-insn static charges 2+3+6=11, got {charges}'
    # dp dynamic present (Axis-5 reworded it to also charge master clocks).
    assert "if (cpu->D & 0xFF) { cpu->cycles += 1;" in src
    # Bus-paced (default): the master half of each insn splits into fetch
    # bytes at the code-region speed + internal*6; the STA's data byte and
    # the RTS's two pull bytes ride the paced accessors (LDA# 2f/0i,
    # STA dp 2f/0i + paced write, RTS 1f/3i + 2 paced pulls). The same
    # bank-0 body can execute through its FastROM bank-80 mirror.
    _spd = "((g_memsel && (cpu->PB & 0x80)) ? 6 : 8)"
    found = re.findall(r'cpu->master_cycles \+= [^;{]+;', src)
    assert found == [f"cpu->master_cycles += 2 * {_spd};",
                     f"cpu->master_cycles += ((g_memsel && (cpu->PB & 0x80)) ? 6 : 8);",
                     f"cpu->master_cycles += 2 * {_spd};",
                     f"cpu->master_cycles += 1 * {_spd} + 18;"], src
    assert 'cpu_write8_paced(cpu, 0x00, (uint16)(cpu->D + 0x0000)' in src
    assert src.count('cpu_read8_paced(cpu, 0x00, cpu->S)') == 2
    first_charge = min(src.index(f"cpu->cycles += {k};") for k in charges)
    assert src.index(
        "cpu->coprocessor_master_cycles = cpu->master_cycles;"
    ) < first_charge, src


def test_legacy_pace_off_keeps_aggregate_master_shape(monkeypatch):
    """SNESRECOMP_AOT_PACE=0: master = cycles * code speed, unpaced accesses
    (the pre-bus-pace shape)."""
    monkeypatch.setenv('SNESRECOMP_AOT_PACE', '0')
    rom = make_lorom_bank0({0x8000: bytes([0xA9, 0x05, 0x85, 0x00, 0x60])})
    src = emit_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=1)
    _spd = "((g_memsel && (cpu->PB & 0x80)) ? 6 : 8)"
    for k in ('2', '3', '6'):
        assert (f"cpu->master_cycles += {k} * {_spd};") in src, src
    assert 'cpu_write8(cpu, 0x00, (uint16)(cpu->D + 0x0000)' in src
    assert '_paced(' not in src


def test_width_widens_static_charge():
    # 16-bit (REP #$30) LDA #$1234 (3) ; RTS (6) -> 9. The native REP itself
    # (CLC/XCE/REP) live in the entry block; assert the 16-bit LDA path adds
    # the m=0 cycle (base 2 + 1). We check the total contains a charge whose
    # value reflects 16-bit accounting (>= the 8-bit equivalent).
    rom8 = make_lorom_bank0({0x8000: bytes([0xA9, 0x05, 0x60])})            # LDA# 8b ; RTS
    rom16 = make_lorom_bank0({0x8000: bytes([0xC2, 0x20, 0xA9, 0x34, 0x12, 0x60])})  # REP#$20; LDA#16b; RTS
    s8 = emit_function(rom8, bank=0, start=0x8000, entry_m=1, entry_x=1)
    s16 = emit_function(rom16, bank=0, start=0x8000, entry_m=1, entry_x=1)
    c8 = sum(int(x) for x in re.findall(r'cpu->cycles \+= (\d+);', s8))
    c16 = sum(int(x) for x in re.findall(r'cpu->cycles \+= (\d+);', s16))
    # 8b: LDA# 2 + RTS 6 = 8. 16b: REP 3 + LDA#(2+1) + RTS 6 = 12.
    assert c8 == 8, f'8-bit total {c8} != 8'
    assert c16 == 12, f'16-bit total {c16} != 12 (m=0 LDA should add 1)'


def test_dp_dynamic_charge_emitted():
    # LDA $00 (DP mode) ; RTS — the D.l!=0 charge is runtime-conditional.
    rom = make_lorom_bank0({0x8000: bytes([0xA5, 0x00, 0x60])})
    src = emit_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=1)
    # The runtime D.l!=0 charge bumps both cycles and the region-weighted master.
    assert "if (cpu->D & 0xFF) { cpu->cycles += 1; cpu->master_cycles += ((g_memsel && (cpu->PB & 0x80)) ? 6 : 8); }" in src, src


def test_abs_x_page_cross_dynamic_charge_emitted():
    # LDA $1234,X (read) ; RTS — page-cross charge uses the static base $1234.
    rom = make_lorom_bank0({0x8000: bytes([0xBD, 0x34, 0x12, 0x60])})
    src = emit_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=1)
    assert "0x1234 & 0xFF00" in src and "+ cpu->X) & 0xFF00)" in src, src
    assert "/* abs,X read page-cross */" in src


def test_taken_branch_charges_one_cycle():
    # BNE fork — the taken edge must add +1 cycle (block const = not-taken base).
    rom = make_lorom_bank0({0x8000: bytes([
        0xD0, 0x02,  # BNE $8004
        0xEA, 0x60,  # NOP; RTS
        0xEA, 0x60,  # NOP; RTS (taken)
    ])})
    src = emit_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=1)
    # Taken edge: +1 CPU cycle plus its region-weighted master charge, then goto.
    assert re.search(
        r'if \(.*\) \{ cpu->cycles \+= 1; cpu->master_cycles \+= [^;]+; goto ', src), src


def test_wide_index_read_folds_penalty_without_dynamic_double_count():
    rom = make_lorom_bank0({0x8000: bytes([0xBD,0x34,0x12,0x60])})
    src = emit_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=0)
    assert _STATIC_CHARGE.findall(src) == ['5', '6']  # LDA 5 ; RTS 6
    assert 'page-cross' not in src


def test_store_abs_x_has_no_page_cross_charge():
    # STA $1234,X (store) — stores pay a fixed cost (in the base), no cross add.
    rom = make_lorom_bank0({0x8000: bytes([0x9D, 0x34, 0x12, 0x60])})
    src = emit_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=1)
    assert "page-cross" not in src, src


def test_every_block_with_insns_is_charged():
    # BCS fork -> three blocks (entry, fall-through, taken), each non-empty,
    # so each must carry a cpu->cycles charge.
    rom = make_lorom_bank0({0x8000: bytes([
        0xB0, 0x02,  # BCS $8004
        0xEA, 0x60,  # NOP; RTS (fall-through)
        0xEA, 0x60,  # NOP; RTS (taken)
    ])})
    src = emit_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=1)
    charges = re.findall(r'cpu->cycles \+= (\d+);', src)
    assert len(charges) >= 3, f'expected a charge per block (>=3), got {charges}'


def test_aggregate_prologue_split_under_pace(monkeypatch):
    """SNESRECOMP_AOT_INSN_DEADLINE=0 + default pace: the block prologue
    charges the aggregate CPU cycles plus the bus-exact master split
    (fetch*code_speed + internal*6); the data/stack transfers still ride
    the paced accesses. LDA #$05 (2f/0i) ; STA $00 (2f/0i + data byte) ;
    RTS (1f/3i + 2 pull bytes) = 11 CPU cycles, fetch=5, internal=3."""
    monkeypatch.setenv('SNESRECOMP_AOT_INSN_DEADLINE', '0')
    rom = make_lorom_bank0({0x8000: bytes([0xA9, 0x05, 0x85, 0x00, 0x60])})
    src = emit_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=1)
    _spd = "((g_memsel && (cpu->PB & 0x80)) ? 6 : 8)"
    assert 'cpu->cycles += 11;' in src, src
    assert f'cpu->master_cycles += 5 * {_spd} + 18;' in src, src
    assert 'cpu_write8_paced(cpu, 0x00, (uint16)(cpu->D + 0x0000)' in src
    assert src.count('cpu_read8_paced(cpu, 0x00, cpu->S)') == 2
    # Full-legacy shape needs BOTH gates off.
    monkeypatch.setenv('SNESRECOMP_AOT_PACE', '0')
    legacy = emit_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=1)
    assert f'cpu->master_cycles += 11 * {_spd};' in legacy, legacy
    assert '_paced(' not in legacy


def test_insn_deadline_split_preserves_totals_and_adds_unwind_sites(monkeypatch):
    """The default per-insn split must (a) sum to exactly the legacy aggregate
    per block, (b) add insn-granularity deadline unwind sites between insns,
    and (c) restore the legacy shape under SNESRECOMP_AOT_INSN_DEADLINE=0."""
    rom = make_lorom_bank0({0x8000: bytes([0xA9, 0x05, 0x85, 0x00, 0x60])})
    src = emit_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=1)
    monkeypatch.setenv('SNESRECOMP_AOT_INSN_DEADLINE', '0')
    legacy = emit_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=1)
    # Legacy: one aggregate charge per block, no per-insn unwind sites.
    assert _STATIC_CHARGE.findall(legacy) == ['11'], legacy
    assert 'insn-granularity deadline unwind' not in legacy
    # Default: split per insn; the CPU-cycle total is term-sum invariant
    # (same cost model, split not changed). The master shape differs by
    # design: per-insn bus split (fetch*speed + internal*6) vs the aggregate
    # prologue's single bus split — both price the same transfers.
    assert sum(map(int, _STATIC_CHARGE.findall(src))) == \
        sum(map(int, _STATIC_CHARGE.findall(legacy)))
    _mas = r'cpu->master_cycles \+= (\d+) \* [^;{]+?(?: \+ (\d+))?;'
    # (the D.l dynamic sits in the block body before the STA's charge line)
    assert [(int(a), int(b or 0))
            for a, b in re.findall(_mas, src)] == [(2, 0), (2, 0), (1, 18)]
    assert [(int(a), int(b or 0))
            for a, b in re.findall(_mas, legacy)] == [(5, 18)]
    # One unwind site per non-terminating insn, resuming at the NEXT
    # un-executed insn (never past one whose charge was skipped).
    sites = re.findall(r'insn-granularity deadline unwind -> (0x[0-9A-F]{6})',
                       src)
    assert sites == ['0x008002', '0x008004'], sites
