// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <Arduino.h>
#include "session.h"

namespace net {

// Bring up SoftAP + captive portal DNS + HTTP (serves LittleFS /www) + WS.
void begin();

// Must be called from loop() — services the captive-portal DNS.
void loop();

// Live-event push helpers (wired as session callbacks in main.cpp).
void pushState(session::State s, uint32_t stringId);
void pushShot(uint32_t stringId, const session::Shot& shot);
void pushStringEnd(const session::StringResult& r);

void queueBeep(char kind);   // 's'|'c'|'p' — lock-free from the session task;
                             // broadcast happens in net's own loop

} // namespace net
