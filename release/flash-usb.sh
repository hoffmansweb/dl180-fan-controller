#!/bin/bash
# Flash the ESP32 fan controller over USB from the DL180 host (Linux), KEEPING saved settings (NVS).
# Copy this script and the esp32fan-v*.bin image to the server, then:  sudo ./flash-usb.sh [/dev/ttyUSB0] [image.bin]   (default: newest esp32fan-v*.bin here)
set -e
PORT="${1:-$(ls /dev/ttyUSB* 2>/dev/null | head -1)}"
BIN="${2:-$(ls "$(dirname "$0")"/esp32fan-v*.bin 2>/dev/null | grep -v -e noble -e merged | sort -V | tail -1)}"
[ -n "$PORT" ] || { echo "no /dev/ttyUSB* found"; exit 1; }
[ -f "$BIN" ] || { echo "image not found: $BIN"; exit 1; }
command -v esptool >/dev/null 2>&1 || command -v esptool.py >/dev/null 2>&1 || pip3 install --user esptool
ESPTOOL=$(command -v esptool || command -v esptool.py)

# stop whatever is feeding telemetry on the port while we flash
systemctl stop esp32-agent 2>/dev/null || true
systemctl stop send_temp 2>/dev/null || true
pkill -f send_temp.sh 2>/dev/null || true
sleep 1

# otadata (0xE000) selects the boot slot; clearing it boots app0 where the new image goes. NVS (0x9000) is kept.
"$ESPTOOL" --chip esp32 --port "$PORT" --baud 460800 erase-region 0xE000 0x2000 \
  || "$ESPTOOL" --chip esp32 --port "$PORT" --baud 460800 erase_region 0xE000 0x2000
"$ESPTOOL" --chip esp32 --port "$PORT" --baud 460800 write-flash 0x10000 "$BIN" \
  || "$ESPTOOL" --chip esp32 --port "$PORT" --baud 460800 write_flash 0x10000 "$BIN"

systemctl start esp32-agent 2>/dev/null || systemctl start send_temp 2>/dev/null || true
echo "Done. The board reboots into the new firmware; open http://esp32fan.local/ in ~15 s. Restart the telemetry feeder if it is not a service."
