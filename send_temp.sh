#!/bin/bash
# send_temp.sh - pushes live sensor data from the DL180 host to the ESP32
# over the USB-serial link (115200 8N1). Runs forever; auto-reconnects if the
# ESP32 is unplugged/replugged.
#
# Lines sent (parsed by serial_control.ino):
#   T:<hottest>        hottest temperature -> drives the fan curve
#   t:<name>:<value>   each individual temperature sensor (info)
#   f:<name>:<rpm>     each fan RPM (info)
#
# Requires ipmitool and local access to the BMC (/dev/ipmi0).

INTERVAL="${INTERVAL:-5}"

# Auto-detect the ESP32's USB-serial port (Silicon Labs CP210x: VID 10C4).
find_port() {
  for d in /dev/ttyUSB*; do
    [ -e "$d" ] || continue
    sysdev="/sys/class/tty/$(basename "$d")"
    vid=$(cat "$sysdev/device/../idVendor" 2>/dev/null)
    if [ "$vid" = "10c4" ]; then
      echo "$d"
      return 0
    fi
  done
  # fallback: first ttyUSB if no CP210x VID match
  for d in /dev/ttyUSB*; do [ -e "$d" ] && { echo "$d"; return 0; }; done
  return 1
}

# Emit all temperature sensors as "t:name:value" and the hottest as "T:hottest".
ipmi_temps() {
  ipmitool sdr type Temperature 2>/dev/null | awk -F'|' '
    function tr(s){ gsub(/^[ \t]+|[ \t]+$/,"",s); return s }
    { name=tr($1)
      for(i=2;i<=NF;i++) if($i ~ /degrees C/){
        v=$i; gsub(/[^0-9.]/,"",v);
        if(v!="" && name!="") print "t:" name ":" v;
        if(v+0>max+0) max=v;
        break
      }
    }
    END{ if(max!="") print "T:" max }'
}

# Emit fan RPM readings as "f:name:rpm".
ipmi_fans() {
  ipmitool sdr type Fan 2>/dev/null | awk -F'|' '
    function tr(s){ gsub(/^[ \t]+|[ \t]+$/,"",s); return s }
    { name=tr($1)
      for(i=2;i<=NF;i++) if($i ~ /RPM/){
        v=$i; gsub(/[^0-9.]/,"",v);
        if(v!="" && name!="") print "f:" name ":" v;
        break
      }
    }'
}

# Emit voltage sensors as "v:name:value".
ipmi_volts() {
  ipmitool sdr type Voltage 2>/dev/null | awk -F'|' '
    function tr(s){ gsub(/^[ \t]+|[ \t]+$/,"",s); return s }
    { name=tr($1)
      for(i=2;i<=NF;i++) if($i ~ /Volts/){
        v=$i; gsub(/[^0-9.]/,"",v);
        if(v!="" && name!="") print "v:" name ":" v;
        break
      }
    }'
}

# Best-effort power draw in watts (LO100i may not support DCMI).
power_watts() {
  w=$(ipmitool dcmi power reading 2>/dev/null | grep -i "Instantaneous power reading" | grep -oE '[0-9]+' | head -1)
  [ -n "$w" ] && echo "p:$w"
}

# 1-minute load average.
cpu_load() {
  l=$(cut -d' ' -f1 /proc/loadavg 2>/dev/null)
  [ -n "$l" ] && echo "l:$l"
}

while true; do
  PORT=$(find_port)
  if [ -z "$PORT" ]; then
    sleep 3
    continue
  fi

  # configure the serial port (115200 8N1 raw)
  stty -F "$PORT" 115200 raw -echo 2>/dev/null

  # temps + fans + voltages + power + load
  { ipmi_temps; ipmi_fans; ipmi_volts; power_watts; cpu_load; } > "$PORT" 2>/dev/null

  sleep "$INTERVAL"
done
