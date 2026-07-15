# Flashing a fresh board

One-time step per board — afterwards, updates are wireless (Settings ▸ Update).

## Build the factory image (maintainer, once per release)
    python tools/build-release.py      (Windows / Mac / Linux)
    ./tools/build-release.sh           (shell alternative)
Produces `tools/dist/trace-factory.bin`: bootloader + partition table +
firmware + UI filesystem, fused into one file flashed at offset 0x0.

## Flash it — pick your rung
1. **Browser (easiest):** `python3 tools/TRACE-upload.py` → Chrome/Edge opens →
   plug board in → **latch the bootloader: hold BOOT, tap EN, release** (the
   board then waits — no timing games) → Connect → Install. No toolchain needed.
2. **One command:** `pip install esptool`, then `tools/flash.sh`
   (or `flash-windows.bat`).
3. **PlatformIO (developers):** `pio run -t upload && pio run -t uploadfs`.

Note: the factory image ERASES the board — it is for fresh boards or full
resets. Existing timers should use wireless update, which preserves data.
