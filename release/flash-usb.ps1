# Flash the ESP32 fan controller over USB from Windows, KEEPING saved settings (NVS).
# Usage:  .\flash-usb.ps1 -Port COM5            (add -NoBle for the no-Bluetooth image; newest image is used)
# Find the port in Device Manager (Silicon Labs CP210x) or with: arduino-cli board list
param([Parameter(Mandatory=$true)][string]$Port, [switch]$NoBle)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$pat  = if ($NoBle) { "esp32fan-v*-noble.bin" } else { "esp32fan-v*.bin" }
$bin  = Get-ChildItem (Join-Path $here $pat) | Where-Object { $NoBle -or $_.Name -notmatch "noble|merged" } | Sort-Object Name | Select-Object -Last 1 -ExpandProperty FullName
if (-not $bin) { throw "no esp32fan-v*.bin found next to this script" }
Write-Host "Flashing $bin"
$esptool = Get-ChildItem "$env:LOCALAPPDATA\Arduino15\packages\esp32\tools\esptool_py\*\esptool.exe" | Select-Object -First 1 -ExpandProperty FullName
if (-not $esptool) { throw "esptool.exe not found under Arduino15; pip install esptool and use 'esptool' instead" }

# otadata (0xE000, 8 KB) selects which app slot boots; clearing it makes the bootloader use app0,
# which is where we write the new image. NVS at 0x9000 is untouched, so WiFi/password/curve survive.
& $esptool --chip esp32 --port $Port --baud 460800 erase-region 0xE000 0x2000
& $esptool --chip esp32 --port $Port --baud 460800 write-flash 0x10000 $bin
Write-Host "`nDone. The board reboots into the new firmware; open http://esp32fan.local/ in ~15 s."
