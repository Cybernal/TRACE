<p align="center">
  <img src="assets/trace-logo.svg" alt="TRACE" width="380"><br>
  <i>every shot leaves one</i>
</p>

**TRACE** — **T**imer · **R**ecords · **A**nalytics · **C**hain · **E**vidence —
is an open-source competition shot timer and range diary that runs entirely on a
€7 ESP32. Phones are the display: the device serves its own web app over its own
WiFi. No cloud, no accounts, no app stores — your data never leaves hardware you
hold.

## What it does

- **Microsecond shot timing** from an I2S MEMS microphone — splits, par times,
  cadence drills, squad mode, competition mode with range-officer roles.
- **Tap scoring on real target graphics** — group size, MPI, per-zone points,
  hit factors, leaderboards live on every connected phone.
- **Drills with long-term progress** — hit factor, draw, alpha %, split
  consistency charted across sessions; the owner's history survives match-day
  wipes.
- **A range diary that can prove itself** — every entry is HMAC-chained with a
  per-device secret; deletions are signed tombstones; printouts carry the chain
  head. Backups restore only if they verify.
- **A small ecosystem** — pull your runs home from a friend's timer, share
  drills, export sanitized compare files, merge several shooters' archives in
  the offline viewer for a friendly leaderboard.
- **One self-contained web app** — the same single HTML file is the live UI,
  an installable launcher, and a read-only desktop archive viewer opened
  straight from disk.

## Hardware

| Part | Notes |
|---|---|
| ESP32 DevKit (WROOM-32) | the whole computer |
| INMP441 I2S microphone | VDD→3V3 · GND · SCK→26 · WS→25 · SD→33 · L/R→GND |
| Any USB power bank | ~150 mA draw |

## Quick start

1. `python tools/build-release.py` — builds firmware + UI and fuses
   `trace-factory.bin` (needs PlatformIO; the script finds it).
2. `python tools/TRACE-upload.py` — opens the browser flasher. Plug a fresh
   board in, latch the bootloader (hold **BOOT**, tap **EN**, release), Connect,
   Install.
3. Join the **TRACE** WiFi (password `letsshoot`), open `http://192.168.4.1` —
   onboarding takes it from there. Full details: `tools/README-flashing.md`.

Updates after that are wireless: Settings ▸ Owner ▸ Update & backup, two halves
(firmware = code; filesystem = UI, wipes data — the one-file Full backup exists
for exactly that ritual).

## Desktop tools

- **`TRACE-offline.py`** — serves the archive viewer locally (installable as a
  PWA); the zero-setup alternative is `viewer-windows.bat` / `viewer-mac-linux.sh`.
- **`tools/TRACE-upload.py`** — the web flasher for fresh boards.

## Trust model, honestly stated

The diary chain proves *authenticity* (this device wrote exactly these entries,
unmodified, in order). Your exported head hashes prove *recency*. Signatures
prove *witness*. Run data is deliberately honor-system — the chain protects the
legal record, not the bragging rights. Renderings (prints, viewers) say so on
their face.

## Status

Pre-1.0, lab-tested on two-device setups. On the road to 1.0: piezo start-signal
input, power postures for battery endurance, and target-sensing experiments
(acoustic and optical) documented in the project history.

## License

GPL-3.0-only — see [LICENSE](LICENSE). Built on ESPAsyncWebServer/AsyncTCP
(LGPL-3.0), ArduinoJson (MIT), and the ESP32 Arduino core (LGPL/Apache) —
fetched at build time, not vendored.

The **TRACE name, wordmark and icon are not covered by the code license**:
forks are welcome and must pick their own name.
