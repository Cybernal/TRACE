#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""TRACE release builder (Windows / Mac / Linux).
Builds firmware + UI filesystem and fuses them into tools/web/trace-factory.bin.
Needs PlatformIO installed (the VSCode extension counts - this script finds it)."""
import os, sys, subprocess, glob, shutil

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
ENV  = "esp32devkit-napt"
HOME = os.path.expanduser("~")

PAUSE = "--no-pause" not in sys.argv
def pause():
    if PAUSE:
        try: input("\nPress Enter to close...")
        except EOFError: pass
def die(msg):
    print("\n  ERROR:", msg)
    pause(); sys.exit(1)

def find_penv_python():
    # esptool needs pyserial, which lives in PlatformIO's own Python — use it.
    for p in (os.path.join(HOME,".platformio","penv","Scripts","python.exe"),
              os.path.join(HOME,".platformio","penv","bin","python3"),
              os.path.join(HOME,".platformio","penv","bin","python")):
        if os.path.exists(p): return p
    return sys.executable   # fallback: system python (needs 'pip install esptool')

def find_pio():
    for c in ("pio", "platformio"):
        if shutil.which(c): return [c]
    for p in (os.path.join(HOME,".platformio","penv","Scripts","pio.exe"),
              os.path.join(HOME,".platformio","penv","Scripts","platformio.exe"),
              os.path.join(HOME,".platformio","penv","bin","pio")):
        if os.path.exists(p): return [p]
    die("PlatformIO not found. Install it (VSCode extension or 'pip install platformio').")

def run(cmd):
    print("  $", " ".join(cmd))
    if subprocess.call(cmd, cwd=ROOT) != 0: die("command failed: "+" ".join(cmd))

pio = find_pio()
print("== building firmware =="); run(pio+["run","-e",ENV])
print("== building UI filesystem =="); run(pio+["run","-e",ENV,"-t","buildfs"])

B = os.path.join(ROOT,".pio","build",ENV)
for f in ("bootloader.bin","partitions.bin","firmware.bin","littlefs.bin"):
    if not os.path.exists(os.path.join(B,f)): die(f+" missing from "+B)

boot0 = glob.glob(os.path.join(HOME,".platformio","packages",
        "framework-arduinoespressif32*","tools","partitions","boot_app0.bin"))
if not boot0: die("boot_app0.bin not found in ~/.platformio/packages")
esptool = glob.glob(os.path.join(HOME,".platformio","packages",
          "tool-esptoolpy*","esptool.py"))
if not esptool: die("esptool.py not found in ~/.platformio/packages")

out = os.path.join(HERE,"web","trace-factory.bin")
print("== merging factory image ==")
run([find_penv_python(), esptool[0], "--chip","esp32","merge_bin","-o",out,
     "--flash_mode","dio","--flash_freq","40m","--flash_size","4MB",
     "0x1000",  os.path.join(B,"bootloader.bin"),
     "0x8000",  os.path.join(B,"partitions.bin"),
     "0xe000",  boot0[0],
     "0x10000", os.path.join(B,"firmware.bin"),
     "0x2F0000",os.path.join(B,"littlefs.bin")])
shutil.copy(out, os.path.join(HERE,"dist","trace-factory.bin")) if os.path.isdir(os.path.join(HERE,"dist")) else os.makedirs(os.path.join(HERE,"dist"),exist_ok=True) or shutil.copy(out, os.path.join(HERE,"dist","trace-factory.bin"))
print("\n  OK:", out, f"({os.path.getsize(out)//1024} KB)")
print("  Next: python tools/TRACE-upload.py  (or the 'TRACE: Web flasher' task)")
pause()
