/*
 * DL180 G6 fan controller - WiFi + 25 kHz PWM (ESP32)
 *
 * Drives the fan's PWM line in open-drain mode with 25 kHz PWM, so any
 * speed between min (~2900 RPM) and full (~13,300 RPM) can be set.
 *
 * Endpoints:
 *   /             -> control page
 *   /duty?d=N     -> set duty (0..1023).  0 = min speed, 1023 = full speed.
 *   /full         -> duty 1023
 *   /slow         -> duty 0
 *   /status       -> JSON {state, duty}
 *
 * Wiring: ESP32 GND -> fan GND (pin 2, black); ESP32 GPIO4 -> fan PWM (pin 5, yellow).
 * mDNS: esp32fan.local
 */

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include "soc/gpio_struct.h"   // GPIO.pin[n].pad_driver for open-drain

const char* SSID     = "YOUR_WIFI_SSID";
const char* PASSWORD = "YOUR_WIFI_PASSWORD";
const char* HOSTNAME = "esp32fan";

const int PWM_PIN  = 4;
const int PWM_FREQ = 25000;   // 25 kHz
const int PWM_RES  = 10;      // 10-bit -> 0..1023

WebServer server(80);
int duty = 1023;   // start full speed (safe)

void setDuty(int d) {
  duty = constrain(d, 0, (1 << PWM_RES) - 1);
  ledcWrite(PWM_PIN, duty);
}

void handleRoot() {
  String h = "<!doctype html><html><head><meta charset='utf-8'></head><body>";
  h += "<h1>DL180 fan</h1><p>Duty: <b>" + String(duty) + "</b> / 1023</p>";
  h += "<p><a href='/full'>FULL</a> &nbsp; <a href='/slow'>SLOW</a></p>";
  h += "<p><a href='/duty?d=256'>25%</a> <a href='/duty?d=512'>50%</a> <a href='/duty?d=768'>75%</a></p>";
  h += "</body></html>";
  server.send(200, "text/html", h);
}
void handleDuty() { if (server.hasArg("d")) setDuty(server.arg("d").toInt()); server.send(200, "text/plain", String(duty)); }
void handleFull() { setDuty(1023); server.send(200, "text/plain", "FULL"); }
void handleSlow() { setDuty(0);    server.send(200, "text/plain", "SLOW"); }
void handleStatus() { server.send(200, "application/json", "{\"state\":\"pwm\",\"duty\":" + String(duty) + "}"); }

void setup() {
  Serial.begin(115200);

  ledcAttach(PWM_PIN, PWM_FREQ, PWM_RES);   // 25 kHz LEDC on the pin
  GPIO.pin[PWM_PIN].pad_driver = 1;         // open-drain (sink only)
  setDuty(1023);                            // safe start: full speed

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.begin(SSID, PASSWORD);
  Serial.print("Connecting");
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); }
  Serial.println();
  Serial.print("IP: ");
  Serial.println(WiFi.localIP());
  if (MDNS.begin(HOSTNAME)) Serial.printf("mDNS: %s.local\n", HOSTNAME);

  ArduinoOTA.setHostname(HOSTNAME);
  ArduinoOTA.begin();

  server.on("/", handleRoot);
  server.on("/duty", handleDuty);
  server.on("/full", handleFull);
  server.on("/slow", handleSlow);
  server.on("/status", handleStatus);
  server.begin();
  Serial.println("HTTP ready");
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) { WiFi.reconnect(); delay(1000); }
  ArduinoOTA.handle();
  server.handleClient();
}
