# ESP32 fan controller — release files

| File | What it is | How to load it |
|---|---|---|
| `esp32fan-v2.2.0.bin` | App image, with Bluetooth (current) | Dashboard → **System → Firmware update**, or ArduinoOTA (`esp32fan`) |
| `esp32fan-v2.2.0-noble.bin` | App image, Bluetooth compiled out (smaller, more free RAM) | same |
| `esp32fan-v2.2.0-merged.bin` | Full 4 MB flash image, with Bluetooth | USB only: `esptool --chip esp32 -p COMx write_flash 0x0 esp32fan-v2.2.0-merged.bin` |
| `esp32fan-v2.2.0-noble-merged.bin` | Full 4 MB flash image, no Bluetooth | USB only, same command |

## Upgrading from v1 (the firmware running now): USB once, OTA after that

The v1 firmware has a watchdog bug: its loop task is bound to a 5 s timeout, and an HTTP or ArduinoOTA upload blocks the loop for longer than that, so the board resets partway through every network upload (the dashboard shows "Upload failed (network)" and the device log shows a fresh boot). This first upgrade therefore has to go over USB. v2 feeds the watchdog during uploads, so later upgrades work from the dashboard.

Both helpers keep NVS, so the curve, WiFi, admin password, profiles and quiet hours survive:

- **From the DL180 host (board stays plugged into the server):** copy `flash-usb.sh` and `esp32fan-v2.2.0.bin` over, then `sudo ./flash-usb.sh`. It stops the telemetry feeder, flashes, and starts it again.
- **From this Windows PC:** plug the board in, find the COM port (`arduino-cli board list`), then `.\flash-usb.ps1 -Port COM5`.

Either way the fans run at 100% for the ~10 s of flashing and boot, then return to the saved mode. Open http://esp32fan.local/ afterwards and hard-refresh once (Ctrl+F5).

## Upgrading from v2.0.0 or later

Use the dashboard: **System → Firmware update**, pick `esp32fan-v2.2.0.bin`, **Upload & flash**. Settings are kept.

## Later upgrades (v2 and up)

Dashboard → **System → Firmware update**, pick the `.bin` app image, **Upload & flash**. The merged images are only for a fresh USB flash and wipe NVS (settings).

## Recovery

If the controller cannot join WiFi for 2 minutes it opens an access point **esp32fan-setup** (password `esp32fan`). Connect to it, open http://192.168.4.1, and fix the network under **Settings → WiFi**. The fans keep following the curve the whole time.

## Rebuilding

From `esp32_fan_controller/serial_control`: `.\build.ps1` (needs `arduino-cli`, the esp32 core 3.3.x and NimBLE-Arduino 2.x). Add `-Port COM5` to flash over USB.
