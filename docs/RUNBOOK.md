# LO100i (HP DL180 G6) fan-control — handoff runbook

**Goal:** the 4 chassis fans on an HP ProLiant DL180 G6 (LO100i BMC v4.26, ServerEngines
Pilot-II) are locked at ~8,000–9,200 RPM at idle because a Smart Array P410 sits on the PCIe
riser. Owner wants them quiet. This is a **personal homelab server** owned by the operator.

**Current best path: Route A (no firmware flash).** Run `route_a_fan_probe.sh` on the DL180's
own host OS. Everything needed is in this folder.

---

## START HERE — run on the DL180 host (Ubuntu), server POWERED ON, as root
The fan command is gated to the **local host KCS channel** (`/dev/ipmi0`), NOT the LAN — LAN
ipmitool was already proven not to reach it. So this must run on the DL180 itself.

```bash
sudo apt-get install -y ipmitool
sudo modprobe ipmi_devintf ipmi_si        # creates /dev/ipmi0
chmod +x route_a_fan_probe.sh

sudo ./route_a_fan_probe.sh               # baseline sensors (read-only)
sudo ./route_a_fan_probe.sh --reset       # DO THIS FIRST: zero-risk BMC cold-reset test
sudo ./route_a_fan_probe.sh --probe       # find the OEM fan command (safe invalid-index oracle)
# after a probe hit:
SETFAN_NETFN=0x.. SETFAN_CMD=0x.. sudo -E ./route_a_fan_probe.sh --set 0 <value>
```

### Safety rails already built in (do not remove)
- `--probe` sends fan index **0xFF (invalid)** so a matching handler returns completion code
  **0xC7 before changing anything**. It re-reads FAN1 between every call and **aborts if a fan
  moves**. Grep output/log for `FAN-HANDLER HIT`.
- `--set` has a **120s auto-revert** (`mc reset cold`) so a wrong/too-low value self-heals.
- NEVER set a fan value to 0 blindly; step down and watch RPM + temps.
- `--reset` is the safest, highest-value first move (a DL160 G5 report dropped fans 8000→3200
  after a BMC cold reset; matches our model that the floor is a runtime setpoint not re-asserted
  until the next POST). If it works, re-issue at boot via cron/systemd.

### Two known unknowns the probe resolves / may need iteration on
1. **NetFn/Cmd envelope** — the probe searches for it. If NO `FAN-HANDLER HIT`, the payload
   layout is slightly off: the setfan request body is `[selector=0x20][subcmd=0x01][idx][u32 value LE]`
   routed by an OEM NetFn/Cmd we don't know. Iterate the NetFn/Cmd set and/or payload offsets.
2. **Setpoint scale** (value→RPM) — unknown until `--set` testing; hence auto-revert.

---

## How the fan control works (from decompilation — see FINDINGS.md for full detail)
- Firmware is **ARM Thumb**, load base **0x08831200**. Image checksum is a plain 32-bit additive
  sum @ file 0x30014 — **no crypto/signature** (recompute with `lo100img.py`).
- Fan controller = **integrated Pilot-II hardware monitor**, MMIO base **0x40428040** (indexed
  register interface, checksum/commit byte at +0x1f). Tach readback at 0x40426xxx.
- **The 8000 RPM floor is NOT a BMC constant** — it is a setpoint supplied by the requester
  (host BIOS over KCS). OEM dispatcher 0x0888567c: selector `(cmd>>2)==8` → fan family;
  sub-cmd 1/2 = setfan (handlers 0x0884f740 / 0x0884f802); value comes straight from the request.
- There is a MODE system (0x8855d8e: auto / manual-override @0x08c5a8c0).
- Config/P410 detect: 0x088557cc reads MMIO 0x4010010c bit8 + I2C dev 0x62 → flag 0x08c414d0.

---

## Fallback: Route B (firmware patch) — only if Route A fails, and only with an SPI backup
- Patch point: **0x0884f7c0** (`ldr r2,[sp,#0xc]` just before `bl 0x8855892`) — cap/override the
  incoming setpoint; OR force mode to manual with a low override value.
- Tooling: `se000001_payload.bin` (payload at base 0x08831200) + `ghidra_import.sh` +
  `ghidra_fan_hunt.py` (Ghidra headless, processor ARM:LE:32, Thumb).
- After any edit, recompute the SE000001 checksum:
  `python lo100img.py patch <orig LdrImage.bin> out.bin --set 0xOFFSET=HEX`  then `verify out.bin`.
- **DO NOT flash a modified LdrImage.bin without a full CH341A/flashrom dump of the BMC SPI chip
  first.** A bad BMC image has no recovery on LO100i except external reflash.

## Repro the analysis environment (Windows)
- Original firmware: `...\CP021014\LdrImage.bin` (2,270,208 bytes) + `lo100flash`.
- Python venv with `capstone` + `pyelftools`. All `*.py` here take the LdrImage.bin path as argv[1].
- Key scripts: `thumb_mmio.py` (MMIO map), `duty_writers.py`, `trace_setpoint.py`, `find_netfn.py`,
  `setfan_detail.py` (command decode), `lo100img.py` (checksum verify/patch).
