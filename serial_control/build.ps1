# Build the DL180 fan controller firmware.
#   1. regenerates dash_html.h from dash.html (gzipped, served from flash)
#   2. compiles with arduino-cli for the plain ESP32 (4 MB, no filesystem partition)
#   3. copies the OTA app image and the full flash image to ..\release\
#
# Requires: arduino-cli (scoop install arduino-cli), esp32 core 3.3.x, NimBLE-Arduino 2.x.
# Usage:    .\build.ps1            build only
#           .\build.ps1 -Port COM5 build and flash over USB serial
param([string]$Port = "")

$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$fqbn = "esp32:esp32:esp32:PartitionScheme=no_fs"
$libs = Join-Path $env:USERPROFILE "OneDrive\Documents\Arduino\libraries"
if (-not (Test-Path $libs)) { $libs = Join-Path $env:USERPROFILE "Documents\Arduino\libraries" }

Push-Location $here
try {
  python -I build_dash.py
  arduino-cli compile -b $fqbn --libraries $libs --output-dir build --warnings default .
  if ($LASTEXITCODE -ne 0) { throw "compile failed" }

  $ver = (Select-String -Path serial_control.ino -Pattern '#define FW_VERSION "([^"]+)"').Matches[0].Groups[1].Value
  $rel = Join-Path (Split-Path -Parent $here) "release"
  New-Item -ItemType Directory -Force $rel | Out-Null
  Copy-Item build\serial_control.ino.bin        (Join-Path $rel "esp32fan-v$ver.bin")        -Force
  Copy-Item build\serial_control.ino.merged.bin (Join-Path $rel "esp32fan-v$ver-merged.bin") -Force
  Write-Host "`nRelease files in $rel"
  Get-ChildItem $rel | Format-Table Name, Length

  if ($Port) {
    arduino-cli upload -b $fqbn -p $Port --input-dir build .
  }
} finally { Pop-Location }
