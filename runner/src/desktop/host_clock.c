/* host_clock.c — see host_clock.h. */
#include "host_clock.h"

#include <math.h>

void snes_host_clock_reset(SnesHostClock *c, double now,
                           double simulation_hz, double presentation_hz) {
  *c = (SnesHostClock){
      .next_simulation = now,
      .next_presentation = now,
      .simulation_hz = isfinite(simulation_hz) && simulation_hz > 0
                           ? simulation_hz : SNES_HOST_NTSC_HZ,
      .presentation_hz = isfinite(presentation_hz) && presentation_hz > 0
                             ? presentation_hz : 60};
}

bool snes_host_clock_simulation_due(const SnesHostClock *c, double now) {
  return now >= c->next_simulation;
}

void snes_host_clock_simulation_done(SnesHostClock *c, double now,
                                     bool preserve_debt, double elapsed_periods) {
  double deadline = c->next_simulation + elapsed_periods / c->simulation_hz;
  /* Keep ordinary sub-frame scheduling jitter on the original phase. A
   * loader may preserve its backlog so its non-interactive frames refill the
   * guest-driven audio queue. Ordinary gameplay carries at most
   * SNES_HOST_DEBT_CAP_PERIODS of lateness: a scene-driven burst of frames
   * that don't fit the wall budget on a modest CPU is repaid as back-to-back
   * guest frames instead of discarded, which is what kept its guest-driven
   * audio queue full (discarding the overshoot starved it, and every
   * starved ring became an audible dropout). Beyond the cap, the old policy
   * of dropping stale work stands, so a window drag or a debugger pause
   * never becomes a turbo sprint. */
  double period = 1.0 / c->simulation_hz;
  if (!preserve_debt) {
    /* A pause-shaped hole re-anchors in full, as it always did: the guest
     * must never repay seconds of wall time as a sprint. Anything smaller
     * keeps its deadline, floored so the carried backlog is at most
     * SNES_HOST_DEBT_CAP_PERIODS frames of back-to-back guest frames. */
    if (now > deadline + SNES_HOST_DEBT_RESET_PERIODS * period)
      deadline = now + period;
    else if (deadline < now + period - SNES_HOST_DEBT_CAP_PERIODS * period)
      deadline = now + period - SNES_HOST_DEBT_CAP_PERIODS * period;
  }
  c->next_simulation = deadline;
  ++c->simulation_frames;
}

bool snes_host_clock_presentation_due(const SnesHostClock *c, double now) {
  return now >= c->next_presentation;
}

void snes_host_clock_presentation_done(SnesHostClock *c, double now) {
  double period = 1.0 / c->presentation_hz;
  double overdue = fmax(0, now - c->next_presentation);
  uint64_t missed = (uint64_t)floor(overdue / period);
  c->missed_presentations += missed;
  c->next_presentation += (double)(missed + 1) * period;
  ++c->presentations;
}

double snes_host_clock_alpha(const SnesHostClock *c, double now) {
  return fmax(0, fmin(1, 1 - (c->next_simulation - now) * c->simulation_hz));
}

double snes_host_clock_next_deadline(const SnesHostClock *c) {
  return fmin(c->next_simulation, c->next_presentation);
}

bool snes_host_valid_fps(unsigned fps) {
  return fps == 0 || fps == 60 || fps == 90 || fps == 120 || fps == 144 ||
         fps == 165 || fps == 240 || fps == 360;
}

double snes_host_presentation_hz(unsigned fps, double display_refresh) {
  if (!snes_host_valid_fps(fps)) fps = 0;
  if (fps) return fps;
  if (!isfinite(display_refresh) || display_refresh < 1) return 60;
  return fmin(display_refresh, 360);
}
