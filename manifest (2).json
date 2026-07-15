// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <Arduino.h>

// Shot event pushed from the audio task to the session task.
struct ShotEvent {
    int64_t t_us;     // esp_timer_get_time() at detection
    int32_t peak;     // block peak that triggered (for calibration/diagnostics)
};

namespace audio {

// Start I2S RX + the detector task (pinned to core 1).
void begin();

// Detector gate. When disarmed, blocks are still consumed (noise floor keeps
// adapting) but no shot events are produced.
void arm();
void disarm();

// Mute detection until (now + ms) — used while beeping so we don't trigger
// on our own start signal.
void muteFor(uint32_t ms);

// Select detector preset by index into PRESETS[]. Thread-safe.
void setPreset(int idx);
int  getPreset();

// Queue of detected shots. Session task drains this.
extern QueueHandle_t shotQueue;   // item type: ShotEvent

// Current noise floor (RMS EMA) — for the UI diagnostics panel.
float noiseFloor();

// When true, prints per-block peak/RMS max once per second on serial.
// Turn on during range calibration trips.
void setPeakLogging(bool on);

// Live calibration monitor: highest block peak since the last call (then
// resets). Runs regardless of armed state — the capture task never stops.
int32_t takeMonitorPeak();

// Per-preset threshold overrides, persisted in NVS by net.cpp.
// floor/lockout of 0 = use the compiled-in preset default.
void setOverride(int preset, int32_t hardFloor, uint32_t lockoutMs);
int32_t  effectiveFloor(int preset);
uint32_t effectiveLockout(int preset);

// Custom presets: slots 4..7, each a named clone of a built-in base
// (inherits threshold/impulse ratios; owns floor + lockout).
void setCustom(int slot, const char* name, uint8_t base,
               int32_t hardFloor, uint32_t lockoutMs, bool used);
bool customGet(int slot, char* name, size_t nameLen,
               uint8_t& base, int32_t& fl, uint32_t& lo);
const char* presetName(int idx);   // "" if slot unused/invalid

} // namespace audio
