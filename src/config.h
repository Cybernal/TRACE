// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <Arduino.h>

// ---------------------------------------------------------------------------
// Version — bump MINOR per feature batch, PATCH per fix. 1.0.0 = first
// full range day survived. Keep in sync with UI_VERSION in data/www/index.html
// (a mismatch is shown in the UI header after partial OTA updates).
// ---------------------------------------------------------------------------
#define FW_VERSION "0.47.4"

// ---------------------------------------------------------------------------
// Pin map — ESP32 DevKit V1 (WROOM-32).
// When porting to ESP32-S3 Super Mini, only this block should need edits.
// ---------------------------------------------------------------------------
// I2S0 RX — INMP441 microphone (L/R pin tied to GND = left channel)
#define PIN_MIC_SCK   26
#define PIN_MIC_WS    25
#define PIN_MIC_SD    33

// I2S1 TX — MAX98357A amplifier
#define PIN_AMP_BCLK  27
#define PIN_AMP_LRC   14
#define PIN_AMP_DIN   13
#define PIN_AMP_SD     4   // amp enable: HIGH = on. Saves idle current + avoids hiss.

// Controls
#define PIN_BUTTON    32   // START/STOP, INPUT_PULLUP, active LOW

// ---------------------------------------------------------------------------
// Audio / detector parameters
// ---------------------------------------------------------------------------
#define SAMPLE_RATE       16000
#define BLOCK_SAMPLES     64            // 4 ms blocks @ 16 kHz
#define DMA_BUF_COUNT     8
#define DMA_BUF_LEN       BLOCK_SAMPLES

// Detector defaults (runtime-tunable via UI; these are the boot values)
struct DetectorPreset {
    const char* name;
    float   threshold_ratio;   // trigger when block peak > noise_floor * ratio
    int32_t hard_floor;        // AND block peak must exceed this absolute value
    float   impulse_ratio;     // AND block peak > prev block RMS * this (rise-time check)
    uint32_t lockout_ms;       // refractory period after a detection
};

// INMP441 delivers 24-bit data in 32-bit slots; effective full scale ~ +/- 2^23 << 8.
// hard_floor values below are conservative starting points — CALIBRATE AT THE RANGE
// using the peak values printed on serial (see audio.cpp LOG_PEAKS).
static const DetectorPreset PRESETS[] = {
    // name          thr_ratio  hard_floor      impulse  lockout
    { "outdoor",        8.0f,   40000000,      6.0f,     70 },
    { "indoor",        12.0f,   80000000,      8.0f,     90 },
    { "suppressed",     6.0f,   20000000,      5.0f,     70 },
    { "dryfire",        4.0f,    2000000,      4.0f,    150 },
};
static const int NUM_PRESETS = sizeof(PRESETS) / sizeof(PRESETS[0]);

// Noise floor tracking
#define NOISE_EMA_ALPHA   0.02f     // slow EMA of block RMS while armed
#define NOISE_FLOOR_MIN   50000.0f // don't let the floor collapse to ~0 in silence

// ---------------------------------------------------------------------------
// Session / beep
// ---------------------------------------------------------------------------
// Beep output hardware — pick one:
//   BEEP_MODE_I2S   : MAX98357A I2S amp + speaker (loud, broadband)
//   BEEP_MODE_PIEZO : passive piezo element driven differentially straight
//                     from two GPIOs — no amplifier board needed. Wire the
//                     piezo between PIN_PIEZO_A and PIN_PIEZO_B with a ~100 Ω
//                     resistor in series. Loudest at its resonant frequency:
//                     set BEEP_FREQ_HZ to the element's datasheet resonance
//                     (typically 3000-4200 Hz) and mount it over a cavity.
#define BEEP_MODE_I2S    0
#define BEEP_MODE_PIEZO  1
#define BEEP_MODE        BEEP_MODE_PIEZO

// Piezo pins (only used in BEEP_MODE_PIEZO; reuses the amp's pins so the
// same wiring loom works if you later switch to the I2S amp)
#define PIN_PIEZO_A   27
#define PIN_PIEZO_B   14

#define START_DELAY_MIN_MS   1000   // random delay window after START
#define START_DELAY_MAX_MS   4000
#define BEEP_FREQ_HZ         4000   // set to your piezo's resonant frequency
#define BEEP_DURATION_MS      300
#define PAR_BEEP_DURATION_MS  150
#define BEEP_MUTE_TAIL_MS      30   // keep detector muted this long after any beep
#define MAX_SHOTS_PER_STRING  200
#define MAX_SEQ_BEEPS           8   // max cadence/drill beeps per string (after start)
#define NAME_MAX               24   // shooter/stage name length (incl. NUL)
#define HITS_N                  7   // A, B, C, D, M, NS (no-shoot), P (procedural)

// ---------------------------------------------------------------------------
// Network
// ---------------------------------------------------------------------------
#define AP_SSID        "TRACE"
#define AP_PASS        "letsshoot"   // >= 8 chars; set to "" for an open AP
#define AP_MAX_CLIENTS 4
#define WS_PATH        "/ws"
// 1 = local-only AP: don't advertise gateway/DNS, so phones keep using
//     mobile data for internet while reaching the timer at 192.168.4.1.
//     Captive-portal auto-popup is disabled in this mode (bookmark the IP).
// 0 = classic captive-portal mode (auto-popup, but phones nag about
//     "no internet" and iPhones may stall apps).
#define WIFI_LOCAL_ONLY 1
// Default mDNS hostname -> http://tracer.local (changeable in settings)
#define DEF_HOSTNAME   "tracer"

// ---------------------------------------------------------------------------
// Storage
// ---------------------------------------------------------------------------
#define LOG_PATH           "/strings.jsonl"
#define LOG_MAX_BYTES      (512 * 1024)  // rotate when the log exceeds this
#define HISTORY_REPLAY_MAX 50            // most-recent strings replayed on WS connect
#define DIARY_PATH         "/diary.jsonl"
#define DIARY_WARN_BYTES   (256 * 1024)  // warn to export when the diary nears this
                                         // (FS is 1MB post-repartition: UI ~100K +
                                         //  runs 512K rotating + diary 256K + slack)
