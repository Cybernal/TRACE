#!/bin/sh
# One-command USB flash for a fresh board (needs: pip install esptool)
cd "$(dirname "$0")"
python3 -m esptool --chip esp32 --baud 460800 write_flash 0x0 dist/trace-factory.bin
