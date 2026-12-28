// =============================================================================
//  "Machine running" input: from the raw contact level to accepted starts / stops.
//
//  1. A new level must hold for filterMs (contact bounce, interference).
//  2. A start counts only when the input stays on for minOnMs. On some washers
//     the signal is the motor, which also turns briefly while the machine is
//     loaded and unloaded (drum lined up with the door): those are ignored.
//     A start that counts keeps the time the input really came on.
//  No Arduino code here, so it can be tested on a computer.
// =============================================================================
#pragma once
#include <stdint.h>

struct RunFilter {
  uint32_t filterMs;   // a level must hold this long
  uint32_t minOnMs;    // shorter activations are ignored (0 = count all)
  uint8_t on;          // accepted state (1 = running)
  uint8_t level;       // steady level of the input (1 = on); differs from "on" while a start waits for minOnMs
  uint32_t run;        // consecutive ms at the other level
  uint32_t changeT;    // clock (s) when the other level was first seen
  uint32_t onT;        // clock (s) when the waiting start began
  uint32_t onMs;       // how long the waiting start has been on
  uint32_t ignored;    // activations ignored since power-up
  uint32_t ignoredMs;  // length of the last one
};

// State at start-up. hold: the machine was just switched on, so an input that is
// already on has to last minOnMs too. Without hold (a restart after settings or
// an update) it counts at once, so a cycle under way is not split. A held start
// is dated 5 s later, to stay after the "switched on" event in the database.
static inline void runFilterBegin(RunFilter &f, uint8_t level, bool hold, uint32_t nowS) {
  f.level = level;
  f.on = (level && hold && f.minOnMs) ? 0 : level;
  f.run = f.onMs = f.ignored = f.ignoredMs = 0;
  f.changeT = nowS;
  f.onT = nowS + 5;
}

// Call every ms with the raw level. True: "on" changed, at clock *atS.
static inline bool runFilterTick(RunFilter &f, uint8_t raw, uint32_t nowS, uint32_t *atS) {
  bool waiting = f.level && !f.on;
  if (waiting) f.onMs++;
  if (raw == f.level) {
    f.run = 0;
    if (waiting && f.onMs >= f.minOnMs) {
      f.on = 1;
      *atS = f.onT;
      return true;
    }
    return false;
  }
  if (f.run == 0) f.changeT = nowS;
  if (++f.run < f.filterMs) return false;
  uint32_t held = f.run;
  f.run = 0;
  f.level = raw;
  if (raw) {
    if (f.minOnMs > held) {  // wait and see whether it lasts
      f.onT = f.changeT;
      f.onMs = held;
      return false;
    }
  } else if (waiting) {      // too short: as if it never came on
    f.ignored++;
    f.ignoredMs = f.onMs - held;
    return false;
  }
  f.on = raw;
  *atS = f.changeT;
  return true;
}
