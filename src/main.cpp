// SPDX-License-Identifier: GPL-3.0-only
// TRACE — Timer · Records · Analytics · Chain · Evidence (ESP32 shot timer)
//
// Modules:
//   audio    — I2S mic capture + impulse detector      (core 1, RT priority)
//   beep     — I2S amp tone output, defines string t0
//   session  — string state machine, button, par beep  (core 0)
//   storage  — LittleFS JSONL history + NVS string ids
//   net      — SoftAP + captive portal + WebSocket UI  (core 0)
//
// Flash the filesystem too:  pio run -t uploadfs
// Then join WiFi "TRACE" (pass "letsshoot") — the UI pops up via the
// captive portal, or browse to http://192.168.4.1

#include <Arduino.h>
#include "config.h"
#include "audio.h"
#include "beep.h"
#include "session.h"
#include "storage.h"
#include "net.h"

void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.println("\n[boot] TRACE v" FW_VERSION);

    randomSeed(esp_random());

    storage::begin();
    audio::begin();
    beep::begin();

    session::Callbacks cb{
        .onStateChange = net::pushState,
        .onShot        = net::pushShot,
        .onStringEnd   = net::pushStringEnd,
    };
    session::begin(cb);
    net::begin();

    Serial.println("[boot] ready");
}

void loop() {
    net::loop();
    delay(2);
}
