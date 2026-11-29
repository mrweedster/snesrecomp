#include "joypad.h"
#include "snes.h"
#include "saveload.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * All multitap state lives here rather than in `struct Snes`, for two reasons:
 * snes_saveload serialises raw struct tails whose layout is frozen, and the
 * runner already treats the machine as a singleton (g_snes, g_ppu, g_dma).
 * The savestate carries this as its own versioned chunk instead.
 */
typedef struct SnesJoypads {
    uint16_t pad[SNES_MAX_PLAYERS];       /* live 12-bit button state */
    uint8_t  connected[SNES_MAX_PLAYERS];
    uint8_t  tap[SNES_CONTROLLER_PORTS];  /* multitap present on this port */
    uint8_t  iobit[SNES_CONTROLLER_PORTS];/* $4201 bit 6 / bit 7 */
    uint16_t latched[SNES_MAX_PLAYERS];
    /* Shift counters. A standard controller ignores IOBit and uses bank 0
     * only; a tap keeps one counter per bank, so switching banks mid-frame
     * resumes that bank where it left off rather than restarting. */
    uint8_t  index[SNES_CONTROLLER_PORTS][2];
    uint16_t auto_word[4];                /* $4218, $421A, $421C, $421E */
    uint8_t  auto_valid;
} SnesJoypads;

static SnesJoypads g_jp;

/* ── poll observer (this branch only: feat/joypad-poll-probe) ────────────
 *
 * One question, answered with counts instead of with a reading of the
 * disassembly: does the running title clock port 2 at all, and through
 * which door? Every counter here sits on a function that only a guest
 * access (or the core's own automatic latch, counted separately) can call,
 * and every guest route to those functions goes through snes_readReg /
 * snes_writeReg — static-recomp code reaches them through
 * recomp_read_internal_reg / recomp_write_internal_reg, which dispatch to
 * the same two (runner/src/recomp_hw.c). So:
 *
 *   ser[0]      $4016 reads — port 1's serial line pair
 *   ser[1]      $4017 reads — port 2's serial line pair
 *   auto[n]     $4218-$421f reads, the automatic-read latch. n = line*2 +
 *               port, so auto[1] and auto[3] are port 2's Data1/Data2.
 *               Both bytes of a pair land in the same slot.
 *   latch_w     latch taken from a $4016 write (the strobe a poll loop does
 *               every frame — its count is what makes a zero on ser[1]
 *               mean "polled port 1 only" rather than "never polled at all")
 *   latch_core  joypad_auto_read(): the core latched because INIDISP bit 0
 *               asked for an automatic read
 *   iob_w       $4201 writes, split by whether each port's IOBit bit was set
 *   iob_r       $4213 reads (RDIO readback of those two bits)
 *
 * Nothing here changes what the guest sees; the counters observe only, and
 * the cost when unarmed is one branch on a static. Armed with
 * SNESRECOMP_JOY_POLL=1, log to SNESRECOMP_JOY_POLL_LOG (default
 * joypoll.log). Each kind reports once when it is first seen, with the
 * frame and the recompiled function that made the access, and the totals
 * go out at exit — the zero totals included, because on this question a
 * zero is the answer that matters and a log that prints only non-zero
 * counters cannot say "never".
 */
static long s_poll_ser[SNES_CONTROLLER_PORTS];
static long s_poll_auto[4];
static long s_poll_latch_w, s_poll_latch_core, s_poll_iob_r;
static long s_poll_iob_w[SNES_CONTROLLER_PORTS];
static int  s_poll_seen_first[10];  /* 0-1 ser, 2-5 auto, 6 latch, 7 core
                                       latch, 8 IOBit write, 9 RDIO read */
static FILE *s_poll_log;
static int   s_poll_state = -2;     /* -2 not yet asked, -1 off, 1 armed */

static void poll_dump_totals(void);

static const char *poll_caller(void)
{
    extern const char *g_last_recomp_func;
    return (g_last_recomp_func && g_last_recomp_func[0])
               ? g_last_recomp_func : "(interpreter or boot)";
}

static int poll_armed(void)
{
    if (s_poll_state != -2)
        return s_poll_state;
    {
        const char *e = getenv("SNESRECOMP_JOY_POLL");
        s_poll_state = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    if (s_poll_state > 0) {
        const char *lp = getenv("SNESRECOMP_JOY_POLL_LOG");
        s_poll_log = fopen(lp && lp[0] ? lp : "joypoll.log", "w");
        if (!s_poll_log) {
            s_poll_state = -1;
            return -1;
        }
        fprintf(s_poll_log,
                "[joypoll] armed at f%d; taps configured port1=%d port2=%d, "
                "seats=%d\n",
                snes_frame_counter, g_jp.tap[0], g_jp.tap[1],
                joypad_player_count());
        fflush(s_poll_log);
        atexit(poll_dump_totals);
    }
    return s_poll_state;
}

static void poll_note(int kind, const char *what)
{
    if (s_poll_seen_first[kind])
        return;
    s_poll_seen_first[kind] = 1;
    fprintf(s_poll_log, "[joypoll] f%d first %s from %s\n",
            snes_frame_counter, what, poll_caller());
    fflush(s_poll_log);
}

static void poll_dump_totals(void)
{
    int p;
    if (!s_poll_log)
        return;
    fprintf(s_poll_log, "[joypoll] totals at exit (f%d):\n", snes_frame_counter);
    for (p = 0; p < SNES_CONTROLLER_PORTS; p++)
        fprintf(s_poll_log, "[joypoll]   $401%c reads  port %d serial      %8ld\n",
                '6' + p, p + 1, s_poll_ser[p]);
    for (p = 0; p < 4; p++)
        fprintf(s_poll_log, "[joypoll]   $%04x reads  port %d %s        %8ld\n",
                0x4218 + p * 2, (p & 1) ? 2 : 1,
                (p & 2) ? "Data2" : "Data1", s_poll_auto[p]);
    fprintf(s_poll_log, "[joypoll]   $4016 write latches              %8ld\n",
            s_poll_latch_w);
    fprintf(s_poll_log, "[joypoll]   core automatic latches           %8ld\n",
            s_poll_latch_core);
    for (p = 0; p < SNES_CONTROLLER_PORTS; p++)
        fprintf(s_poll_log, "[joypoll]   $4201 writes port %d IOBit set  %8ld\n",
                p + 1, s_poll_iob_w[p]);
    fprintf(s_poll_log, "[joypoll]   $4213 reads                    %8ld\n",
            s_poll_iob_r);
    fflush(s_poll_log);
}

void joypad_reset_state(void)
{
    uint8_t tap0 = g_jp.tap[0];
    uint8_t tap1 = g_jp.tap[1];
    int i;

    memset(&g_jp, 0, sizeof(g_jp));
    /* Port configuration is host setup, not guest state: a reset unplugs
     * nothing. */
    g_jp.tap[0] = tap0;
    g_jp.tap[1] = tap1;
    for (i = 0; i < joypad_player_count(); i++)
        g_jp.connected[i] = 1;
}

/* ── seat mapping ────────────────────────────────────────────────────── */

int joypad_player_count(void)
{
    if (g_jp.tap[0] && g_jp.tap[1])
        return 8;
    if (g_jp.tap[0] || g_jp.tap[1])
        return 5;
    return 2;
}

/*
 * Logical pad reported on `line` (0 = Data1, 1 = Data2) of `port`, for the
 * currently selected bank. Returns -1 when nothing drives that line.
 */
static int seat_for(unsigned port, int line)
{
    int bank;

    if (port >= SNES_CONTROLLER_PORTS)
        return -1;

    if (!g_jp.tap[port]) {
        /* A standard controller drives Data1 only. */
        if (line != 0)
            return -1;
        if (g_jp.tap[0] && port == 1)
            return 4;          /* tap on port 1 -> lone pad on port 2 is seat 4 */
        if (g_jp.tap[1] && port == 0)
            return 0;          /* tap on port 2 -> lone pad on port 1 is seat 0 */
        return (int)port;      /* no taps at all */
    }

    /* IOBit 1 selects the tap's first pad pair, IOBit 0 the second. */
    bank = g_jp.iobit[port] ? 0 : 1;
    {
        int slot = bank * 2 + line;      /* 0..3 within this tap */
        int base;
        if (port == 0)
            base = 0;                    /* tap on port 1 always owns 0..3 */
        else
            base = g_jp.tap[0] ? 4 : 1;  /* dual tap -> 4..7, else 1..4 */
        return base + slot;
    }
}

/* Which shift counter a port's reads advance right now. */
static int bank_for(unsigned port)
{
    if (!g_jp.tap[port])
        return 0;
    return g_jp.iobit[port] ? 0 : 1;
}

/* ── host input ──────────────────────────────────────────────────────── */

void joypad_set_pad(int slot, uint16_t buttons)
{
    if (slot < 0 || slot >= SNES_MAX_PLAYERS)
        return;
    g_jp.pad[slot] = buttons & 0x0fffu;
}

uint16_t joypad_get_pad(int slot)
{
    if (slot < 0 || slot >= SNES_MAX_PLAYERS)
        return 0;
    return g_jp.pad[slot];
}

void joypad_set_connected(int slot, int connected)
{
    if (slot < 0 || slot >= SNES_MAX_PLAYERS)
        return;
    g_jp.connected[slot] = connected ? 1u : 0u;
}

int joypad_get_connected(int slot)
{
    if (slot < 0 || slot >= SNES_MAX_PLAYERS)
        return 0;
    return g_jp.connected[slot] ? 1 : 0;
}

void joypad_set_multitap(int port, int enabled)
{
    int i;

    if (port < 0 || port >= SNES_CONTROLLER_PORTS)
        return;
    if (g_jp.tap[port] == (enabled ? 1u : 0u))
        return;
    g_jp.tap[port] = enabled ? 1u : 0u;

    /* Seats that only exist because of this tap have never been plugged in
     * as far as `connected` is concerned, and an unplugged seat reports 0 on
     * the 17th bit — so a game that enables a tap after boot would find every
     * new slot empty. Occupied is the useful default; a game that wants an
     * empty slot says so with joypad_set_connected AFTER configuring ports,
     * which is the order docs/MULTITAP.md documents. */
    for (i = 0; i < joypad_player_count(); i++)
        g_jp.connected[i] = 1;
}

int joypad_get_multitap(int port)
{
    if (port < 0 || port >= SNES_CONTROLLER_PORTS)
        return 0;
    return g_jp.tap[port] ? 1 : 0;
}

/* ── $4201 / $4213 ───────────────────────────────────────────────────── */

void joypad_write_iobit(Snes *snes, uint8_t wrio)
{
    (void)snes;
    g_jp.iobit[0] = (wrio & 0x40u) ? 1u : 0u;
    g_jp.iobit[1] = (wrio & 0x80u) ? 1u : 0u;
    if (poll_armed() > 0) {
        unsigned p;
        for (p = 0; p < SNES_CONTROLLER_PORTS; p++) {
            if (!g_jp.iobit[p])
                continue;
            s_poll_iob_w[p]++;
            poll_note(8, "$4201 write setting an IOBit line");
        }
    }
}

uint8_t joypad_read_iobit(void)
{
    if (poll_armed() > 0) {
        s_poll_iob_r++;
        poll_note(9, "$4213 read (RDIO readback)");
    }
    return (uint8_t)((g_jp.iobit[0] ? 0x40u : 0u) |
                     (g_jp.iobit[1] ? 0x80u : 0u));
}

/* ── latch / strobe ──────────────────────────────────────────────────── */

static void joypad_latch(Snes *snes)
{
    int i;

    /*
     * Seat authority. With no multitap the two-pad fields the rest of the
     * runtime already writes (RtlRunFrame -> input1/input2_currentState) stay
     * authoritative, so nothing about the existing two-player path changes
     * and a caller that pokes those fields directly still works.
     *
     * With a tap the seat numbering no longer lines up with the physical
     * ports at all — a tap on port 2 makes seat 1 the tap's FIRST pad, not
     * the port-2 controller — so pad[] set through joypad_set_pad is the
     * only authority.
     */
    if (snes && !g_jp.tap[0] && !g_jp.tap[1]) {
        g_jp.pad[0] = (uint16_t)(snes->input1_currentState & 0x0fffu);
        g_jp.pad[1] = (uint16_t)(snes->input2_currentState & 0x0fffu);
    }

    for (i = 0; i < SNES_MAX_PLAYERS; i++)
        g_jp.latched[i] = g_jp.pad[i];
    memset(g_jp.index, 0, sizeof(g_jp.index));

    if (snes) {
        snes->joypad1Latched = g_jp.latched[0];
        snes->joypad2Latched = g_jp.latched[1];
        snes->joypad1Index = 0;
        snes->joypad2Index = 0;
    }
}

void joypad_write_strobe(Snes *snes, uint8_t value)
{
    int next = (value & 1u) != 0;

    if (!snes)
        return;
    if (next || snes->joypadStrobe) {
        if (poll_armed() > 0) {
            s_poll_latch_w++;
            poll_note(6, "joypad latch from a $4016 write");
        }
        joypad_latch(snes);
    }
    snes->joypadStrobe = next ? true : false;
}

/* ── serial reads ────────────────────────────────────────────────────── */

/*
 * Live (unlatched) state of a seat, following the same authority rule as
 * joypad_latch: with no tap the two fields the rest of the runtime writes
 * stay authoritative, so a caller that pokes input1/input2_currentState
 * between a strobe and a read still sees its own value — which is what the
 * hardware does and what tests/joypad/manual_joypad_test.c pins.
 */
static uint16_t live_pad(Snes *snes, int seat)
{
    if (snes && !g_jp.tap[0] && !g_jp.tap[1]) {
        if (seat == 0) return (uint16_t)(snes->input1_currentState & 0x0fffu);
        if (seat == 1) return (uint16_t)(snes->input2_currentState & 0x0fffu);
    }
    return g_jp.pad[seat];
}

/*
 * One data line of a port at shift position `idx`. Pure: the caller owns the
 * counter, because a single read clocks BOTH lines and must sample them at
 * the same position — advancing inside here would hand Data2 the bit after
 * Data1's.
 */
static uint8_t read_line(Snes *snes, unsigned port, int line, uint8_t idx)
{
    int seat = seat_for(port, line);

    if (seat < 0)
        return 0; /* nothing drives Data2 of a port with no tap */

    if (snes->joypadStrobe) {
        /* While the latch is held the tap identifies itself: 0 on Data1 and
         * 1 on Data2, so the documented eight-read detection sees $FF. A
         * plain pad keeps reporting its live first button. */
        if (g_jp.tap[port])
            return line == 0 ? 0u : 1u;
        return (uint8_t)(live_pad(snes, seat) & 1u);
    }

    if (idx < 16)
        return (uint8_t)((g_jp.latched[seat] >> idx) & 1u);
    if (idx == 16 && g_jp.tap[port])
        return g_jp.connected[seat] ? 1u : 0u; /* 17th bit: seat occupied */
    return 1u;
}

uint8_t joypad_read_port(Snes *snes, unsigned port)
{
    int bank;
    uint8_t idx;
    uint8_t d0, d1;

    if (!snes || port >= SNES_CONTROLLER_PORTS)
        return 1;

    if (poll_armed() > 0) {
        s_poll_ser[port]++;
        poll_note((int)port, port ? "$4017 read (port 2 serial)"
                                  : "$4016 read (port 1 serial)");
    }

    bank = bank_for(port);
    idx = g_jp.index[port][bank];
    d0 = read_line(snes, port, 0, idx);
    d1 = read_line(snes, port, 1, idx);

    if (!snes->joypadStrobe) {
        if (idx < 0xffu)
            g_jp.index[port][bank] = (uint8_t)(idx + 1u);
        if (!g_jp.tap[port]) {
            /* Keep the legacy per-port fields the savestate carries in step. */
            uint8_t *legacy = port ? &snes->joypad2Index : &snes->joypad1Index;
            if (*legacy < 16)
                (*legacy)++;
        }
    }
    return (uint8_t)(d0 | (d1 << 1));
}

/* Legacy single-line entry point. Retained because tests/joypad and any
 * out-of-tree caller still speak it; it is joypad_read_port's Data1. */
uint8_t joypad_read_serial(Snes *snes, unsigned port)
{
    return (uint8_t)(joypad_read_port(snes, port) & 1u);
}

/* ── automatic read ──────────────────────────────────────────────────── */

uint16_t joypad_auto_read_word(uint16_t state)
{
    uint16_t word = 0;
    int i;
    for (i = 0; i < 16; i++, state >>= 1)
        word = (uint16_t)(word * 2u + (state & 1u));
    return word;
}

uint8_t joypad_auto_read_reg(uint16_t state, unsigned reg)
{
    uint16_t word = joypad_auto_read_word(state);
    return (uint8_t)((reg & 1u) ? (word >> 8) : (word & 0xffu));
}

void joypad_auto_read(Snes *snes)
{
    int port;

    if (!snes)
        return;
    if (poll_armed() > 0) {
        s_poll_latch_core++;
        poll_note(7, "core automatic latch (INIDISP bit 0)");
    }
    /* The automatic read performs its own latch and sixteen clocks. */
    joypad_latch(snes);

    for (port = 0; port < SNES_CONTROLLER_PORTS; port++) {
        int line;
        for (line = 0; line < 2; line++) {
            int seat = seat_for((unsigned)port, line);
            /* $4218 = port1 Data1, $421A = port2 Data1,
             * $421C = port1 Data2, $421E = port2 Data2. */
            int slot = line * 2 + port;
            g_jp.auto_word[slot] =
                seat < 0 ? 0u : joypad_auto_read_word(g_jp.latched[seat]);
        }
        /* Sixteen clocks land the selected bank's counter on the 17th bit,
         * which is exactly where the documented five-player sequence expects
         * to find the connection flag. The unselected bank stays at 0. */
        g_jp.index[port][bank_for((unsigned)port)] = 16;
    }
    if (snes) {
        snes->joypad1Index = 16;
        snes->joypad2Index = 16;
    }
    g_jp.auto_valid = 1;
}

uint8_t joypad_auto_read_reg_addr(Snes *snes, uint16_t reg)
{
    int slot;

    if (reg < 0x4218u || reg > 0x421fu)
        return 0;
    slot = (int)((reg - 0x4218u) >> 1);

    if (poll_armed() > 0) {
        s_poll_auto[slot]++;
        poll_note(2 + slot, "$4218-$421f latch read");
    }

    /*
     * With no multitap anywhere, answer exactly as the pre-multitap runner
     * did: straight from the live pad state, with no dependence on whether
     * the automatic-read handshake has run yet. Every shipping two-player
     * port is on this path, and it must not acquire a new failure mode
     * (a game that reads $4218 without enabling automatic read used to get
     * live data and would otherwise start getting zeroes).
     */
    if (!g_jp.tap[0] && !g_jp.tap[1]) {
        switch (slot) {
        case 0:
            return joypad_auto_read_reg(
                (uint16_t)(snes ? snes->input1_currentState : 0), reg);
        case 1:
            return joypad_auto_read_reg(
                (uint16_t)(snes ? snes->input2_currentState : 0), reg);
        default:
            return 0; /* nothing on Data2 */
        }
    }

    if (!g_jp.auto_valid)
        return 0;
    return (uint8_t)((reg & 1u) ? (g_jp.auto_word[slot] >> 8)
                                : (g_jp.auto_word[slot] & 0xffu));
}

/* ── savestate / digest ──────────────────────────────────────────────── */

void joypad_saveload(SaveLoadInfo *sli)
{
    if (!sli)
        return;
    /* Shift/latch state is guest-visible mid-frame: a state saved between two
     * halves of a five-player read must resume in the same bank, at the same
     * bit. Live pad state is host input and is refreshed every frame, but it
     * rides along so a loaded state is self-consistent before the first
     * RtlRunFrame. */
    sli->func(sli, &g_jp, sizeof(g_jp));
}

const void *joypad_state_blob(size_t *size_out)
{
    if (size_out)
        *size_out = sizeof(g_jp);
    return &g_jp;
}
