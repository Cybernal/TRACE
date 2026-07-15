// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <Arduino.h>

namespace beep {

void begin();

// Play a tone. Blocks the calling task for ~duration_ms (session task only).
// Returns the esp_timer timestamp (us) of the moment the first audio frame
// was queued to DMA — this is the string's t0 reference.
// Automatically mutes the detector for the duration + BEEP_MUTE_TAIL_MS.
int64_t play(uint16_t freq_hz, uint32_t duration_ms);

} // namespace beep
