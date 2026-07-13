// SPDX-License-Identifier: GPL-3.0-only
#include "audio.h"
#include "config.h"
#include <driver/i2s.h>

namespace audio {

QueueHandle_t shotQueue = nullptr;

static volatile bool     s_armed       = false;
static volatile int64_t  s_muteUntilUs = 0;
static volatile int      s_presetIdx   = 0;
static volatile bool     s_logPeaks    = false;
static float             s_noiseFloor  = NOISE_FLOOR_MIN;
static volatile int32_t  s_monPeak     = 0;
static int32_t  s_ovFloor[8]   = {0};
static uint32_t s_ovLockout[8] = {0};
struct CustomPreset { char name[20]; uint8_t base; int32_t fl; uint32_t lo; bool used; };
static CustomPreset s_cust[4] = {};

void arm()              { s_armed = true; }
void disarm()           { s_armed = false; }
void muteFor(uint32_t ms) { s_muteUntilUs = esp_timer_get_time() + (int64_t)ms * 1000; }
void setPreset(int idx) {
    if (idx >= 0 && idx < NUM_PRESETS) s_presetIdx = idx;
    else if (idx >= 4 && idx < 8 && s_cust[idx-4].used) s_presetIdx = idx;
}
int  getPreset()        { return s_presetIdx; }
float noiseFloor()      { return s_noiseFloor; }
void setPeakLogging(bool on) { s_logPeaks = on; }
int32_t takeMonitorPeak() { int32_t v = s_monPeak; s_monPeak = 0; return v; }
void setOverride(int p, int32_t f, uint32_t l) {
    if (p >= 0 && p < NUM_PRESETS) { s_ovFloor[p] = f; s_ovLockout[p] = l; }
}
int32_t  effectiveFloor(int p) {
    if (p >= 4 && p < 8 && s_cust[p-4].used) return s_cust[p-4].fl;
    return (p>=0&&p<NUM_PRESETS&&s_ovFloor[p]) ? s_ovFloor[p] : PRESETS[(p>=0&&p<NUM_PRESETS)?p:0].hard_floor;
}
uint32_t effectiveLockout(int p) {
    if (p >= 4 && p < 8 && s_cust[p-4].used) return s_cust[p-4].lo;
    return (p>=0&&p<NUM_PRESETS&&s_ovLockout[p]) ? s_ovLockout[p] : PRESETS[(p>=0&&p<NUM_PRESETS)?p:0].lockout_ms;
}
void setCustom(int slot, const char* name, uint8_t base,
               int32_t fl, uint32_t lo, bool used) {
    if (slot < 0 || slot > 3) return;
    strlcpy(s_cust[slot].name, name ? name : "", sizeof(s_cust[slot].name));
    s_cust[slot].base = base < NUM_PRESETS ? base : 0;
    s_cust[slot].fl = fl; s_cust[slot].lo = lo; s_cust[slot].used = used;
    if (!used && s_presetIdx == slot + 4) s_presetIdx = s_cust[slot].base;
}
bool customGet(int slot, char* name, size_t nameLen,
               uint8_t& base, int32_t& fl, uint32_t& lo) {
    if (slot < 0 || slot > 3 || !s_cust[slot].used) return false;
    strlcpy(name, s_cust[slot].name, nameLen);
    base = s_cust[slot].base; fl = s_cust[slot].fl; lo = s_cust[slot].lo;
    return true;
}
const char* presetName(int idx) {
    if (idx >= 0 && idx < NUM_PRESETS) return PRESETS[idx].name;
    if (idx >= 4 && idx < 8 && s_cust[idx-4].used) return s_cust[idx-4].name;
    return "";
}

static void i2sInit() {
    i2s_config_t cfg = {
        .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
        .sample_rate = SAMPLE_RATE,
        .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
        .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
        .dma_buf_count = DMA_BUF_COUNT,
        .dma_buf_len = DMA_BUF_LEN,
        .use_apll = false,
        .tx_desc_auto_clear = false,
        .fixed_mclk = 0,
    };
    i2s_pin_config_t pins = {
        .mck_io_num = I2S_PIN_NO_CHANGE,
        .bck_io_num = PIN_MIC_SCK,
        .ws_io_num = PIN_MIC_WS,
        .data_out_num = I2S_PIN_NO_CHANGE,
        .data_in_num = PIN_MIC_SD,
    };
    ESP_ERROR_CHECK(i2s_driver_install(I2S_NUM_0, &cfg, 0, nullptr));
    ESP_ERROR_CHECK(i2s_set_pin(I2S_NUM_0, &pins));
    i2s_zero_dma_buffer(I2S_NUM_0);
}

// ---------------------------------------------------------------------------
// Detector task — core 1, highest priority.
//
// Per 4 ms block: peak = max |sample|, rms = sqrt(mean(sample^2)).
// While not in lockout:
//   trigger iff  peak > noiseFloor * threshold_ratio
//            AND peak > hard_floor
//            AND peak > prevRms * impulse_ratio     (sharp attack check)
// On trigger: timestamp -> queue, enter lockout for preset.lockout_ms.
// Noise floor EMA only updates on non-triggering blocks so shots don't
// inflate it.
// ---------------------------------------------------------------------------
static void detectorTask(void*) {
    static int32_t buf[BLOCK_SAMPLES];
    float prevRms = NOISE_FLOOR_MIN;
    int64_t lockoutUntilUs = 0;

    // Peak logging aggregation
    int32_t logMaxPeak = 0;
    float   logMaxRms  = 0;
    int64_t nextLogUs  = 0;

    for (;;) {
        size_t bytesRead = 0;
        i2s_read(I2S_NUM_0, buf, sizeof(buf), &bytesRead, portMAX_DELAY);
        const int n = bytesRead / sizeof(int32_t);
        if (n == 0) continue;

        int64_t nowUs = esp_timer_get_time();

        int32_t peak = 0;
        double  sumSq = 0;
        for (int i = 0; i < n; i++) {
            // INMP441: 24-bit sample left-justified in 32-bit slot.
            int32_t s = buf[i] >> 8;
            int32_t a = s < 0 ? -s : s;
            if (a > peak) peak = a;
            if (a > s_monPeak) s_monPeak = a;
            sumSq += (double)s * (double)s;
        }
        float rms = sqrtf((float)(sumSq / n));

        if (s_logPeaks) {
            if (peak > logMaxPeak) logMaxPeak = peak;
            if (rms > logMaxRms)   logMaxRms = rms;
            if (nowUs >= nextLogUs) {
                Serial.printf("[cal] 1s max peak=%ld  max rms=%.0f  floor=%.0f\n",
                              (long)logMaxPeak, logMaxRms, s_noiseFloor);
                logMaxPeak = 0; logMaxRms = 0;
                nextLogUs = nowUs + 1000000;
            }
        }

        const int pi = s_presetIdx;
        const DetectorPreset& p = PRESETS[pi < NUM_PRESETS ? pi : s_cust[pi-4].base];
        const bool muted   = nowUs < s_muteUntilUs;
        const bool lockout = nowUs < lockoutUntilUs;

        bool triggered = false;
        if (s_armed && !muted && !lockout) {
            triggered = (float)peak > s_noiseFloor * p.threshold_ratio
                     && peak > effectiveFloor(s_presetIdx)
                     && (float)peak > prevRms * p.impulse_ratio;
            if (triggered) {
                ShotEvent ev{ nowUs, peak };
                xQueueSend(shotQueue, &ev, 0);
                lockoutUntilUs = nowUs + (int64_t)effectiveLockout(s_presetIdx) * 1000;
            }
        }

        // Adapt the floor on quiet blocks only (and never during lockout/mute,
        // where the tail of a blast would poison it).
        if (!triggered && !lockout && !muted) {
            s_noiseFloor += NOISE_EMA_ALPHA * (rms - s_noiseFloor);
            if (s_noiseFloor < NOISE_FLOOR_MIN) s_noiseFloor = NOISE_FLOOR_MIN;
        }
        prevRms = rms;
    }
}

void begin() {
    shotQueue = xQueueCreate(32, sizeof(ShotEvent));
    i2sInit();
    xTaskCreatePinnedToCore(detectorTask, "detector", 4096, nullptr,
                            configMAX_PRIORITIES - 2, nullptr, 1 /* core 1 */);
}

} // namespace audio
