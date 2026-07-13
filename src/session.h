// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <Arduino.h>
#include "config.h"

namespace session {

enum class State : uint8_t { IDLE, DELAY, LIVE };

struct Shot {
    uint16_t seq;      // 1-based within string
    uint32_t t_ms;     // time from beep t0, milliseconds (x100 for 0.01s display)
    int32_t  peak;     // detector peak, for diagnostics
};

struct StringResult {
    uint32_t id;                    // monotonically increasing string id
    uint32_t par_ms;                // 0 = no par
    uint8_t  preset;
    char     shooter[NAME_MAX];     // registered before START ("" = anonymous)
    char     stage[NAME_MAX];       // stage name ("" = unassigned)
    char     drill[NAME_MAX];       // active drill name ("" = free timing)
    char     gun[NAME_MAX];         // firearm used ("" = unspecified)
    uint32_t ts;                    // unix epoch at string end (0 = no NTP)
    uint32_t dur_ms;                // beep → stop window (line-mode ranking time)
    uint8_t  hits[HITS_N];          // A,B,C,D,M,NS,P counts (scored after the run)
    uint16_t shotCount;
    Shot     shots[MAX_SHOTS_PER_STRING];
};

// Callbacks the net layer registers to push live events to WebSocket clients.
struct Callbacks {
    void (*onStateChange)(State s, uint32_t stringId);
    void (*onShot)(uint32_t stringId, const Shot& shot);
    void (*onStringEnd)(const StringResult& result);
};

void begin(const Callbacks& cb);

// Commands (safe to call from any task; executed on the session task).
void cmdStart();               // random delay -> beep -> LIVE
void cmdStop();                // end the current string
void cmdSetPar(uint32_t ms);   // 0 disables
uint32_t getPar();
void cmdSetShooter(const char* name);  // stamped onto the NEXT string
void cmdSetStage(const char* name);
void cmdSetDrill(const char* name, const uint32_t* beeps_ms, uint8_t nBeeps);
void cmdSetGun(const char* name);
const char* getGun();

// Relay ("line") mode: everyone fires in one window; at string end the run
// fans out into one record per shooter (mic shots discarded — targets are
// the ground truth, scored afterwards). Empty list disables.
void cmdSetRelay(const char names[][NAME_MAX], uint8_t count);
const char* getShooter();
const char* getStage();
const char* getDrill();
State getState();
const StringResult& current();  // valid while LIVE / immediately after

} // namespace session
