# Route B — fan setpoint patch (DONE, ready to flash)

## The finding (scale)

- The fan setpoint is a **tach-period count** written to the Pilot-II HWM regs
  `0x40428049..0x4c` (little-endian, then a checksum commit byte at +0x1f).
- Valid range: **`value >= 0x10000` (65536)** (validator `0x8855e12`: `cmp value,#0x10000; blo -> invalid`).
- **Higher value = longer period = SLOWER fan (quieter).** The BIOS commands a
  low value near the minimum → ~12,000 RPM (P410-on-riser "keep it cool" floor).

## The patch

Point: `setFanA` value assembly, at `0x0884f794` (file offset `0x04e5ac`).

Original (4 bytes): `0b 06 18 43` = `lsls r3,r1,#0x18; orrs r0,r3`
Patched (4 bytes): `20 20 00 03` = `movs r0,#0x20; lsls r0,r0,#12`  → forces `r0 = 0x20000`

This forces the stored setpoint to **0x20000 (131072) = 2× the minimum ≈ half speed
(~6000 RPM)**. No literal pool needed, and `0x20000 >= 0x10000` so it passes the
range validator.

Checksum recomputed → **`LdrImage.fanfix.bin`** (valid, lo100flash accepts).

## Value iteration (change the `movs r0,#N` byte only)

The value is `N << 12`. To re-generate with a different speed:

| Target (rough) | value  | patch bytes  |
|---|---|---|
| ~8000 RPM  | 0x18000 | `20 18 00 03` |
| ~6000 RPM (current) | 0x20000 | `20 20 00 03` |
| ~4000 RPM  | 0x30000 | `20 30 00 03` |
| ~3000 RPM  | 0x40000 | `20 40 00 03` |

Re-patch: `python lo100img.py patch CP021014\LdrImage.bin out.bin --set 0x4e5ac=HEX`
then `python lo100img.py verify out.bin`.

## Flash procedure (NON-NEGOTIABLE ORDER)

1. **CH341A + flashrom dump the BMC SPI chip FIRST.** Save the stock dump.
   A bad BMC image has NO recovery on LO100i except external reflash — the dump
   is the only rollback.
2. Flash `LdrImage.fanfix.bin` with `lo100flash` (the tool extracted alongside
   `LdrImage.bin`).
3. Power on, watch `ipmitool sdr type Fan` + `sdr type Temperature`.
4. If too slow/hot → re-flash with a lower `N` (0x18000). If still loud → higher
   `N` (0x30000/0x40000).

## Caveats

- 0x20000 is a **first guess**; the exact value→RPM constant (HWM clock × fan
  pole count) is not in the firmware, so confirm on hardware.
- The patch is **permanent** (no auto-revert like the runtime setpoint) — hence
  the mandatory SPI backup.
