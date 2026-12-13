#!/usr/bin/env python3
"""esp32_agent.py - two-way bridge between the server and the ESP32 fan controller.

Replaces send_temp.sh. Runs as root on the host the ESP32 is plugged into.

  host -> ESP32 (every INTERVAL seconds, one record per line):
    T:<temp>            hottest IPMI temperature (drives the fan curve)
    t:<name>:<temp>     each temperature sensor (IPMI, plus disk temps via smartctl)
    f:<name>:<rpm>      each fan
    v:<name>:<volts>    each voltage
    p:<watts>  l:<load> power draw, 1-minute load
    h:<hostname>  u:<uptime_s>  m:<mem_used_pct>  k:<root_disk_used_pct>
    s:<service>:<state> state of each service listed in SERVICES
    x:<script>          each executable in SCRIPT_DIR
    R:<id>:<ok|err>:<message>   reply to a command

  ESP32 -> host:
    C:<id>:<cmd>[:<arg1>[:<arg2>]]
      ping                         -> "pong <hostname>"
      shutdown | reboot            -> needs ALLOW_POWER=1
      bmc_reset                    -> needs ALLOW_BMC_RESET=1 (ipmitool mc reset cold)
      service:<name>:<start|stop|restart>   -> name must be in SERVICES
      script:<name>                -> executable file in SCRIPT_DIR (60 s timeout)

Configuration: /etc/esp32-agent.conf, KEY=VALUE lines (all optional):
    PORT=/dev/ttyUSB0        default: first CP210x, else first /dev/ttyUSB*
    INTERVAL=5               telemetry period in seconds
    ALLOW_POWER=0            1 to allow shutdown/reboot from the dashboard
    ALLOW_BMC_RESET=0        1 to allow a BMC cold reset
    SERVICES=                comma-separated systemd units the dashboard may start/stop/restart
    SCRIPT_DIR=/etc/esp32-agent/scripts
    DISK_TEMPS=1             0 to skip smartctl
Stdlib only, no pip packages needed.
"""
import glob
import os
import re
import select
import shutil
import socket
import subprocess
import sys
import termios
import threading
import time

CONF_PATH = "/etc/esp32-agent.conf"
CFG = {
    "PORT": "", "INTERVAL": "5", "ALLOW_POWER": "0", "ALLOW_BMC_RESET": "0",
    "SERVICES": "", "SCRIPT_DIR": "/etc/esp32-agent/scripts", "DISK_TEMPS": "1",
}
SAFE_NAME = re.compile(r"^[A-Za-z0-9_.@-]{1,32}$")


def log(msg):
    print(time.strftime("%H:%M:%S"), msg, flush=True)


def load_conf():
    if os.path.exists(CONF_PATH):
        with open(CONF_PATH) as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                CFG[k.strip().upper()] = v.strip().strip('"').strip("'")
    return CFG


def services():
    return [s.strip() for s in CFG["SERVICES"].split(",") if s.strip() and SAFE_NAME.match(s.strip())]


def scripts():
    d = CFG["SCRIPT_DIR"]
    if not os.path.isdir(d):
        return []
    return sorted(n for n in os.listdir(d) if SAFE_NAME.match(n) and os.access(os.path.join(d, n), os.X_OK))


def run(cmd, timeout=20):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, (p.stdout or "") + (p.stderr or "")
    except FileNotFoundError:
        return 127, "%s not found" % cmd[0]
    except subprocess.TimeoutExpired:
        return 124, "timeout"


# ---------------------------------------------------------------- serial port

def find_port():
    if CFG["PORT"]:
        return CFG["PORT"]
    for d in sorted(glob.glob("/dev/ttyUSB*")):
        try:
            vid = open("/sys/class/tty/%s/device/../idVendor" % os.path.basename(d)).read().strip()
            if vid == "10c4":
                return d
        except OSError:
            pass
    ports = sorted(glob.glob("/dev/ttyUSB*"))
    return ports[0] if ports else None


def open_port(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attr = termios.tcgetattr(fd)
    attr[0] = 0                              # iflag: raw
    attr[1] = 0                              # oflag: raw
    attr[2] = termios.CS8 | termios.CREAD | termios.CLOCAL   # cflag
    attr[3] = 0                              # lflag: raw, no echo
    attr[4] = termios.B115200
    attr[5] = termios.B115200
    attr[6][termios.VMIN] = 0
    attr[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attr)
    termios.tcflush(fd, termios.TCIOFLUSH)
    return fd


# ---------------------------------------------------------------- telemetry

def clean(name):
    return re.sub(r'[^\x20-\x7e]|["\\:]', "", name).strip()[:23]


def ipmi_sdr(kind, unit_re):
    rc, out = run(["ipmitool", "sdr", "type", kind], timeout=20)
    rows = []
    if rc != 0:
        return rows
    for line in out.splitlines():
        parts = [p.strip() for p in line.split("|")]
        if len(parts) < 5:
            continue
        m = re.search(r"([0-9.]+)\s*" + unit_re, parts[4])
        if m:
            rows.append((clean(parts[0]), float(m.group(1))))
    return rows


_disk_cache = {"t": 0.0, "rows": []}


def disk_temps():
    if CFG["DISK_TEMPS"] != "1" or not shutil.which("smartctl"):
        return []
    now = time.time()
    if now - _disk_cache["t"] < 60:
        return _disk_cache["rows"]
    rows = []
    for dev in sorted(glob.glob("/dev/sd?")) + sorted(glob.glob("/dev/nvme?n1")):
        rc, out = run(["smartctl", "-A", "-n", "standby", dev], timeout=15)
        m = re.search(r"Temperature(?:_Celsius)?:?\s+(?:\S+\s+){0,8}?(\d+)(?:\s+Celsius|\s*$)", out, re.M)
        if m is None:
            m = re.search(r"^194\s+\S+\s+\S+\s+\S+\s+\S+\s+\S+\s+\S+\s+\S+\s+\S+\s+(\d+)", out, re.M)
        if m:
            rows.append(("disk " + os.path.basename(dev), float(m.group(1))))
    _disk_cache.update(t=now, rows=rows)
    return rows


def telemetry():
    lines = []
    temps = ipmi_sdr("Temperature", r"degrees C")
    for n, v in temps:
        lines.append("t:%s:%g" % (n, v))
    if temps:
        lines.append("T:%g" % max(v for _, v in temps))
    for n, v in disk_temps():
        lines.append("t:%s:%g" % (n, v))
    for n, v in ipmi_sdr("Fan", r"RPM"):
        lines.append("f:%s:%g" % (n, v))
    for n, v in ipmi_sdr("Voltage", r"Volts"):
        lines.append("v:%s:%g" % (n, v))
    rc, out = run(["ipmitool", "dcmi", "power", "reading"], timeout=10)
    m = re.search(r"Instantaneous power reading:\s*(\d+)", out) if rc == 0 else None
    if m:
        lines.append("p:%s" % m.group(1))
    try:
        lines.append("l:%s" % open("/proc/loadavg").read().split()[0])
        lines.append("u:%d" % float(open("/proc/uptime").read().split()[0]))
        mem = {}
        for line in open("/proc/meminfo"):
            k, v = line.split(":", 1)
            mem[k] = int(v.split()[0])
        lines.append("m:%d" % round(100 * (1 - mem["MemAvailable"] / mem["MemTotal"])))
        st = os.statvfs("/")
        lines.append("k:%d" % round(100 * (1 - st.f_bavail / st.f_blocks)))
    except Exception:
        pass
    lines.append("h:%s" % clean(socket.gethostname()))
    for s in services():
        rc, out = run(["systemctl", "is-active", s], timeout=5)
        lines.append("s:%s:%s" % (s, out.strip().split("\n")[0] or "unknown"))
    for s in scripts():
        lines.append("x:%s" % s)
    return lines


# ---------------------------------------------------------------- commands

def execute(cmd, a1, a2):
    """Return (ok, message)."""
    if cmd == "ping":
        return True, "pong " + socket.gethostname()
    if cmd in ("shutdown", "reboot"):
        if CFG["ALLOW_POWER"] != "1":
            return False, "power control disabled (ALLOW_POWER=0)"
        action = "poweroff" if cmd == "shutdown" else "reboot"
        threading.Timer(2.0, lambda: subprocess.call(["systemctl", action])).start()
        return True, "%s in 2 s" % action
    if cmd == "bmc_reset":
        if CFG["ALLOW_BMC_RESET"] != "1":
            return False, "BMC reset disabled (ALLOW_BMC_RESET=0)"
        rc, out = run(["ipmitool", "mc", "reset", "cold"], timeout=20)
        return rc == 0, (out.strip().splitlines() or ["BMC reset sent"])[-1][:60]
    if cmd == "service":
        if a1 not in services():
            return False, "service not in allowlist"
        if a2 not in ("start", "stop", "restart"):
            return False, "action must be start|stop|restart"
        rc, out = run(["systemctl", a2, a1], timeout=60)
        if rc != 0:
            return False, (out.strip().splitlines() or ["failed"])[-1][:60]
        rc, out = run(["systemctl", "is-active", a1], timeout=5)
        return True, "%s %s -> %s" % (a1, a2, out.strip())
    if cmd == "script":
        if a1 not in scripts():
            return False, "unknown script"
        rc, out = run([os.path.join(CFG["SCRIPT_DIR"], a1)], timeout=60)
        last = (out.strip().splitlines() or ["(no output)"])[-1][:60]
        return rc == 0, last if rc == 0 else "exit %d: %s" % (rc, last)
    return False, "unknown command"


def handle_command(line, write):
    # C:<id>:<cmd>[:<a1>[:<a2>]]
    parts = line.split(":")
    if len(parts) < 3 or not parts[1].isdigit():
        return
    cid, cmd = parts[1], parts[2]
    a1 = parts[3] if len(parts) > 3 else ""
    a2 = parts[4] if len(parts) > 4 else ""
    if not SAFE_NAME.match(cmd) or (a1 and not SAFE_NAME.match(a1)) or (a2 and not SAFE_NAME.match(a2)):
        write("R:%s:err:bad arguments" % cid)
        return
    log("command %s %s %s %s" % (cid, cmd, a1, a2))

    def worker():
        try:
            ok, msg = execute(cmd, a1, a2)
        except Exception as e:  # never let a command kill the agent
            ok, msg = False, str(e)[:60]
        msg = re.sub(r"[^\x20-\x7e]|[:\"\\]", " ", msg)
        log("result %s %s: %s" % (cid, "ok" if ok else "err", msg))
        write("R:%s:%s:%s" % (cid, "ok" if ok else "err", msg))

    threading.Thread(target=worker, daemon=True).start()


# ---------------------------------------------------------------- main loop

def main():
    load_conf()
    interval = max(2, int(CFG["INTERVAL"]))
    log("esp32 agent starting (power=%s bmc_reset=%s services=%s)" % (CFG["ALLOW_POWER"], CFG["ALLOW_BMC_RESET"], ",".join(services()) or "-"))
    while True:
        port = find_port()
        if not port:
            time.sleep(3)
            continue
        try:
            fd = open_port(port)
        except OSError as e:
            log("open %s: %s" % (port, e))
            time.sleep(3)
            continue
        log("connected to %s" % port)
        lock = threading.Lock()

        def write(s):
            with lock:
                try:
                    os.write(fd, (s + "\n").encode())
                except OSError as e:
                    log("write: %s" % e)

        buf = b""
        next_send = 0.0
        try:
            while True:
                now = time.time()
                if now >= next_send:
                    next_send = now + interval
                    for line in telemetry():
                        write(line)
                r, _, _ = select.select([fd], [], [], 0.5)
                if r:
                    chunk = os.read(fd, 4096)
                    if not chunk:
                        raise OSError("port closed")
                    buf += chunk
                    while b"\n" in buf:
                        line, buf = buf.split(b"\n", 1)
                        line = line.decode("ascii", "ignore").strip()
                        if line.startswith("C:"):
                            handle_command(line, write)
                    if len(buf) > 4096:
                        buf = b""
        except OSError as e:
            log("serial error: %s, reconnecting" % e)
            try:
                os.close(fd)
            except OSError:
                pass
            time.sleep(3)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(0)
