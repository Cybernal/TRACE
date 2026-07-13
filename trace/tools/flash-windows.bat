@echo off
rem One-command USB flash for a fresh board (needs: pip install esptool)
cd /d "%~dp0"
python -m esptool --chip esp32 --baud 460800 write_flash 0x0 dist\trace-factory.bin
pause
