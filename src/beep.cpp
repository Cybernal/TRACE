// SPDX-License-Identifier: GPL-3.0-only
#include "beep.h"
#include "audio.h"
#include "config.h"

#if BEEP_MODE == BEEP_MODE_PIEZO
// ===========================================================================
// Piezo mode: passive piezo element between PIN_PIEZO_A and PIN_PIEZO_B.
// One LEDC channel outputs a 50% square wave on A; B carries the SAME signal
// inverted (via the GPIO matrix), so the element sees double the voltage
// swing (~6.6 Vpp) for roughly +6 dB over single-pin drive — free loudness.
// t0 is captured the instant PWM starts: even tighter than the I2S DMA path.
// ===========================================================================
#include <driver/ledc.h>
#include <driver/gpio.h>
#include <esp_rom_gpio.h>
#include <soc/gpio_sig_map.h>

namespace beep {

static bool s_init = false;

void begin() {
    ledc_timer_config_t t = {};
    t.speed_mode      = LEDC_LOW_SPEED_MODE;
    t.duty_resolution = LEDC_TIMER_10_BIT;
    t.timer_num       = LEDC_TIMER_0;
    t.freq_hz         = BEEP_FREQ_HZ;
    t.clk_cfg         = LEDC_AUTO_CLK;
    ledc_timer_config(&t);

    ledc_channel_config_t c = {};
    c.gpio_num   = PIN_PIEZO_A;
    c.speed_mode = LEDC_LOW_SPEED_MODE;
    c.channel    = LEDC_CHANNEL_0;
    c.timer_sel  = LEDC_TIMER_0;
    c.duty       = 0;                 // idle silent
    c.hpoint     = 0;
    ledc_channel_config(&c);

    // Route the inverted copy of LEDC channel 0 to the second pin.
    gpio_set_direction((gpio_num_t)PIN_PIEZO_B, GPIO_MODE_OUTPUT);
    esp_rom_gpio_connect_out_signal(PIN_PIEZO_B, LEDC_LS_SIG_OUT0_IDX,
                                    true /* invert */, false);
    s_init = true;
    Serial.printf("[beep] piezo mode, %d Hz differential on GPIO %d/%d\n",
                  BEEP_FREQ_HZ, PIN_PIEZO_A, PIN_PIEZO_B);
}

int64_t play(uint16_t freq_hz, uint32_t duration_ms) {
    if (!s_init) return esp_timer_get_time();
    audio::muteFor(duration_ms + BEEP_MUTE_TAIL_MS);

    ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0, freq_hz);
    int64_t t0 = esp_timer_get_time();
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 512);  // 50%
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);

    vTaskDelay(pdMS_TO_TICKS(duration_ms));

    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
    return t0;
}

} // namespace beep

#else
// ===========================================================================
// I2S mode: MAX98357A amplifier + speaker (original implementation).
// ===========================================================================
#include <driver/i2s.h>

namespace beep {

void begin() {
    pinMode(PIN_AMP_SD, OUTPUT);
    digitalWrite(PIN_AMP_SD, LOW);  // amp off when idle

    i2s_config_t cfg = {
        .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
        .sample_rate = SAMPLE_RATE,
        .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
        .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
        .dma_buf_count = 4,
        .dma_buf_len = 256,
        .use_apll = false,
        .tx_desc_auto_clear = true,
        .fixed_mclk = 0,
    };
    i2s_pin_config_t pins = {
        .mck_io_num = I2S_PIN_NO_CHANGE,
        .bck_io_num = PIN_AMP_BCLK,
        .ws_io_num = PIN_AMP_LRC,
        .data_out_num = PIN_AMP_DIN,
        .data_in_num = I2S_PIN_NO_CHANGE,
    };
    ESP_ERROR_CHECK(i2s_driver_install(I2S_NUM_1, &cfg, 0, nullptr));
    ESP_ERROR_CHECK(i2s_set_pin(I2S_NUM_1, &pins));
    i2s_zero_dma_buffer(I2S_NUM_1);
}

int64_t play(uint16_t freq_hz, uint32_t duration_ms) {
    // Square wave = maximum perceived loudness from the MAX98357A.
    audio::muteFor(duration_ms + BEEP_MUTE_TAIL_MS);
    digitalWrite(PIN_AMP_SD, HIGH);
    delayMicroseconds(200);  // amp wake-up

    const uint32_t totalSamples = (uint32_t)SAMPLE_RATE * duration_ms / 1000;
    const uint32_t halfPeriod   = SAMPLE_RATE / (freq_hz * 2);

    static int16_t chunk[256];
    uint32_t written = 0;
    int64_t t0 = 0;

    while (written < totalSamples) {
        uint32_t nThis = min((uint32_t)256, totalSamples - written);
        for (uint32_t i = 0; i < nThis; i++) {
            uint32_t idx = written + i;
            chunk[i] = ((idx / halfPeriod) & 1) ? (int16_t)-30000 : (int16_t)30000;
        }
        size_t bytesWritten = 0;
        if (written == 0) t0 = esp_timer_get_time();  // first frame queued = t0
        i2s_write(I2S_NUM_1, chunk, nThis * sizeof(int16_t), &bytesWritten, portMAX_DELAY);
        written += nThis;
    }

    // Let DMA drain, then kill the amp to avoid idle hiss/current.
    vTaskDelay(pdMS_TO_TICKS(30));
    i2s_zero_dma_buffer(I2S_NUM_1);
    digitalWrite(PIN_AMP_SD, LOW);
    return t0;
}

} // namespace beep
#endif
