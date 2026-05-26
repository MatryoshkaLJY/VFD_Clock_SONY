#ifndef CHART_PLAYER_H
#define CHART_PLAYER_H

#include <stdint.h>

/**
 * @file chart_player.h
 * @brief Scrolling playback of an IIDX 16-track chart on the VFD bar meters.
 *
 * On power-on the firmware embeds quasar_DAC00 (a 1233-slot, 16-bit-per-slot
 * chart). chart_player_start() boots a periodic timer that, every 16th-note
 * tick (≈97 ms at 155 BPM), shifts every keyboard track down by one bar
 * segment and inserts the new top row.
 *
 * Track-to-GRID mapping (locked):
 *   GRID  0..6  : P1 K1..K7   (chart bits 1..7)
 *   GRID  7     : middle gap (bar dark)
 *   GRID  8..14 : P2 K1..K7   (chart bits 8..14)
 *
 * The dropped P1-Scratch / P2-Scratch tracks (chart bits 0 / 15) flash the
 * side markers of GRID 0 / GRID 14 instead. Bottom markers pulse on
 * downbeats. The dot matrix shows the static label "Quasar DPA" centred
 * across the 15 grids.
 */
void chart_player_start(uint8_t page);

#endif /* CHART_PLAYER_H */
