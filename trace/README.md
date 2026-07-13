# ESP32 Shot Timer — Stage A Firmware

Standalone WiFi shot-timer node. Serves its own web UI over a SoftAP; all
timing is done on-device with microsecond timestamps. Phone/tablet is a
viewer + remote only.

## Build & flash (PlatformIO)

```bash
pio run                 # compile
pio run -t upload       # flash firmware
pio run -t uploadfs     # flash the web UI (data/ -> LittleFS)  <-- don't skip
pio device monitor -b 115200
```

VS Code + the PlatformIO extension gives you buttons for all of the above.

## First run (no mic/amp needed yet)

The firmware boots fine with nothing attached. Join WiFi **ShotTimer**
(password `letsshoot`); the UI should pop via captive portal, or open
`http://192.168.4.1`. START/STOP and state changes already work — you just
won't hear a beep or detect anything until the I2S modules arrive.

## Bench test once parts arrive

1. Wire per `src/config.h` pin map.
2. Select the **Dry fire** preset in the UI.
3. Press START → random 1–4 s delay → beep → clap. Claps should appear as
   shots with splits.
4. Open serial monitor and send `{"cmd":"callog","on":true}` from the UI
   console (or temporarily call `audio::setPeakLogging(true)` in setup) to
   watch 1-second max peak values — this is how you calibrate `hard_floor`
   for each preset at the range.

## WebSocket protocol (`ws://192.168.4.1/ws`)

Client → node:

| Message | Effect |
|---|---|
| `{"cmd":"start"}` | begin string (random delay → beep) |
| `{"cmd":"stop"}` | end string / cancel delay |
| `{"cmd":"set","par":2000,"preset":1}` | par in ms (0 = off), preset index |
| `{"cmd":"sync","after":17}` | replay stored strings with id > 17 |
| `{"cmd":"clear"}` | wipe history |
| `{"cmd":"callog","on":true}` | serial peak logging for calibration |

Node → clients (broadcast unless noted):

| Message | Meaning |
|---|---|
| `{"type":"status",...}` | state/preset/par/noise-floor snapshot (on connect + on set) |
| `{"type":"state","state":"idle\|delay\|live","string":N}` | state transition |
| `{"type":"shot","string":N,"seq":k,"t":ms}` | live shot, t relative to beep |
| `{"type":"string_end","id":N,"par":ms,"shots":[[seq,ms],...]}` | string finished |
| `{"type":"history","data":{...}}` | replayed stored string (to the syncing client) |

## Architecture map

```
src/config.h    pins + tunables (port to S3 Super Mini = edit this file)
src/audio.*     I2S RX capture, noise floor, impulse detector  (core 1)
src/beep.*      I2S TX tone; returns t0 of first frame
src/session.*   string state machine, button, par beep         (core 0)
src/storage.*   LittleFS JSONL history + NVS string-id counter
src/net.*       SoftAP, captive portal, WebSocket, static UI
data/www/       the web app (uploaded to LittleFS)
```

## Timing model (the important invariant)

- `t0` = `esp_timer_get_time()` when the first beep frame is queued to DMA.
- Shot timestamps come from the detector task at I2S block resolution
  (4 ms blocks; the trigger lands within the block that contains the
  impulse edge, so effective accuracy is a few ms — displayed to 0.01 s).
- The web UI's running clock is cosmetic and resyncs on every real shot
  event; network latency cannot affect recorded times.

## Known Stage A simplifications (deliberate)

- Beep `t0` is when the frame is *queued*; actual air-moving sound lags by
  DMA buffer depth (~tens of ms, constant). Everyone's reaction time is
  measured against the same offset, and splits are unaffected. If absolute
  first-shot times must be exact, subtract a fixed calibration constant
  measured once with the mic hearing its own beep.
- Log rotation keeps the newest ~half of the file; ids stay monotonic via NVS.
- No auth on the AP beyond the WiFi password; anyone on the AP can control
  the timer. Fine for a range tool; revisit if it ever matters.
