# LO100i 4.26 (DL180 G6) firmware RE — findings

## Integrity (SOLVED, no lock)
- `lo100flash`: zero crypto imports. Only content gate = **32-bit additive sum** at image `base+0x14`
  over the payload bytes. Proven: computed == stored (`0x0CB46389`). Recompute with `lo100img.py`.
- SE000001 header @ file 0x30000: magic(8) | ver(8) | size u32 @+0x10 (0x1FA3E8) | checksum u32 @+0x14 | payload @+0x18.
- Payload = ARM/**Thumb**, load base **0x08831200**, entry 0x08831250. (vaddr = 0x08831200 + fileoff - 0x30018)

## Firmware is THUMB
- 5563 Thumb `push{..,lr}` prologues vs 63 ARM. Only startup is ARM. Analyze in Thumb mode.

## Fan controller = Pilot-II INTEGRATED hardware monitor (NOT an external SMBus chip)
MMIO peripheral window 0x40xxxxxx. Fan/HWM block based at **0x40428040** (plus 0x40425000 / 0x40426000).

### 0x40428040 register map (reverse-engineered)
| offset | role |
|---|---|
| +0x00 | control (written 4) |
| +0x02..+0x07 | 6 config bytes (init-time) |
| +0x09..+0x0c | **setpoint/limit group A** (32-bit, via setter 0x08867e3c) |
| +0x0d | byte (written 0x80=128) |
| +0x0e | bit-field / enable (RMW, setBit 0x08867f88) |
| +0x10..+0x13 | **setpoint/limit group B** (via setter 0x08867ea2) |
| +0x14..+0x17 | **setpoint/limit group C** (via setter 0x08867f08) |
| +0x1f | **checksum/commit byte** = -(sum of block), written after every update (helper 0x889e11e) |
- 0x40426xxx block (regs ~+0x1500) = tach / readback side.
- Interface: write setpoint bytes -> recompute +0x1f checksum (two's-complement-to-zero) -> commit.

### Key functions
- 0x08867e3c / 0x08867ea2 / 0x08867f08 — generic HWM setters (value in r0 -> reg group + checksum)
- 0x08867f88 — set/clear a bit in +0x0e
- 0x0884f802 — command handler: param<4 (cc 0xc7), 32-bit value -> fan-state struct 0x08c58c8c -> HWM
- 0x08842fb2 — 0x40410000 master (separate bus; DIMM/PSU, not the chassis fans)
- 0x0883b1c8 — 0x40425026 bit-banged strobe

### Fan state / config structs (RAM)
0x08c40000, 0x08c44828, 0x08c542b4, 0x08c58c8c, 0x08c8193c, 0x08c8194c

## Confirmed on live hardware (user, 192.168.1.152, fw 4.26)
- Fans locked ~8000-9223 RPM at idle; raw Get-Sensor-Reading 0x1b-0x1e for FAN1-4 (all together).
- SDR lower-critical = 0 (no threshold floor). Floor is pure firmware control policy.
- No CLP `set`, no working `oemhp pwm/fan`, no standard IPMI fan setter. All runtime levers dead.

## OPEN (needs Ghidra decompiler)
- The exact idle-floor constant and the P410-on-riser conditional that raises it.
  Entry points for the hunt: the periodic task that reads tach (0x40426xxx) and calls the
  0x08867e3c/ea2/f08 setters; follow structs 0x08c542b4 / 0x08c58c8c. Patch the branch/constant,
  recompute SE000001 checksum (lo100img.py), flash ONLY with a CH341A SPI backup in hand.

## Fan command subsystem (DECOMPILED)
- OEM dispatcher 0x0888567c: gate [req+0x2b] in {3,0x12,0x16,0x1b}; selector=(cmdbyte>>2);
  selector==8 -> fan/thermal family; sub-cmd [req+3] 0..7 via jump table @0x08885854:
    1 -> 0x0884f740 setFanA (setpoint = 32-bit value straight from request -> 0x8855892 -> HWM)
    2 -> 0x0884f802 setFanB
    0,3..7 -> 0x0884f6b8/f906/f9be/fa54/fa7c
- MODE: 0x8855d8e returns 1=auto / 2=manual(override value @0x08c5a8c0) / else err(0x702).
  Validator 0x8855da2 range-checks setpoint vs mode.
- CONFIG/P410 detect: 0x088557cc reads MMIO 0x4010010c bit8 (presence/strap) + I2C dev 0x62,
  stores config 0..4 -> 0x08c414d0 (the flag thermal code gates on).
- FLOOR IS NOT A BMC CONSTANT: it is a setpoint supplied by the requester (host BIOS over KCS,
  gated by [req+0x2b]). Fix options:
   (A) reach the setfan OEM cmd locally via /dev/ipmi0 (KCS) -- exact NetFn/Cmd not statically
       recoverable (dispatcher registered at runtime); experimental.
   (B) firmware patch: force mode to manual w/ low override @0x08c5a8c0, OR cap setpoint r2
       in 0x0884f740 @0x0884f7c0 before bl 0x8855892. Needs setpoint-scale confirmation on HW.
- setfan setpoint load site to patch: 0x0884f7c0  ldr r2,[sp,#0xc]  (then bl 0x8855892)

## DECISIVE UPDATE — Route A (IPMI) is very likely a dead end
Static determination (is_ipmi_reachable.py) + runtime probe results together show:
- The fan command dispatcher 0x0888567c and ALL setfan handlers (0x0884f740/f802/f6b8/f906/
  f9be/fa54/fa7c) are referenced by NOTHING in the uncompressed image: no pointer (any
  alignment), no bl/b.w/blx branch, no IPMI command-table row.
- Runtime probe (other agent): every OEM NetFn 0x2C-0x3F with cmd 0x20-0x23 => timeout / no handler.
- RTOS task table names the threads: IPMI Thread 0x08865e40, OEM Thread 0x08877908, SEL Thread,
  Input Thread, Cfg Act Timer, Event Gen, Console Redir. The fan dispatcher is reached from inside
  a thread via a RUNTIME-built RAM dispatch (or via code in the COMPRESSED blob 0x156000+).
- Dispatcher gate [req+0x2b] in {3,0x12,0x16,0x1b} looks like an internal message-TYPE field,
  not an IPMI NetFn.
CONCLUSION: the fan setpoint is almost certainly delivered over a proprietary BIOS<->BMC channel
(internal mailbox during POST), NOT a standard IPMI command. ipmitool raw cannot reach it. Do NOT
keep brute-forcing NetFns (standard netfns will emit misleading 0xC7/0xC1 and carry real risk).

## REVISED recommendation (do in this order)
1. BMC COLD RESET (zero risk, independent of all the above): route_a_fan_probe.sh --reset.
   Precedent (DL160 G5): fans dropped 8000->3200 after mc reset cold, because the BIOS-commanded
   high setpoint is not re-asserted until the next POST. If it works, re-issue at every boot
   (cron @reboot / systemd oneshot). THIS IS THE BEST QUICK WIN AND WASN'T YET TESTED.
2. If reset doesn't hold: Route B firmware patch (needs CH341A SPI backup). Precise target:
   force fan MODE to manual with a low override, or cap setpoint r2 at 0x0884f7c0 before
   bl 0x8855892. Recompute checksum with lo100img.py. See Ghidra pipeline files.
3. Optional deep path: crack the compressed blob (0x156000+, NOT raw zlib) to recover the
   runtime command registration / BIOS-BMC protocol. High effort, uncertain payoff.
