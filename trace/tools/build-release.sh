#!/bin/sh
# TRACE release builder — produces ONE factory image for fresh boards.
# Run from the repo root on a machine with PlatformIO installed.
set -e
ENV=esp32devkit-napt
pio run -e $ENV
pio run -e $ENV -t buildfs
B=.pio/build/$ENV
BOOT0=$(find ~/.platformio/packages/framework-arduinoespressif32 -name boot_app0.bin | head -1)
ESPTOOL="python3 $(find ~/.platformio/packages/tool-esptoolpy -name esptool.py | head -1)"
mkdir -p tools/dist
$ESPTOOL --chip esp32 merge_bin -o tools/dist/trace-factory.bin \
  --flash_mode dio --flash_freq 40m --flash_size 4MB \
  0x1000 $B/bootloader.bin \
  0x8000 $B/partitions.bin \
  0xe000 "$BOOT0" \
  0x10000 $B/firmware.bin \
  0x2F0000 $B/littlefs.bin
cp tools/dist/trace-factory.bin tools/web/
echo "==> tools/dist/trace-factory.bin  (flash whole file at offset 0x0)"
echo "==> web flasher ready: python3 tools/TRACE-upload.py"
