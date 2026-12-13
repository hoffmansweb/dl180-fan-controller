# ESP32 fan controller changelog

## v2.2.0 (2026-12-13)

- **Two-way host link.** New `host/esp32_agent.py` (stdlib Python, runs as a systemd service, replaces send_temp.sh) keeps sending the same telemetry and adds host name, uptime, memory and root-disk usage, disk temperatures via smartctl, the state of allowlisted systemd services, and a list of scripts. It also executes commands sent back over the serial link.
- **Server control from the dashboard** (System → Server): ping the agent, reset the BMC, reboot or shut down the server, start/stop/restart allowlisted services, run scripts from `/etc/esp32-agent/scripts`. Every destructive action asks for confirmation. Two gates must both be open: "Allow server control" under Settings → Device on the controller, and the matching `ALLOW_POWER` / `ALLOW_BMC_RESET` / `SERVICES` entries in `/etc/esp32-agent.conf` on the server.
- New endpoint `/cmd c= [n= a=]`; `/status` gained a `host` object (agent online, stats, services, scripts, last command result). `/device` gained `hostctl=`.
- Serial protocol additions: `h: u: m: k: s: x:` from the host, `C:<id>:…` to the host, `R:<id>:…` back.

## v2.1.1 (2026-12-13)

- No WiFi credentials are compiled into the firmware any more. A device with no saved network now opens the setup access point `<hostname>-setup` immediately at boot instead of waiting two minutes; enter the network under Settings → WiFi. Devices upgraded in place keep their saved credentials.

## v2.1.0 (2026-12-13)

- **Configurable title and hostname** (Settings → Device). The title is shown in the page tab, header and login card, and in the PWA manifest. The hostname drives mDNS (`<name>.local`), the WiFi/DHCP hostname, ArduinoOTA and the Bluetooth name, and the setup access point becomes `<name>-setup`. Changing the hostname reboots the controller; the dashboard redirects to the new address. Stored in NVS keys `title` / `hostname`; defaults stay "DL180 Fan Controller" / `esp32fan`.
- New endpoint `/device title= hostname=`; `/status` gained `title` and `hostname`.

## v2.0.0 (2026-12-13)

Rewrite of `serial_control.ino` (the previous version is kept as `serial_control.ino.v1.bak`).

### Reliability fixes
- **Watchdog was misconfigured.** The old `esp_task_wdt_init` call failed silently (the core had already started the watchdog at 5 s), so the loop task was bound to a 5 s timeout while the loop could block for longer: Pushbullet TLS (3 s+), `getLocalTime` (1 s per pass with quiet hours on), buzzer delays, and an OTA upload. Now reconfigured to 15 s, every blocking call is gone, and the OTA upload feeds the watchdog as it streams.
- **Pushbullet runs in its own task**, so a slow or unreachable API never stalls fan control or the web UI.
- **Quiet-hours check is non-blocking** (`time()`/`localtime_r` instead of `getLocalTime` with a 1 s wait).
- **Buzzer is non-blocking** (state machine instead of `delay`).
- **Hysteresis bug.** The old code "held" the current duty when the temperature moved less than 0.5 °C, so after a telemetry dropout or a manual→auto switch the fans could stick at the wrong duty until the temperature drifted. The auto target is now a proper state that is recomputed whenever it is invalid.
- **Fan-fail detection only trusts live telemetry.** Stale fan readings can no longer latch the fans at 100% after the host stops sending.
- **WiFi reconnect no longer fights the driver's auto-reconnect**, GOT_IP work is done from the loop (mDNS re-announces on every reconnect), and after 2 minutes without a connection a setup access point opens so wrong credentials are recoverable without a serial cable.
- **NVS writes are debounced** (manual duty commits 1.5 s after the last slider move instead of on every move) and committed before any reboot.
- Reboot / WiFi-change / static-IP handlers reply first and act from the loop; no `delay()` inside HTTP handlers.
- Corrupt or out-of-range settings in NVS are sanitised at boot so a bad curve can never leave the fans off.

### Speed / memory
- Dashboard is served gzipped straight from flash (52 KB → 15.8 KB per page load, with ETag so reloads are 304). The old build copied the 40 KB page into heap at boot.
- JSON is built in a fixed buffer instead of a growing `String` (the old `/status` grew a 9 KB String by `+=` every 2 s).
- History moved to its own `/hist` endpoint, polled every 10 s; `/status` dropped from ~9 KB to ~1.5 KB per poll. History now covers 30 minutes (360 × 5 s) instead of 6.
- Sensor/fan/voltage names use fixed char arrays, the log ring is a fixed buffer, serial input uses a bounded line buffer with a per-pass budget.
- PWM is only written when the duty actually changes.
- Polling pauses while the browser tab is hidden.
- Optional `-DENABLE_BLE=0` build drops Bluetooth for a smaller image.

### Security
- Login is a POST (password no longer in the URL / server log); 5 failures lock login for 30 s.
- Session token is sent as the `X-Token` header (the `?t=` query form still works for scripts).
- OTA upload is rejected at the first byte when unauthenticated; `/log` and `/hist` now require the token.
- Sensor names are sanitised at ingest so a stray quote in an IPMI label cannot break the JSON or inject HTML.
- Admin password can be changed from Settings.

### UI
- New layout with three tabs: **Dashboard** (gauges, trend, control, fans, sensors), **Settings** (curve editor, profiles, safety, quiet hours, notifications, WiFi, static IP, appearance) and **System** (device info, firmware update, console, CSV, reboot).
- One control panel: AUTO/MANUAL switch, presets, a master slider, and an optional per-fan mode, with toast confirmation for every action.
- Status banners for fail-safe, fan failure, lost telemetry and setup mode.
- Working light theme (all colours tokenised), accent colours, °C/°F, responsive down to phone width.
- Trend chart has axes, a time span label and gaps where telemetry was missing.
- Fan tiles show RPM, a bar and a 5-minute sparkline; sensor tiles are colour-coded and pulse above the alert threshold.
- Duplicate browser-side alert threshold removed; one device-side alert temperature drives buzzer, push and the optional browser notification.

### API changes (for scripts)
- Responses are JSON `{"ok":true}` / `{"ok":false,"err":"..."}` instead of plain text.
- New: `/hist`, `/alert`, `/password`, `/reboot`. `/buzzer` still works as an alias of `/alert`.
- `/status` gained `ver`, `temp_fresh`, `hot`, `target`, `heap`, `load`, `quiet_now`, `time`, `static_ip/gw/mask`, `ble`, `ap`; lost `hist`.
