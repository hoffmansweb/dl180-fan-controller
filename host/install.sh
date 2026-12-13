#!/bin/bash
# Install the ESP32 agent on the server (run as root). Replaces send_temp.service.
set -e
cd "$(dirname "$0")"
install -m 755 esp32_agent.py /usr/local/bin/esp32_agent.py
install -m 644 esp32-agent.service /etc/systemd/system/esp32-agent.service
[ -f /etc/esp32-agent.conf ] || install -m 644 esp32-agent.conf.example /etc/esp32-agent.conf
mkdir -p /etc/esp32-agent/scripts
systemctl daemon-reload
systemctl disable --now send_temp.service 2>/dev/null || true
systemctl enable --now esp32-agent.service
sleep 2
systemctl --no-pager --lines=5 status esp32-agent.service
echo
echo "Edit /etc/esp32-agent.conf to allow power control, BMC reset, services or scripts, then: systemctl restart esp32-agent"
