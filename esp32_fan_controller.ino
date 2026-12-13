/*
 * DL180 G6 fan controller - ESP32
 *
 * Drives the stock 60mm 4-wire PWM fans (AVC 2B06038B12G, 13,500 RPM / 58 dBA)
 * at a reduced speed. The fan's PWM pin (pin 5 of the 6-pin connector) is
 * intercepted and pulled LOW by a transistor to slow the fan.
 *
 * The transistor inverts the signal, so:
 *   duty 0    = full speed (fan PWM floats high -> 100%)
 *   duty 1023 = slowest
 *
 * Control modes:
 *   AUTO   (default): DS18B20 temp sensor(s) -> duty curve.
 *   MANUAL: send a number (0..1023) over USB serial to set duty directly,
 *           or send 'a' to return to AUTO. Manual auto-reverts to AUTO after
 *           30 s of no serial input (so the host-IPMI bridge is safe to use).
 *
 * Wiring (per the 6-pin fan header J63/J71/J62/J68):
 *   fan pin 1/3 = +12V  -> leave on the board (DO NOT touch)
 *   fan pin 2   = GND   -> tie to ESP32 GND (common ground)
 *   fan pin 4   = Tach  -> leave connected to the BOARD (BMC monitors it;
 *                           cutting it triggers "620 fan failure" shutdown)
 *   fan pin 5   = PWM   -> CUT from board, wire to transistor drain/collector
 *   transistor gate/base  <- ESP32 GPIO 4 (via 220R for MOSFET / 1k for NPN)
 *   transistor source/emitter -> ESP32 GND
 *   DS18B20 DATA (with 4.7k pull-up to 3.3V) -> GPIO 5
 *
 * Libraries (Arduino Library Manager):
 *   "DallasTemperature" (Miles Burton), "OneWire" (Paul Stoffregen)
 */

#include <OneWire.h>
#include <DallasTemperature.h>

// ---- Fan PWM (LEDC) ----
#define PWM_PIN    4
#define PWM_CH     0
#define PWM_FREQ   25000    // 25 kHz (required by 4-wire PWM fans)
#define PWM_RES    10       // 10-bit resolution -> duty 0..1023

// ---- DS18B20 temp sensor ----
#define ONEWIRE_PIN 5
OneWire oneWire(ONEWIRE_PIN);
DallasTemperature sensors(&oneWire);

// ---- Temperature -> duty curve (TUNE THESE) ----
#define T_COOL    35.0f      // at/below this temp -> DUTY_COOL (quiet idle)
#define T_HOT     65.0f      // at/above this temp -> full speed
#define DUTY_COOL 512        // ~50% speed (~6.7k RPM). Start here; raise toward
                             // 700 for quieter, watching for the "620" shutdown.
#define DUTY_HOT  0          // full speed
#define DUTY_SAFE 512        // fallback if sensor missing/broken (safe + not loud)

#define AUTO_REVERT_MS 30000 // revert MANUAL -> AUTO after this long with no serial

bool manualMode = false;
int  manualDuty = DUTY_SAFE;
unsigned long lastSerialMs = 0;

int tempToDuty(float t) {
  if (t <= T_COOL) return DUTY_COOL;
  if (t >= T_HOT)  return DUTY_HOT;
  return (int)(DUTY_COOL + (DUTY_HOT - DUTY_COOL) * (t - T_COOL) / (T_HOT - T_COOL));
}

void handleSerial() {
  static String buf;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      buf.trim();
      if (buf.length()) {
        lastSerialMs = millis();
        if (buf == "a" || buf == "A") {
          manualMode = false;
          Serial.println("AUTO");
        } else {
          manualDuty = constrain(buf.toInt(), 0, (1 << PWM_RES) - 1);
          manualMode = true;
          Serial.printf("duty=%d\n", manualDuty);
        }
      }
      buf = "";
    } else {
      buf += c;
    }
  }
}

void setup() {
  Serial.begin(115200);
  ledcSetup(PWM_CH, PWM_FREQ, PWM_RES);
  ledcAttachPin(PWM_PIN, PWM_CH);
  ledcWrite(PWM_CH, DUTY_SAFE);   // start at a safe, moderate speed
  sensors.begin();
  Serial.println("\nDL180 G6 fan controller ready");
  Serial.println("Send a number (0..1023) for manual duty, 'a' for AUTO.");
}

void loop() {
  handleSerial();
  if (manualMode && (millis() - lastSerialMs > AUTO_REVERT_MS)) {
    manualMode = false;
    Serial.println("AUTO (reverted)");
  }

  int duty;
  float t = -100.0f;

  if (manualMode) {
    duty = manualDuty;
  } else {
    sensors.requestTemperatures();
    int n = sensors.getDeviceCount();
    for (int i = 0; i < n; i++) {         // use the hottest sensor
      float ti = sensors.getTempCByIndex(i);
      if (ti > t) t = ti;
    }
    if (n == 0 || t < -100.0f) {
      duty = DUTY_SAFE;                   // no sensor -> safe fallback
    } else {
      duty = tempToDuty(t);
    }
  }

  ledcWrite(PWM_CH, duty);

  static unsigned long lastPrint = 0;
  if (millis() - lastPrint > 5000) {
    lastPrint = millis();
    Serial.printf("temp=%.1fC duty=%d mode=%s\n",
                  t, duty, manualMode ? "MANUAL" : "AUTO");
  }
}
