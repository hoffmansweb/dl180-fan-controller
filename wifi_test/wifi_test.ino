/*
 * DL180 G6 fan controller - WiFi test (ESP32)
 *
 * Connects to WiFi and runs a tiny web server so the fan PWM line can be
 * toggled over the network (no USB needed once moved to the server).
 *
 * Open-drain test (no transistor yet): drives the fan's PWM pin directly.
 *   - /full    -> release PWM (fan FAST)
 *   - /slow    -> pull PWM low (fan SLOW)
 *   - /toggle  -> flip between FAST/SLOW
 *   - /status  -> JSON state
 *   - /        -> simple control page
 *
 * Wiring (unchanged):
 *   ESP32 GND    -> fan GND  (fan pin 2)
 *   ESP32 GPIO 4 -> fan PWM  (fan pin 5, cut from motherboard)
 *
 * mDNS: esp32fan.local  (so it can be reached by name)
 */

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>

const char* SSID     = "YOUR_WIFI_SSID";
const char* PASSWORD = "YOUR_WIFI_PASSWORD";
const char* HOSTNAME = "esp32fan";

const int PWM_PIN = 4;

WebServer server(80);
bool pwmLow = false;   // false = released (FAST), true = pulled low (SLOW)

void setFast() { digitalWrite(PWM_PIN, HIGH); pwmLow = false; }
void setSlow() { digitalWrite(PWM_PIN, LOW);  pwmLow = true;  }

const char* stateStr() { return pwmLow ? "SLOW" : "FAST"; }

void handleRoot() {
  String h = "<!doctype html><html><head><meta charset='utf-8'></head><body>";
  h += "<h1>DL180 fan</h1><p>State: <b>" + String(stateStr()) + "</b></p>";
  h += "<p><a href='/full'>FULL</a> &nbsp; <a href='/slow'>SLOW</a> &nbsp; <a href='/toggle'>TOGGLE</a></p>";
  h += "</body></html>";
  server.send(200, "text/html", h);
}
void handleFull()   { setFast(); server.send(200, "text/plain", "FAST"); }
void handleSlow()   { setSlow(); server.send(200, "text/plain", "SLOW"); }
void handleToggle() { pwmLow ? setFast() : setSlow(); server.send(200, "text/plain", stateStr()); }
void handleStatus() { server.send(200, "application/json", String("{\"state\":\"") + (pwmLow ? "slow" : "fast") + "\"}"); }

void setup() {
  Serial.begin(115200);
  pinMode(PWM_PIN, OUTPUT_OPEN_DRAIN);
  setFast();   // safe start: full speed

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.begin(SSID, PASSWORD);
  Serial.print("Connecting");
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); }
  Serial.println();
  Serial.print("IP: ");
  Serial.println(WiFi.localIP());

  if (MDNS.begin(HOSTNAME)) {
    Serial.printf("mDNS: %s.local\n", HOSTNAME);
  }

  server.on("/", handleRoot);
  server.on("/full", handleFull);
  server.on("/slow", handleSlow);
  server.on("/toggle", handleToggle);
  server.on("/status", handleStatus);
  server.begin();
  Serial.println("HTTP ready");
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.reconnect();
    delay(1000);
  }
  server.handleClient();
}
