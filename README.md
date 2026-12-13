# DL180 G6 Fan Controller (ESP32)

A quiet, temperature-controlled fan driver for the HP ProLiant **DL180 G6**'s four
chassis fans. An ESP32 takes over the fans' PWM lines and drives them from a
temperature curve, with a web dashboard, BLE, and per-fan control.

> Firmware **v2.2.0** · ESP32 (Arduino core 3.3.x) · `no_fs` partition (2 MB app) · NimBLE

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE) ![Platform](https://img.shields.io/badge/platform-ESP32-informational) ![Release](https://img.shields.io/badge/release-v2.2.0-success)

## Screenshots

| Dashboard | Settings | System |
|---|---|---|
| ![Dashboard](Github/Screenshot%202026-12-13%20163904.png) | ![Settings](Github/Screenshot%202026-12-13%20164003.png) | ![System](Github/Screenshot%202026-12-13%20164036.png) |

---

## The problem it solves

The DL180 G6's LO100i BMC (ServerEngines Pilot-II) locks the four chassis fans at
~8,000–9,200 RPM at idle whenever a Smart Array P410 card is present, because the
BIOS posts a high fan floor over a proprietary channel that `ipmitool` cannot reach.
The result is a constantly-loud server.

This controller bypasses the BMC entirely: it cuts the fans' PWM wires and drives
them from the ESP32, ramping speed off the real system temperature. The BMC still
monitors the fans' tach lines, so fan-failure detection and shutdown protection
remain intact.

*(The reverse-engineering of the BMC that led to this is in [docs/FINDINGS.md](docs/FINDINGS.md) and
[docs/RUNBOOK.md](docs/RUNBOOK.md) — not required to build or use the controller.)*

---

## Hardware

- **ESP32** dev board (Silicon Labs CP210x USB-serial), powered by the server's own
  USB port (5 V + serial telemetry in one cable).
- **4× AVC 2B06038B12G** fans (13,500 RPM / 58 dBA stock).
- Each fan's PWM line (yellow, pin 5 of the 6-pin header) is **cut from the board**
  and wired to an ESP32 GPIO configured as **open-drain**. Fan ground is common via
  the USB cable. Tach stays connected to the board.

| Function           | GPIO |
|--------------------|------|
| FAN1 PWM (open-drain) | 5  |
| FAN2 PWM (open-drain) | 18 |
| FAN3 PWM (open-drain) | 4  |
| FAN4 PWM (open-drain) | 19 |
| Buzzer (optional, active) | 27 |

PWM is **25 kHz**, 10-bit resolution (duty `0..1023`). Duty `0` = min speed,
`1023` = full speed. When the ESP32 has no power the open-drain pins float high,
so the fans **fail safe to full speed**.

---

## Architecture

```
DL180 host (Ubuntu)                    ESP32                            Fans
  ipmitool sdr                            │
      │                                   │
      ▼                                   ▼
 send_temp.sh ── USB serial ──►  parse (T:/t:/f:/v:/p:/l:) ──► temp curve ──► 25 kHz PWM ──► 4 fans
      ▲                                                                           ▲
      └─────────────────────────── web dashboard (WiFi) + BLE (NimBLE) ───────────┘
```

- The **server** reads sensors with `ipmitool` (and `/proc/loadavg`) and streams them
  to the ESP32 over USB serial (`send_temp.sh`, run as a systemd service).
- The **ESP32** computes the target duty from a configurable temperature curve and
  drives the fans. If telemetry stops, it falls back to a safe duty.
- The **dashboard** (WiFi) and **BLE** provide monitoring and control; both need no
  changes to the server.

Fan control runs **independently of the network** — the fans keep following the
curve even if WiFi is down.

---

## Features

- **Temperature curve** — `cool °C → idle duty`, `hot °C → 100%`, linear between.
  Configurable from the dashboard (draggable graph) or serial.
- **Ramp smoothing + hysteresis** — duty eases toward its target (no lurching),
  and a 0.5 °C dead-band prevents hunting.
- **Manual + per-fan duty** — one slider for all four, or independent per-fan
  control; remembered across reboots.
- **Fan-failure detection** — a fan stuck near 0 RPM for 15 s forces all fans to
  100% and raises an alert.
- **Fail-safe** — temperature above a threshold forces 100% regardless of mode.
- **Password auth** — first-run password setup, SHA-256 + session token, login
  lockout after repeated failures. All control/settings endpoints require auth.
- **Push notifications** — Pushbullet (token configured in the dashboard).
- **Buzzer** — optional beeps on fan-failure / fail-safe / alert.
- **Quiet hours** — automatically caps the fan curve during a configured time
  window (NTP-synced, UTC offset).
- **Static IP + AP fallback** — set a static IP, or it opens a setup access point
  if WiFi can't connect.
- **Watchdog** — hardware task watchdog; fed during OTA so network uploads work.
- **BLE (NimBLE)** — monitor temp/duty/mode/fans and control from a phone.
- **OTA** — web upload (HTTP) and ArduinoOTA; settings are kept.
- **PWA** — add-to-home-screen on mobile.

---

## Repository layout

```
esp32_fan_controller/
├── serial_control/           # the firmware (Arduino sketch)
│   ├── serial_control.ino    # main sketch
│   ├── dash.html             # the dashboard (edit this, not dash_html.h)
│   ├── dash_html.h           # auto-generated (gzip) — do not edit
│   ├── build_dash.py         # dash.html → dash_html.h (gzip)
│   └── build.ps1             # build + copy release images
├── release/                  # prebuilt binaries + flash helpers
│   ├── esp32fan-v2.2.0.bin           # app image (BLE)
│   ├── esp32fan-v2.2.0-noble.bin     # app image (BLE compiled out)
│   ├── esp32fan-v2.2.0-merged.bin    # full 4 MB flash image (USB only)
│   ├── flash-usb.ps1 / flash-usb.sh  # USB flash helpers (keep NVS)
│   └── README.md             # release notes
├── host/                     # esp32_agent.py + systemd unit + install.sh (two-way link, v2.2+)
├── send_temp.sh              # older one-way telemetry feeder (still works)
├── ipmi_bridge.ps1           # older Windows reference bridge
├── esp32_fan_controller.ino  # v1 reference sketch (deprecated)
├── pwm_control/  wifi_test/  open_drain_test/   # bring-up sketches
├── docs/                     # BMC reverse-engineering notes (FINDINGS, RUNBOOK, PATCH)
├── Github/                   # dashboard screenshots
```

---

## Prerequisites (to build)

- `arduino-cli` (any recent), with the **esp32** core **3.3.x** installed.
- **NimBLE-Arduino** 2.x library.
- Python 3 (for `build_dash.py`).

The build targets `esp32:esp32:esp32:PartitionScheme=no_fs`
("No FS 4 MB, 2 MB APP ×2"), which gives a 1.94 MB app partition and keeps OTA.
BLE can be compiled out with `#define ENABLE_BLE 0` in `serial_control.ino`
(saves ~120 KB flash / ~40 KB RAM); the dashboard then shows BLE as unavailable.

---

## Build

```powershell
cd esp32_fan_controller\serial_control
.\build.ps1              # regenerates dash_html.h, compiles, copies to ..\release\
```

`build.ps1` runs `build_dash.py` (compresses `dash.html` → `dash_html.h`), compiles,
and copies `esp32fan-vX.Y.Z.bin` + `esp32fan-vX.Y.Z-merged.bin` into `..\release\`.
Bump `#define FW_VERSION` in the sketch to publish a new version.

---

## Flashing

### Fresh install / upgrading from v1 — USB (once)

The v1 firmware had a watchdog bug that reset the board mid-upload, so the first
upgrade to v2 must be over USB. The flash helpers **keep NVS** (curve, WiFi,
password, profiles, quiet-hours all survive):

- **From the DL180 host (board stays plugged into the server):**
  copy `release/flash-usb.sh` and `esp32fan-v2.2.0.bin` to the server, then
  `sudo ./flash-usb.sh`. It stops the telemetry feeder, flashes, restarts it.
- **From this Windows PC:** plug the board in, find the COM port with
  `arduino-cli board list`, then `.\release\flash-usb.ps1 -Port COM5`.

Fans run at 100% for the ~10 s of flashing/boot, then return to the saved mode.

### Later upgrades — dashboard

Dashboard → **System → Firmware update**, pick the `esp32fan-vX.Y.Z.bin` app
image, **Upload & flash**. (Or ArduinoOTA, hostname `esp32fan`.)

The `-merged.bin` images are only for a fresh USB flash; they **wipe NVS**.

---

## Server telemetry (`send_temp.sh`)

Install `ipmitool` on the DL180 host and run `send_temp.sh` (as root, via systemd):

```bash
sudo apt-get install -y ipmitool
sudo modprobe ipmi_devintf ipmi_si        # creates /dev/ipmi0
sudo cp send_temp.sh /usr/local/bin/send_temp.sh
sudo chmod +x /usr/local/bin/send_temp.sh
```

Example systemd unit (`/etc/systemd/system/send_temp.service`):

```ini
[Unit]
Description=Send IPMI temps to ESP32 fan controller
After=multi-user.target

[Service]
Type=simple
ExecStart=/usr/local/bin/send_temp.sh
Restart=always
RestartSec=5

[Install]
WantedBy=multi-user.target
```

```bash
sudo systemctl daemon-reload && sudo systemctl enable --now send_temp.service
```

`send_temp.sh` auto-detects the ESP32's CP210x USB-serial port and reconnects if the
board is replugged.

---

## Host agent and server control (v2.2+)

`host/esp32_agent.py` replaces `send_temp.sh`. It sends the same telemetry plus host
stats, and makes the USB link two-way so the dashboard's **System → Server** card can
act on the server. Install on the host (as root):

```bash
sudo bash host/install.sh          # installs the agent + systemd unit, disables send_temp.service
sudo nano /etc/esp32-agent.conf    # ALLOW_POWER, ALLOW_BMC_RESET, SERVICES, SCRIPT_DIR
sudo systemctl restart esp32-agent
```

Then enable **Allow server control** under Settings → Device on the controller. Both
gates must be open before a command runs, and the agent only ever executes its fixed
allowlist: `ping`, `shutdown`, `reboot`, `bmc_reset`, `service:<unit>:<start|stop|restart>`
for units named in `SERVICES`, and `script:<name>` for executables in `SCRIPT_DIR`.
Results come back over the same link and are shown in the dashboard.

## Serial protocol (server → ESP32, 115200 8N1)

One record per line. The ESP32 also accepts a curve retune over the same link.

| Line | Meaning |
|------|---------|
| `T:<temp>` | hottest temperature → drives the fan curve |
| `t:<name>:<temp>` | a named temperature sensor (info) |
| `f:<name>:<rpm>` | a fan RPM reading (info, also used for fan-fail) |
| `v:<name>:<volts>` | a voltage reading (info) |
| `p:<watts>` | power draw (info) |
| `l:<load>` | 1-min load average (info) |
| `S:<cool>:<hot>:<dc>` | retune the curve (saved to NVS) |

---

## Web dashboard

Served at `http://esp32fan.local/` (mDNS) or the device IP. First visit asks you to
set an admin password; after that every control/settings request needs the session
token (kept in browser `localStorage`).

Tabs: **Dashboard** (gauges, trend, fans, sensors, voltages), **Control**
(curve editor, mode, per-fan sliders), **Settings** (WiFi, fail-safe, alerts,
push, buzzer, quiet hours, static IP, profiles, accent), and **System**
(firmware upload, log, reboot).

The UI is a single `dash.html` (theme/unit/accent persist per-browser). It polls
`/status` (2 s) and `/hist` (5 s) and renders via canvas.

---

## HTTP API

Every endpoint except `/`, `/manifest.json`, `/auth`, and `/login` requires auth:
send the session token as header `X-Token: <token>` **or** query `?t=<token>`.
`GET` and `POST` both work; parameters may be query or `x-www-form-urlencoded`.

| Endpoint | Params | Notes |
|----------|--------|-------|
| `/` | — | dashboard (gzip, ETag-cached) |
| `/manifest.json` | — | PWA manifest |
| `/auth` | — | `{set:true\|false}` |
| `/login` | `pass` | returns `{ok:true,token}` |
| `/logout` | — | invalidates token |
| `/password` | `pass` | change admin password |
| `/status` | — | full JSON telemetry |
| `/hist` | — | trend history |
| `/log` | — | ring-buffer log |
| `/duty` | `d`, `f`(0-3 optional) | manual duty (all, or one fan) |
| `/auto` | — | back to auto |
| `/curve` | `cool`, `hot`, `dc` | retune curve |
| `/profile` | `save`/`load`/`list` | 4 saved curves |
| `/failsafe` | `t` | fail-safe temp |
| `/alert` | `t`, `buzzer` | alert temp + buzzer |
| `/buzzer` | `on` | legacy buzzer toggle |
| `/quiet` | `on`, `start`, `end`, `cap`, `tz` | quiet hours |
| `/push` | `token`, `t` | Pushbullet token + alert temp |
| `/wifi` | `ssid`, `pass` | new creds (reconnects) |
| `/static` | `ip`, `gw`, `mask` | static IP (reboots) |
| `/reboot` | — | reboot |
| `/update` | multipart `firmware` | OTA app image (POST) |

---

## BLE (NimBLE)

Advertises as `esp32fan`, service UUID `0xFFE0`:

| Characteristic | Type | Purpose |
|----------------|------|---------|
| `0xFFE1` | Read + Notify | temperature |
| `0xFFE2` | Read + Notify | duty (primary) |
| `0xFFE3` | Read + Notify | mode (`AUTO` / `MANUAL` / `FAILSAFE` / `FANFAIL`) |
| `0xFFE4` | Write | command |
| `0xFFE5` | Read + Notify | fan RPMs (`name:rpm,...`) |
| `0xFFE6` | Read + Notify | `ssid=…,ip=…,rssi=…` |

Command (`0xFFE4`): `AUTO`, `FULL`, a number `0..1023` (all fans), or `f<N>=<d>`
(fan N only).

---

## Configuration (NVS namespace `fanctl`)

Stored in NVS, survive reboot and OTA. Managed through the dashboard; listed here
for completeness.

| Key | Meaning | Default |
|-----|---------|---------|
| `t_cool` / `t_hot` / `duty_cool` | curve | 50 / 70 / 256 |
| `failsafe` / `alerttemp` | thresholds (°C) | 85 / 80 |
| `manual` / `md0..md3` | manual mode + per-fan duty | false / 512 |
| `ssid` / `pass` | WiFi | `YOUR_WIFI_SSID` / — |
| `adminpass` | SHA-256 of admin password | — (first run sets it) |
| `pushtoken` | Pushbullet token | — |
| `buzzer` | buzzer enable | false |
| `quieton` / `qstart` / `qend` / `qcap` / `tzoffset` | quiet hours | off / 22 / 7 / 400 / 0 |
| `staticon` / `staticip` / `staticgw` / `staticmask` | static IP | off |
| `p0_*` .. `p3_*` | 4 curve profiles | empty |

---

## Troubleshooting

- **"Nothing responds" after a flash** — the session token resets on reboot.
  Hard-refresh the page (Ctrl+F5) and log in again.
- **Fans forced to 100%** — check the dashboard banners: **fan failure** (a fan
  reads ~0 RPM) or **fail-safe** (temperature above threshold). The log
  (`/log`, System tab) says which.
- **No temperature / "running fallback"** — the server's `send_temp.service`
  isn't running or `ipmitool` can't open `/dev/ipmi0` (`modprobe ipmi_devintf ipmi_si`).
- **Can't reach the dashboard** — after 2 min without WiFi the ESP32 opens the AP
  **`esp32fan-setup`** (password `esp32fan`) at `http://192.168.4.1` to fix network
  settings.
- **OTA fails** — use USB (flash helpers) if the WiFi signal is weak; USB is the
  reliable path.

---

## Contributing

Issues and pull requests are welcome. Edit `serial_control/dash.html` (never `dash_html.h`), run `build_dash.py`, bump `FW_VERSION`, and make sure both the Bluetooth and `-DENABLE_BLE=0` builds compile.

## License

[MIT](LICENSE). The HP LO100i firmware analysed in `docs/` is HPE property and is not included in this repository.
