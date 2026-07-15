// SPDX-License-Identifier: GPL-3.0-only
#include "session.h"
#include "audio.h"
#include "beep.h"
#include "net.h"
#include "storage.h"

namespace session {

static Callbacks     s_cb{};
static State         s_state = State::IDLE;
static StringResult  s_cur{};
static uint32_t      s_par_ms = 0;
static int64_t       s_t0_us = 0;
static bool          s_parBeeped = false;
static char          s_shooter[NAME_MAX] = "";
static char          s_stage[NAME_MAX]   = "";
static char          s_drill[NAME_MAX]   = "";
static char          s_gun[NAME_MAX]     = "";
#define MAX_RELAY 12
static char          s_relay[MAX_RELAY][NAME_MAX];
static uint8_t       s_relayN = 0;
static uint32_t      s_seqBeeps[MAX_SEQ_BEEPS];
static uint8_t       s_seqCount = 0;
static uint8_t       s_seqIdx   = 0;

// Command queue so UI/net/button can poke the session task safely.
enum class Cmd : uint8_t { START, STOP };
static QueueHandle_t s_cmdQueue;

void cmdStart() { Cmd c = Cmd::START; xQueueSend(s_cmdQueue, &c, 0); }
void cmdStop()  { Cmd c = Cmd::STOP;  xQueueSend(s_cmdQueue, &c, 0); }
void cmdSetPar(uint32_t ms) { s_par_ms = ms; }
uint32_t getPar()           { return s_par_ms; }
State getState()            { return s_state; }
const StringResult& current() { return s_cur; }
void cmdSetShooter(const char* n) { strlcpy(s_shooter, n ? n : "", NAME_MAX); }
void cmdSetStage(const char* n)   { strlcpy(s_stage,   n ? n : "", NAME_MAX); }
void cmdSetDrill(const char* n, const uint32_t* beeps, uint8_t nB) {
    strlcpy(s_drill, n ? n : "", NAME_MAX);
    s_seqCount = 0;
    for (uint8_t i = 0; beeps && i < nB && i < MAX_SEQ_BEEPS; i++)
        s_seqBeeps[s_seqCount++] = beeps[i];
}
const char* getDrill()            { return s_drill; }
void cmdSetGun(const char* n)     { strlcpy(s_gun, n ? n : "", NAME_MAX); }
void cmdSetRelay(const char names[][NAME_MAX], uint8_t count) {
    s_relayN = count > MAX_RELAY ? MAX_RELAY : count;
    for (uint8_t i = 0; i < s_relayN; i++)
        strlcpy(s_relay[i], names[i], NAME_MAX);
}
const char* getGun()              { return s_gun; }
const char* getShooter()          { return s_shooter; }
const char* getStage()            { return s_stage; }

static void setState(State s) {
    s_state = s;
    if (s_cb.onStateChange) s_cb.onStateChange(s, s_cur.id);
}

static void endString() {
    audio::disarm();
    setState(State::IDLE);
    time_t now = time(nullptr);
    s_cur.ts = now > 1600000000 ? (uint32_t)now : 0;   // NTP epoch or 0
    s_cur.dur_ms = s_t0_us ? (uint32_t)((esp_timer_get_time() - s_t0_us) / 1000) : 0;
    if (s_relayN > 0) {
        // Line mode: one record per shooter, all sharing the fire window.
        // The detector never armed; scoring the targets supplies the truth.
        s_cur.shotCount = 0;
        for (uint8_t i = 0; i < s_relayN; i++) {
            if (i > 0) s_cur.id = storage::nextStringId();
            strlcpy(s_cur.shooter, s_relay[i], NAME_MAX);
            storage::appendString(s_cur);
            if (s_cb.onStringEnd) s_cb.onStringEnd(s_cur);
        }
        return;
    }
    storage::appendString(s_cur);
    if (s_cb.onStringEnd) s_cb.onStringEnd(s_cur);
}

static void startString() {
    s_cur.id        = storage::nextStringId();
    s_cur.par_ms    = s_par_ms;
    s_cur.preset    = (uint8_t)audio::getPreset();
    s_cur.shotCount = 0;
    s_parBeeped     = false;
    strlcpy(s_cur.shooter, s_shooter, NAME_MAX);
    strlcpy(s_cur.stage,   s_stage,   NAME_MAX);
    strlcpy(s_cur.drill,   s_drill,   NAME_MAX);
    strlcpy(s_cur.gun,     s_gun,     NAME_MAX);
    memset(s_cur.hits, 0, sizeof(s_cur.hits));
    s_seqIdx = 0;

    // Random start delay. Cancelable: poll cmd queue while waiting.
    setState(State::DELAY);
    uint32_t delayMs = random(START_DELAY_MIN_MS, START_DELAY_MAX_MS + 1);
    int64_t untilUs = esp_timer_get_time() + (int64_t)delayMs * 1000;
    while (esp_timer_get_time() < untilUs) {
        Cmd c;
        if (xQueueReceive(s_cmdQueue, &c, pdMS_TO_TICKS(10)) == pdTRUE
            && c == Cmd::STOP) {
            setState(State::IDLE);
            return;
        }
    }

    // Drain any shots queued while idle (stale noise), then go.
    ShotEvent ev;
    while (xQueueReceive(audio::shotQueue, &ev, 0) == pdTRUE) {}

    s_t0_us = beep::play(BEEP_FREQ_HZ, BEEP_DURATION_MS);
    net::queueBeep('s');
    if (s_relayN == 0) audio::arm();   // line mode: mic stays cold, taps are truth
    setState(State::LIVE);
}

static void buttonPoll() {
    // Debounced falling-edge detect on PIN_BUTTON.
    static uint8_t history = 0xFF;
    static int64_t lastEdgeUs = 0;
    history = (history << 1) | (uint8_t)digitalRead(PIN_BUTTON);
    if ((history & 0x07) == 0x04) {  // stable high -> stable low
        int64_t now = esp_timer_get_time();
        if (now - lastEdgeUs > 300000) {  // 300 ms between presses
            lastEdgeUs = now;
            if (s_state == State::IDLE) cmdStart(); else cmdStop();
        }
    }
}

static void sessionTask(void*) {
    for (;;) {
        buttonPoll();

        Cmd c;
        if (xQueueReceive(s_cmdQueue, &c, pdMS_TO_TICKS(5)) == pdTRUE) {
            if (c == Cmd::START && s_state == State::IDLE) startString();
            else if (c == Cmd::STOP && s_state == State::LIVE) endString();
        }

        if (s_state == State::LIVE) {
            // Drill cadence beeps (offsets after t0; start beep not included)
            while (s_seqIdx < s_seqCount
                   && esp_timer_get_time() - s_t0_us >= (int64_t)s_seqBeeps[s_seqIdx] * 1000) {
                s_seqIdx++;
                beep::play(BEEP_FREQ_HZ, PAR_BEEP_DURATION_MS);
                net::queueBeep('c');
            }
            // Par beep
            if (s_par_ms > 0 && !s_parBeeped
                && esp_timer_get_time() - s_t0_us >= (int64_t)s_par_ms * 1000) {
                s_parBeeped = true;
                beep::play(BEEP_FREQ_HZ, PAR_BEEP_DURATION_MS);
                net::queueBeep('p');
            }
            // Drain detected shots
            ShotEvent ev;
            while (xQueueReceive(audio::shotQueue, &ev, 0) == pdTRUE) {
                if (ev.t_us <= s_t0_us) continue;
                if (s_cur.shotCount >= MAX_SHOTS_PER_STRING) continue;
                Shot& sh = s_cur.shots[s_cur.shotCount];
                sh.seq  = s_cur.shotCount + 1;
                sh.t_ms = (uint32_t)((ev.t_us - s_t0_us) / 1000);
                sh.peak = ev.peak;
                s_cur.shotCount++;
                if (s_cb.onShot) s_cb.onShot(s_cur.id, sh);
            }
        }
    }
}

void begin(const Callbacks& cb) {
    s_cb = cb;
    pinMode(PIN_BUTTON, INPUT_PULLUP);
    s_cmdQueue = xQueueCreate(8, sizeof(Cmd));
    xTaskCreatePinnedToCore(sessionTask, "session", 6144, nullptr, 3, nullptr, 0);
}

} // namespace session
