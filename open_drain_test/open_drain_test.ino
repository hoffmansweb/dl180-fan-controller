/*
 * Open-drain WIRING TEST — verifies the fan responds to its PWM line.
 *
 * Temporary test only (no transistor yet): drives the fan PWM line directly
 * from an ESP32-S3 GPIO in open-drain mode. The S3 is 3.3 V and NOT 5 V
 * tolerant, so this is a quick check, not a permanent install.
 *
 * Wiring (2 wires):
 *   ESP32 GND  ->  fan GND  (fan pin 2)         <- must share ground
 *   ESP32 GPIO4 -> fan PWM  (fan pin 5, CUT from the motherboard; leave the
 *                             board-side stub hanging, do NOT ground it)
 *   (leave fan +12V pins 1/3 and Tach pin 4 connected to the motherboard)
 *
 * Behavior (open-drain is inverted):
 *   digitalWrite(HIGH) -> pin released -> fan sees HIGH -> FULL speed
 *   digitalWrite(LOW)  -> pin drives low -> fan sees LOW  -> MINIMUM speed
 */

const int PWM_PIN = 4;

void setup() {
  Serial.begin(115200);
  pinMode(PWM_PIN, OUTPUT_OPEN_DRAIN);
  digitalWrite(PWM_PIN, HIGH);      // released -> full speed (safe start)
  Serial.println("\nOpen-drain test: fan cycles FAST -> SLOW -> FAST ...");
}

void loop() {
  digitalWrite(PWM_PIN, HIGH);      // released -> fan should be FAST
  Serial.println("released (HIGH) -> fan FAST");
  delay(8000);

  digitalWrite(PWM_PIN, LOW);       // driving low -> fan should be SLOW
  Serial.println("pulled LOW      -> fan SLOW (or stopped)");
  delay(8000);
}
