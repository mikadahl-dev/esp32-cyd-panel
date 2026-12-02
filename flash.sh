#!/bin/bash
# Flasht die Firmware per USB. Nur ROM-Loader (--no-stub) und 115200 Baud – robust auch über USB/IP,
# wo der Stub-Flasher Pakete verliert. Dauer ca. 3 min. Aufruf: ./flash.sh [/dev/ttyUSB0]
set -euo pipefail
cd "$(dirname "$0")"
PORT=${1:-/dev/ttyUSB0}
.venv/bin/pio run -e cyd
.venv/bin/esptool -p "$PORT" -b 115200 --no-stub write-flash -z \
  0x1000 .pio/build/cyd/bootloader.bin 0x8000 .pio/build/cyd/partitions.bin 0xe000 "$HOME"/.platformio/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin 0x10000 .pio/build/cyd/firmware.bin
