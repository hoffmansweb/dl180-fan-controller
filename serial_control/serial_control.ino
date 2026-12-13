/*
 * DL180 G6 fan controller v2 - ESP32 (4 fans, serial telemetry + PWM + WiFi/OTA + BLE)
 *
 * Drives 4 fans with 25 kHz open-drain PWM. Duty follows a temp curve fed over
 * USB serial by the server (send_temp.sh), or a manual duty set from the web UI.
 *
 * Serial protocol (from the server, 115200 8N1, one record per line):
 *   T:<temp>              hottest temperature -> drives the fan curve
 *   t:<name>:<temp>       a named temperature sensor (info only)
 *   f:<name>:<rpm>        a fan RPM reading (info only, also used for fan-fail)
 *   v:<name>:<volts>      a voltage reading (info only)
 *   p:<watts>             power draw (info only)
 *   l:<load>              1-min load average (info only)
 *   S:<cool>:<hot>:<dc>   retune the curve (saved to NVS)
 *
 * Fan GPIOs:  FAN1=5, FAN2=18, FAN3=4, FAN4=19   (open-drain to the fan PWM pin)
 * Buzzer:     GPIO27 (optional, active buzzer)
 *
 * HTTP API (every endpoint except / , /auth, /login, /manifest.json needs the
 * session token, sent as header X-Token or query ?t=; GET and POST both work):
 *   /status /hist /log                         JSON telemetry
 *   /duty d=0..1023 [f=0..3]   /auto           manual duty / back to auto
 *   /curve cool= hot= dc=      /profile        curve + 4 saved profiles
 *   /failsafe t=  /alert t= buzzer=  /quiet    safety settings
 *   /wifi ssid= pass=  /static ip= gw= mask=   network (reboots)
 *   /push token=  /password pass=  /reboot
 *   /device title= hostname= hostctl=         display title / network name (hostname change reboots)
 *   /cmd c=ping|shutdown|reboot|bmc_reset|service|script [n= a=]   forward to the host agent
 *
 * Host agent (host/esp32_agent.py) makes the serial link two-way. It adds
 *   h:<host> u:<uptime> m:<mem%> k:<disk%> s:<service>:<state> x:<script>
 * and answers  C:<id>:<cmd>[:<n>[:<a>]]  (sent by /cmd)  with  R:<id>:<ok|err>:<msg>.
 *   /update (POST multipart "firmware")        OTA app image
 * mDNS: esp32fan.local   ArduinoOTA: esp32fan
 *
 * If WiFi cannot connect for 2 minutes the controller also opens an access
 * point "<hostname>-setup" (password: esp32fan) at 192.168.4.1 so the WiFi
 * settings can be fixed from a phone. The fans keep running on the curve
 * regardless of network state.
 *
 * Build: run build_dash.py whenever dash.html changes, then compile with
 *        FQBN esp32:esp32:esp32:PartitionScheme=no_fs (see build.ps1).
 */

#define FW_VERSION "2.2.0"
#ifndef ENABLE_BLE
#define ENABLE_BLE 1            // set 0 (or build with -DENABLE_BLE=0) to drop Bluetooth
#endif

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <Update.h>
#include <WiFiClientSecure.h>
#include <mbedtls/md.h>
#include <time.h>
#include <stdarg.h>
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "soc/gpio_struct.h"
#if ENABLE_BLE
#include <NimBLEDevice.h>
#endif
#include "dash_html.h"

// ---------------------------------------------------------------- constants

static const char* HOSTNAME_DEFAULT = "esp32fan";
static const char* TITLE_DEFAULT    = "DL180 Fan Controller";
static const char* AP_PASS      = "esp32fan";
static const char* SSID_DEFAULT = "";   // empty: a fresh device opens the setup AP (<hostname>-setup) right away
static const char* PASS_DEFAULT = "";

static const int FAN_PINS[4] = {5, 18, 4, 19};
#define BUZZER_PIN   27
#define PWM_FREQ     25000
#define PWM_RES      10
#define DUTY_MAX     1023
#define DUTY_HOT     1023
#define DUTY_FALLBACK 512          // duty when no temperature has arrived for TEMP_TIMEOUT_MS
#define TEMP_TIMEOUT_MS   30000UL
#define CONTROL_TICK_MS   100UL
#define RAMP_STEP         16       // duty step per control tick (smooth ramp)
#define HYST              0.5f     // °C change needed before the auto target is recomputed
#define FANFAIL_MS        15000UL  // a fan at ~0 RPM this long -> fan failure
#define HIST_LEN          360      // trend samples
#define HIST_IV_MS        5000UL   // 360 x 5 s = 30 min
#define LOG_LEN           32
#define LOG_W             80
#define MAX_TEMPS 32
#define MAX_FANS  8
#define MAX_VOLT  16
#define NAME_LEN  24
#define PROF_COUNT 4
#define WIFI_AP_FALLBACK_MS 120000UL
#define WIFI_RETRY_MS       20000UL
#define NVS_DEBOUNCE_MS     1500UL
#define LOGIN_MAX_FAIL      5
#define LOGIN_LOCK_MS       30000UL

// ---------------------------------------------------------------- config (NVS)

struct Config {
  float tCool = 50.0f, tHot = 70.0f, tFailsafe = 85.0f, tAlert = 80.0f;
  int   dutyCool = 256;
  bool  manual = false;
  int   manualDuty[4] = {512, 512, 512, 512};
  char  ssid[33] = "", pass[65] = "";
  char  adminHash[65] = "";
  char  pushToken[65] = "";
  bool  buzzer = false;
  bool  quietOn = false;
  int   qStart = 22, qEnd = 7, qCap = 400, tz = 0;
  bool  staticOn = false;
  char  sIp[16] = "", sGw[16] = "", sMask[16] = "";
  char  hostname[33] = "esp32fan";
  char  title[41] = "DL180 Fan Controller";
  char  apSsid[40] = "esp32fan-setup";
  bool  hostCtl = false;                 // allow /cmd (server control) from the dashboard
};
static Config cfg;
static Preferences prefs;

// ---------------------------------------------------------------- runtime state

struct Reading { char name[NAME_LEN]; float v; };
static Reading temps[MAX_TEMPS]; static uint8_t nTemps = 0;
static Reading fans[MAX_FANS];   static uint8_t nFans  = 0;
static Reading volts[MAX_VOLT];  static uint8_t nVolts = 0;

static int   duty[4]       = {DUTY_MAX, DUTY_MAX, DUTY_MAX, DUTY_MAX};  // what the PWM is at now
static int   autoTarget    = -1;      // -1 = needs recompute
static float lastTemp      = -1.0f;
static float lastCurveTemp = -1000.0f;
static uint32_t lastTempMs = 0, lastTelemMs = 0;
static float powerWatts = -1.0f, cpuLoad = -1.0f;
static bool  failsafeActive = false, fanFail = false, quietNow = false;
static uint32_t fanFailSince = 0;
static char  hotName[NAME_LEN] = "";

static int16_t histTemp[HIST_LEN], histDuty[HIST_LEN];
static uint16_t histCount = 0;
static uint32_t lastHistMs = 0;

static char   logBuf[LOG_LEN][LOG_W];
static uint16_t logCount = 0;

// ---- host agent (two-way serial link) ----
struct HostSvc { char name[NAME_LEN]; char state[12]; };
static char     hostName[NAME_LEN] = "";
static uint32_t hostUp = 0, lastHostMs = 0;
static int      hostMem = -1, hostDisk = -1;
static HostSvc  hostSvcs[8]; static uint8_t nSvcs = 0;
static char     hostScripts[8][NAME_LEN]; static uint8_t nScripts = 0;
static struct { uint32_t id; uint8_t st; bool ok; char msg[64]; uint32_t sentMs; } hostCmd = {0, 0, false, "", 0};  // st: 0 idle, 1 pending, 2 done
#define HOST_CMD_TIMEOUT_MS 20000UL

static char   lastCmdIp[16] = "";
static int    lastCmdVal = 0;
static uint32_t lastCmdMs = 0;

static char   sessionToken[33] = "";
static uint8_t loginFails = 0;
static uint32_t loginLockUntil = 0;

static bool  wifiEverUp = false, apMode = false, otaStarted = false;
static volatile bool gotIpPending = false;
static uint32_t wifiDownSince = 0, lastWifiRetry = 0;
static uint32_t rebootAtMs = 0, wifiApplyAtMs = 0;
static uint32_t stateDirtyMs = 0;     // debounced manual-state commit
static uint32_t lastPushMs = 0, lastAlertBuzzMs = 0;
static uint8_t  buzzLeft = 0; static uint32_t buzzNextMs = 0; static bool buzzLevel = false;
static bool   updateAuth = false;

static WebServer server(80);
static char jb[7168]; static size_t jl = 0;   // JSON build buffer (single-threaded server)

#if ENABLE_BLE
static NimBLEServer* bleServer = nullptr;
static NimBLECharacteristic *bleTemp, *bleDuty, *bleMode, *bleFans, *bleInfo;
#endif

// ---------------------------------------------------------------- small helpers

static void logmsg(const char* fmt, ...) {
  char* dst = logBuf[logCount % LOG_LEN];
  int n = snprintf(dst, LOG_W, "[%6lu] ", (unsigned long)(millis() / 1000));
  va_list ap; va_start(ap, fmt);
  vsnprintf(dst + n, LOG_W - n, fmt, ap);
  va_end(ap);
  logCount++;
  Serial.println(dst);
}

static inline uint32_t since(uint32_t t) { return millis() - t; }

static int tempToDuty(float t) {
  if (t <= cfg.tCool) return cfg.dutyCool;
  if (t >= cfg.tHot)  return DUTY_HOT;
  return cfg.dutyCool + (int)((float)(DUTY_HOT - cfg.dutyCool) * (t - cfg.tCool) / (cfg.tHot - cfg.tCool));
}

static void writeDuty(int i, int d) {
  d = constrain(d, 0, DUTY_MAX);
  if (duty[i] == d) return;
  duty[i] = d;
  ledcWrite(FAN_PINS[i], d);
}
static int primaryDuty() { int m = 0; for (int i = 0; i < 4; i++) if (duty[i] > m) m = duty[i]; return m; }
static int manualMax()   { int m = 0; for (int i = 0; i < 4; i++) if (cfg.manualDuty[i] > m) m = cfg.manualDuty[i]; return m; }

// copy a sensor name, dropping anything that would break JSON
static void cleanName(char* dst, const char* src) {
  int n = 0;
  for (; *src && n < NAME_LEN - 1; src++) {
    char c = *src;
    if (c < 0x20 || c > 0x7e || c == '"' || c == '\\') continue;
    dst[n++] = c;
  }
  dst[n] = 0;
  while (n > 0 && dst[n - 1] == ' ') dst[--n] = 0;
}
// RFC 952-ish hostname: 1..32 chars of [A-Za-z0-9-], no leading/trailing '-'
static bool validHostname(const char* h) {
  size_t n = strlen(h);
  if (n < 1 || n > 32 || h[0] == '-' || h[n - 1] == '-') return false;
  for (size_t i = 0; i < n; i++) { char c = h[i]; if (!(isalnum((unsigned char)c) || c == '-')) return false; }
  return true;
}
static void cleanName2(char* dst, const char* src, size_t cap) {
  size_t n = 0;
  for (; *src && n < cap - 1; src++) { char c = *src; if (c < 0x20 || c > 0x7e || c == '"' || c == '\\') continue; dst[n++] = c; }
  dst[n] = 0;
  while (n > 0 && dst[n - 1] == ' ') dst[--n] = 0;
  while (dst[0] == ' ') memmove(dst, dst + 1, strlen(dst));
}
static void upsert(Reading* arr, uint8_t& count, uint8_t cap, const char* name, float v) {
  char nm[NAME_LEN]; cleanName(nm, name);
  if (!nm[0]) return;
  for (uint8_t i = 0; i < count; i++) if (!strcmp(arr[i].name, nm)) { arr[i].v = v; return; }
  if (count < cap) { strcpy(arr[count].name, nm); arr[count].v = v; count++; }
}

static void sha256hex(const char* s, char out[65]) {
  uint8_t h[32];
  mbedtls_md_context_t ctx;
  mbedtls_md_init(&ctx);
  mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 0);
  mbedtls_md_starts(&ctx);
  mbedtls_md_update(&ctx, (const unsigned char*)s, strlen(s));
  mbedtls_md_finish(&ctx, h);
  mbedtls_md_free(&ctx);
  for (int i = 0; i < 32; i++) snprintf(out + i * 2, 3, "%02x", h[i]);
}
static void genToken() {
  snprintf(sessionToken, sizeof(sessionToken), "%08x%08x%08x%08x",
           (unsigned)esp_random(), (unsigned)esp_random(), (unsigned)esp_random(), (unsigned)esp_random());
}

static bool timeSynced(struct tm* out) {
  time_t t = time(nullptr);
  if (t < 1600000000) return false;        // before 2020 -> NTP not synced yet
  localtime_r(&t, out);
  return true;
}
static bool inQuietHours() {
  struct tm ti;
  if (!timeSynced(&ti)) return false;
  int h = ti.tm_hour;
  if (cfg.qStart <= cfg.qEnd) return h >= cfg.qStart && h < cfg.qEnd;
  return h >= cfg.qStart || h < cfg.qEnd;  // wraps midnight
}
static void applyTz() { configTime(cfg.tz * 3600, 0, "pool.ntp.org", "time.nist.gov"); }

// non-blocking buzzer: buzzStart(n) beeps n times, serviced by buzzTick()
static void buzzStart(uint8_t n) { if (cfg.buzzer && buzzLeft == 0) { buzzLeft = n; buzzNextMs = millis(); } }
static void buzzTick() {
  if (buzzLeft == 0 && !buzzLevel) return;
  if ((int32_t)(millis() - buzzNextMs) < 0) return;
  if (!buzzLevel) { buzzLevel = true; digitalWrite(BUZZER_PIN, HIGH); buzzNextMs = millis() + 120; }
  else { buzzLevel = false; digitalWrite(BUZZER_PIN, LOW); buzzNextMs = millis() + 80; if (buzzLeft) buzzLeft--; }
}

// ---------------------------------------------------------------- JSON builder

static void jbegin() { jl = 0; jb[0] = 0; }
static void jf(const char* fmt, ...) {
  if (jl >= sizeof(jb) - 1) return;
  va_list ap; va_start(ap, fmt);
  int n = vsnprintf(jb + jl, sizeof(jb) - jl, fmt, ap);
  va_end(ap);
  if (n > 0) jl = (jl + n < sizeof(jb)) ? jl + n : sizeof(jb) - 1;
}
static void jreadings(const char* key, Reading* arr, uint8_t n, int dec) {
  jf(",\"%s\":[", key);
  for (uint8_t i = 0; i < n; i++) jf("%s{\"n\":\"%s\",\"v\":%.*f}", i ? "," : "", arr[i].name, dec, arr[i].v);
  jf("]");
}
static void sendJson() { server.send(200, "application/json", jb); }
static void sendOk()   { server.send(200, "application/json", "{\"ok\":true}"); }
static void sendErr(int code, const char* msg) {
  jbegin(); jf("{\"ok\":false,\"err\":\"%s\"}", msg); server.send(code, "application/json", jb);
}

// ---------------------------------------------------------------- NVS

static void loadConfig() {
  prefs.begin("fanctl", true);
  cfg.tCool     = prefs.getFloat("t_cool", cfg.tCool);
  cfg.tHot      = prefs.getFloat("t_hot", cfg.tHot);
  cfg.dutyCool  = prefs.getInt("duty_cool", cfg.dutyCool);
  cfg.tFailsafe = prefs.getFloat("failsafe", cfg.tFailsafe);
  cfg.tAlert    = prefs.getFloat("alerttemp", cfg.tAlert);
  cfg.manual    = prefs.getBool("manual", false);
  for (int i = 0; i < 4; i++) { char k[8]; snprintf(k, sizeof(k), "md%d", i); cfg.manualDuty[i] = constrain(prefs.getInt(k, 512), 0, DUTY_MAX); }
  prefs.getString("ssid", cfg.ssid, sizeof(cfg.ssid));
  prefs.getString("pass", cfg.pass, sizeof(cfg.pass));
  if (!cfg.ssid[0]) { strlcpy(cfg.ssid, SSID_DEFAULT, sizeof(cfg.ssid)); strlcpy(cfg.pass, PASS_DEFAULT, sizeof(cfg.pass)); }
  prefs.getString("adminpass", cfg.adminHash, sizeof(cfg.adminHash));
  prefs.getString("pushtoken", cfg.pushToken, sizeof(cfg.pushToken));
  cfg.buzzer   = prefs.getBool("buzzer", false);
  cfg.quietOn  = prefs.getBool("quieton", false);
  cfg.qStart   = constrain(prefs.getInt("qstart", cfg.qStart), 0, 23);
  cfg.qEnd     = constrain(prefs.getInt("qend", cfg.qEnd), 0, 23);
  cfg.qCap     = constrain(prefs.getInt("qcap", cfg.qCap), 0, DUTY_MAX);
  cfg.tz       = constrain(prefs.getInt("tzoffset", cfg.tz), -12, 14);
  cfg.staticOn = prefs.getBool("staticon", false);
  prefs.getString("staticip", cfg.sIp, sizeof(cfg.sIp));
  prefs.getString("staticgw", cfg.sGw, sizeof(cfg.sGw));
  prefs.getString("staticmask", cfg.sMask, sizeof(cfg.sMask));
  prefs.getString("hostname", cfg.hostname, sizeof(cfg.hostname));
  prefs.getString("title", cfg.title, sizeof(cfg.title));
  cfg.hostCtl = prefs.getBool("hostctl", false);
  prefs.end();
  if (!validHostname(cfg.hostname)) strlcpy(cfg.hostname, HOSTNAME_DEFAULT, sizeof(cfg.hostname));
  if (!cfg.title[0]) strlcpy(cfg.title, TITLE_DEFAULT, sizeof(cfg.title));
  snprintf(cfg.apSsid, sizeof(cfg.apSsid), "%s-setup", cfg.hostname);
  // sanity: a corrupt curve must never leave the fans off
  if (!(cfg.tCool > 0 && cfg.tHot > cfg.tCool && cfg.tHot < 150)) { cfg.tCool = 50; cfg.tHot = 70; }
  cfg.dutyCool = constrain(cfg.dutyCool, 0, DUTY_MAX);
  if (!(cfg.tFailsafe > cfg.tCool && cfg.tFailsafe < 150)) cfg.tFailsafe = 85;
  if (!(cfg.tAlert > 0 && cfg.tAlert < 150)) cfg.tAlert = 80;
}
static void saveCurve() {
  prefs.begin("fanctl", false);
  prefs.putFloat("t_cool", cfg.tCool); prefs.putFloat("t_hot", cfg.tHot);
  prefs.putInt("duty_cool", cfg.dutyCool); prefs.putFloat("failsafe", cfg.tFailsafe);
  prefs.end();
}
static void commitState() {        // manual mode + per-fan duty
  stateDirtyMs = 0;
  prefs.begin("fanctl", false);
  prefs.putBool("manual", cfg.manual);
  for (int i = 0; i < 4; i++) { char k[8]; snprintf(k, sizeof(k), "md%d", i); prefs.putInt(k, cfg.manualDuty[i]); }
  prefs.end();
}
static void markStateDirty() { stateDirtyMs = millis() ? millis() : 1; }
static void saveMisc() {
  prefs.begin("fanctl", false);
  prefs.putString("pushtoken", cfg.pushToken); prefs.putFloat("alerttemp", cfg.tAlert);
  prefs.putBool("buzzer", cfg.buzzer); prefs.putBool("quieton", cfg.quietOn);
  prefs.putInt("qstart", cfg.qStart); prefs.putInt("qend", cfg.qEnd); prefs.putInt("qcap", cfg.qCap); prefs.putInt("tzoffset", cfg.tz);
  prefs.putBool("staticon", cfg.staticOn);
  prefs.putString("staticip", cfg.sIp); prefs.putString("staticgw", cfg.sGw); prefs.putString("staticmask", cfg.sMask);
  prefs.end();
}
static void saveWifi() {
  prefs.begin("fanctl", false);
  prefs.putString("ssid", cfg.ssid); prefs.putString("pass", cfg.pass);
  prefs.end();
}
static void saveDevice() {
  prefs.begin("fanctl", false); prefs.putString("hostname", cfg.hostname); prefs.putString("title", cfg.title); prefs.putBool("hostctl", cfg.hostCtl); prefs.end();
}
static void saveAdminHash() {
  prefs.begin("fanctl", false); prefs.putString("adminpass", cfg.adminHash); prefs.end();
}
static void saveProfile(int idx, const char* name) {
  char k[16];
  prefs.begin("fanctl", false);
  snprintf(k, sizeof(k), "p%d_name", idx); prefs.putString(k, name);
  snprintf(k, sizeof(k), "p%d_cool", idx); prefs.putFloat(k, cfg.tCool);
  snprintf(k, sizeof(k), "p%d_hot", idx);  prefs.putFloat(k, cfg.tHot);
  snprintf(k, sizeof(k), "p%d_dc", idx);   prefs.putInt(k, cfg.dutyCool);
  prefs.end();
}
static bool loadProfile(int idx) {
  char k[16];
  prefs.begin("fanctl", true);
  snprintf(k, sizeof(k), "p%d_cool", idx); float c = prefs.getFloat(k, 0);
  snprintf(k, sizeof(k), "p%d_hot", idx);  float h = prefs.getFloat(k, 0);
  snprintf(k, sizeof(k), "p%d_dc", idx);   int d = prefs.getInt(k, -1);
  prefs.end();
  if (!(c > 0 && h > c && h < 150 && d >= 0 && d <= DUTY_MAX)) return false;
  cfg.tCool = c; cfg.tHot = h; cfg.dutyCool = d;
  autoTarget = -1;
  saveCurve();
  return true;
}

// ---------------------------------------------------------------- serial telemetry

static void parseLine(char* line) {
  if (line[0] == 0 || line[1] != ':') return;
  char tag = line[0];
  char* body = line + 2;
  lastTelemMs = millis();
  if (tag == 'T') {
    float t = atof(body);
    if (t > 0.0f && t < 150.0f) { lastTemp = t; lastTempMs = millis(); }
  } else if (tag == 'S') {
    float c, h; int dc;
    if (sscanf(body, "%f:%f:%d", &c, &h, &dc) == 3 && c > 0 && h > c && h < 150 && dc >= 0 && dc <= DUTY_MAX) {
      cfg.tCool = c; cfg.tHot = h; cfg.dutyCool = dc; autoTarget = -1; saveCurve();
      logmsg("curve via serial: %.0f/%.0f/%d", c, h, dc);
    }
  } else if (tag == 'h') {                 // host agent burst starts here: reset its lists
    cleanName(hostName, body); lastHostMs = millis(); nSvcs = 0; nScripts = 0;
  } else if (tag == 'u') { hostUp = strtoul(body, NULL, 10);
  } else if (tag == 'm') { hostMem = atoi(body);
  } else if (tag == 'k') { hostDisk = atoi(body);
  } else if (tag == 's') {
    char* sep = strchr(body, ':');
    if (sep && nSvcs < 8) { *sep = 0; cleanName(hostSvcs[nSvcs].name, body); strlcpy(hostSvcs[nSvcs].state, sep + 1, sizeof(hostSvcs[0].state)); if (hostSvcs[nSvcs].name[0]) nSvcs++; }
  } else if (tag == 'x') {
    if (nScripts < 8) { cleanName(hostScripts[nScripts], body); if (hostScripts[nScripts][0]) nScripts++; }
  } else if (tag == 'R') {                 // R:<id>:<ok|err>:<msg>
    char* p1 = strchr(body, ':'); if (!p1) return; *p1 = 0;
    char* p2 = strchr(p1 + 1, ':'); if (!p2) return; *p2 = 0;
    uint32_t id = strtoul(body, NULL, 10);
    if (hostCmd.st == 1 && id == hostCmd.id) {
      hostCmd.st = 2; hostCmd.ok = !strcmp(p1 + 1, "ok"); cleanName2(hostCmd.msg, p2 + 1, sizeof(hostCmd.msg));
      logmsg("host: cmd %lu %s: %s", (unsigned long)id, hostCmd.ok ? "ok" : "err", hostCmd.msg);
    }
  } else if (tag == 'p') {
    powerWatts = atof(body);
  } else if (tag == 'l') {
    cpuLoad = atof(body);
  } else if (tag == 't' || tag == 'f' || tag == 'v') {
    char* sep = strrchr(body, ':');
    if (!sep || sep == body) return;
    *sep = 0;
    float v = atof(sep + 1);
    if (tag == 't' && v > -40 && v < 200) upsert(temps, nTemps, MAX_TEMPS, body, v);
    else if (tag == 'f' && v >= 0 && v < 100000) upsert(fans, nFans, MAX_FANS, body, v);
    else if (tag == 'v' && v >= 0 && v < 100) upsert(volts, nVolts, MAX_VOLT, body, v);
  }
}
static void handleSerialInput() {
  static char line[96]; static uint8_t len = 0;
  int budget = 512;                        // never spend more than this per loop pass
  while (Serial.available() && budget--) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (len) { line[len] = 0; parseLine(line); len = 0; }
    } else if (len < sizeof(line) - 1) {
      line[len++] = c;
    } else {
      len = 0;                             // oversized garbage line: drop it
    }
  }
}

// ---------------------------------------------------------------- push notifications (own task, never blocks the loop)

static char pushTitle[48], pushBody[96];
static volatile bool pushBusy = false;
static void pushTask(void*) {
  WiFiClientSecure c;
  c.setInsecure();
  c.setTimeout(5000);
  bool ok = false;
  if (c.connect("api.pushbullet.com", 443)) {
    char json[200];
    int jn = snprintf(json, sizeof(json), "{\"type\":\"note\",\"title\":\"%s\",\"body\":\"%s\"}", pushTitle, pushBody);
    c.printf("POST /v2/pushes HTTP/1.1\r\nHost: api.pushbullet.com\r\nAccess-Token: %s\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", cfg.pushToken, jn);
    c.print(json);
    uint32_t t0 = millis();
    while (c.connected() && since(t0) < 5000) { if (c.available()) { if (c.read() > 0) ok = true; } else vTaskDelay(10); }
    c.stop();
  }
  logmsg(ok ? "push: sent" : "push: failed");
  pushBusy = false;
  vTaskDelete(NULL);
}
static void sendPushAsync(const char* title, const char* body) {
  if (!cfg.pushToken[0] || pushBusy || WiFi.status() != WL_CONNECTED) return;
  strlcpy(pushTitle, title, sizeof(pushTitle));
  strlcpy(pushBody, body, sizeof(pushBody));
  pushBusy = true;
  if (xTaskCreate(pushTask, "push", 10240, NULL, 1, NULL) != pdPASS) pushBusy = false;
}

// ---------------------------------------------------------------- fan control (every CONTROL_TICK_MS)

static void controlTick() {
  uint32_t now = millis();
  bool fresh = lastTemp > 0.0f && since(lastTempMs) < TEMP_TIMEOUT_MS;
  bool telemFresh = since(lastTelemMs) < TEMP_TIMEOUT_MS;

  // fan failure: a reported fan stuck near 0 RPM, only trusted while telemetry is live
  bool anyZero = false;
  if (telemFresh) for (uint8_t i = 0; i < nFans; i++) if (fans[i].v < 100.0f) anyZero = true;
  if (anyZero) {
    if (!fanFailSince) fanFailSince = now ? now : 1;
    if (!fanFail && since(fanFailSince) > FANFAIL_MS) { fanFail = true; logmsg("fan-fail: a fan reads ~0 RPM, forcing 100%%"); buzzStart(3); }
  } else {
    fanFailSince = 0;
    if (fanFail) { fanFail = false; logmsg("fan-fail: cleared"); }
  }

  // auto target from the curve, with hysteresis so tiny jitter does not retrigger the ramp
  if (fresh) {
    if (autoTarget < 0 || fabsf(lastTemp - lastCurveTemp) >= HYST) { lastCurveTemp = lastTemp; autoTarget = tempToDuty(lastTemp); }
  } else {
    autoTarget = -1; lastCurveTemp = -1000.0f;
  }
  int target = fresh ? autoTarget : DUTY_FALLBACK;
  quietNow = cfg.quietOn && inQuietHours();
  if (fresh && quietNow && target > cfg.qCap) target = cfg.qCap;

  bool wasFailsafe = failsafeActive;
  failsafeActive = fresh && lastTemp > cfg.tFailsafe;
  if (failsafeActive != wasFailsafe) logmsg(failsafeActive ? "failsafe: %.1fC > %.0fC, fans 100%%" : "failsafe: cleared", lastTemp, cfg.tFailsafe);

  if (failsafeActive || fanFail) {
    for (int i = 0; i < 4; i++) writeDuty(i, DUTY_HOT);     // emergency: immediate, no ramp
  } else {
    for (int i = 0; i < 4; i++) {
      int t = cfg.manual ? cfg.manualDuty[i] : target;
      if (duty[i] < t) writeDuty(i, min(t, duty[i] + RAMP_STEP));
      else if (duty[i] > t) writeDuty(i, max(t, duty[i] - RAMP_STEP));
    }
  }

  // alerts
  if (fresh && lastTemp > cfg.tAlert) {
    if (since(lastAlertBuzzMs) > 30000) { lastAlertBuzzMs = now; buzzStart(2); }
    if (cfg.pushToken[0] && (lastPushMs == 0 || since(lastPushMs) > 600000)) {
      lastPushMs = now ? now : 1;
      char b[96]; snprintf(b, sizeof(b), "%s %.1fC exceeded %.0fC (fans %d%%)", hotName[0] ? hotName : "Temp", lastTemp, cfg.tAlert, primaryDuty() * 100 / DUTY_MAX);
      sendPushAsync("DL180 fan alert", b);
    }
  }
}

static void sampleHistory() {
  bool fresh = lastTemp > 0.0f && since(lastTempMs) < TEMP_TIMEOUT_MS;
  histTemp[histCount % HIST_LEN] = fresh ? (int16_t)(lastTemp * 10.0f) : (int16_t)-1;
  histDuty[histCount % HIST_LEN] = (int16_t)primaryDuty();
  histCount++;
  // hottest sensor name for the UI
  float m = -1000; hotName[0] = 0;
  for (uint8_t i = 0; i < nTemps; i++) if (temps[i].v > m) { m = temps[i].v; strcpy(hotName, temps[i].name); }
}

// ---------------------------------------------------------------- BLE

#if ENABLE_BLE
class BleCmdCb : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* p, NimBLEConnInfo&) override {
    std::string s = p->getValue();
    char v[32]; strlcpy(v, s.c_str(), sizeof(v));
    char* q = v; while (*q == ' ') q++;
    int d;
    if (!strcasecmp(q, "AUTO")) { cfg.manual = false; markStateDirty(); logmsg("ble: auto"); }
    else if (!strcasecmp(q, "FULL")) { for (int i = 0; i < 4; i++) cfg.manualDuty[i] = DUTY_MAX; cfg.manual = true; markStateDirty(); logmsg("ble: full"); }
    else if (q[0] == 'f' || q[0] == 'F') {
      int fan, val;
      if (sscanf(q + 1, "%d=%d", &fan, &val) == 2 && fan >= 0 && fan < 4 && val >= 0 && val <= DUTY_MAX) { cfg.manualDuty[fan] = val; cfg.manual = true; markStateDirty(); logmsg("ble: fan%d=%d", fan, val); }
    }
    else if (sscanf(q, "%d", &d) == 1 && d >= 0 && d <= DUTY_MAX) { for (int i = 0; i < 4; i++) cfg.manualDuty[i] = d; cfg.manual = true; markStateDirty(); logmsg("ble: duty=%d", d); }
  }
};
static void initBLE() {
  NimBLEDevice::init(cfg.hostname);
  bleServer = NimBLEDevice::createServer();
  NimBLEService* svc = bleServer->createService("ffe0");
  bleTemp = svc->createCharacteristic("ffe1", NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  bleDuty = svc->createCharacteristic("ffe2", NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  bleMode = svc->createCharacteristic("ffe3", NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  bleFans = svc->createCharacteristic("ffe5", NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  bleInfo = svc->createCharacteristic("ffe6", NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  bleTemp->setValue("--"); bleDuty->setValue("1023"); bleMode->setValue("AUTO"); bleFans->setValue("no fans"); bleInfo->setValue(cfg.hostname);
  NimBLECharacteristic* cmd = svc->createCharacteristic("ffe4", NIMBLE_PROPERTY::WRITE);
  cmd->setCallbacks(new BleCmdCb());
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->setName(cfg.hostname);
  adv->addServiceUUID("ffe0");
  adv->enableScanResponse(true);
  adv->start();
  logmsg("ble: advertising as %s", cfg.hostname);
}
static void bleTick() {
  if (!bleServer || bleServer->getConnectedCount() == 0) return;
  char b[160];
  snprintf(b, sizeof(b), "%.1f", lastTemp); bleTemp->setValue(b); bleTemp->notify();
  snprintf(b, sizeof(b), "%d", primaryDuty()); bleDuty->setValue(b); bleDuty->notify();
  bleMode->setValue(failsafeActive ? "FAILSAFE" : (fanFail ? "FANFAIL" : (cfg.manual ? "MANUAL" : "AUTO"))); bleMode->notify();
  int n = 0; b[0] = 0;
  for (uint8_t i = 0; i < nFans && n < (int)sizeof(b) - 1; i++) n += snprintf(b + n, sizeof(b) - n, "%s%s:%d", i ? "," : "", fans[i].name, (int)fans[i].v);
  bleFans->setValue(nFans ? b : "no fans"); bleFans->notify();
  snprintf(b, sizeof(b), "ssid=%s,ip=%s,rssi=%d", cfg.ssid, WiFi.localIP().toString().c_str(), (int)WiFi.RSSI()); bleInfo->setValue(b); bleInfo->notify();
}
#endif

// ---------------------------------------------------------------- HTTP: auth

static bool authOK() {
  if (!cfg.adminHash[0]) return true;                 // setup mode: no password yet
  if (!sessionToken[0]) return false;
  String t = server.header("X-Token");
  if (!t.length()) t = server.arg("t");
  return t.length() == strlen(sessionToken) && t == sessionToken;
}
#define REQUIRE_AUTH() do { if (!authOK()) { sendErr(401, "unauthorized"); return; } } while (0)
static void noteCommand(int val) {
  strlcpy(lastCmdIp, server.client().remoteIP().toString().c_str(), sizeof(lastCmdIp));
  lastCmdVal = val; lastCmdMs = millis() ? millis() : 1;
}

static void handleAuth() {
  jbegin(); jf("{\"set\":%s}", cfg.adminHash[0] ? "true" : "false"); sendJson();
}
static void handleLogin() {
  if (loginLockUntil && (int32_t)(millis() - loginLockUntil) < 0) { sendErr(429, "too many attempts, wait 30 s"); return; }
  String pass = server.arg("pass");
  if (!pass.length() || pass.length() > 64) { sendErr(400, "password required"); return; }
  char h[65]; sha256hex(pass.c_str(), h);
  if (!cfg.adminHash[0]) {
    strcpy(cfg.adminHash, h); saveAdminHash();
    logmsg("auth: admin password set by %s", server.client().remoteIP().toString().c_str());
  } else if (strcmp(h, cfg.adminHash) != 0) {
    if (++loginFails >= LOGIN_MAX_FAIL) { loginFails = 0; loginLockUntil = millis() + LOGIN_LOCK_MS; logmsg("auth: lockout after failures from %s", server.client().remoteIP().toString().c_str()); }
    sendErr(401, "wrong password"); return;
  } else {
    logmsg("auth: login from %s", server.client().remoteIP().toString().c_str());
  }
  loginFails = 0; genToken();
  jbegin(); jf("{\"ok\":true,\"token\":\"%s\"}", sessionToken); sendJson();
}
static void handleLogout() { sessionToken[0] = 0; sendOk(); }
static void handlePassword() {
  REQUIRE_AUTH();
  String pass = server.arg("pass");
  if (pass.length() < 4 || pass.length() > 64) { sendErr(400, "4..64 characters"); return; }
  sha256hex(pass.c_str(), cfg.adminHash); saveAdminHash(); genToken();
  logmsg("auth: password changed");
  jbegin(); jf("{\"ok\":true,\"token\":\"%s\"}", sessionToken); sendJson();
}

// ---------------------------------------------------------------- HTTP: pages + telemetry

static void handleRoot() {
  if (server.header("If-None-Match") == "\"" FW_VERSION "\"") { server.send(304, "text/plain", ""); return; }
  server.sendHeader("Content-Encoding", "gzip");
  server.sendHeader("Cache-Control", "no-cache");
  server.sendHeader("ETag", "\"" FW_VERSION "\"");
  server.send_P(200, "text/html", (PGM_P)DASH_GZ, DASH_GZ_LEN);
}
static void handleManifest() {
  jbegin(); jf("{\"name\":\"%s\",\"short_name\":\"Fans\",\"display\":\"standalone\",\"start_url\":\"/\",\"background_color\":\"#0b0f17\",\"theme_color\":\"#0b0f17\"}", cfg.title); sendJson();
}
static void handleStatus() {
  REQUIRE_AUTH();
  bool fresh = lastTemp > 0.0f && since(lastTempMs) < TEMP_TIMEOUT_MS;
  struct tm ti; bool synced = timeSynced(&ti);
  int at = autoTarget >= 0 ? autoTarget : (fresh ? tempToDuty(lastTemp) : DUTY_FALLBACK);
  int target = (failsafeActive || fanFail) ? DUTY_HOT : (cfg.manual ? manualMax() : (fresh ? (quietNow ? min(at, cfg.qCap) : at) : DUTY_FALLBACK));
  jbegin();
  jf("{\"ver\":\"%s\",\"title\":\"%s\",\"hostname\":\"%s\",\"mode\":\"%s\",\"temp\":%.1f,\"temp_fresh\":%s,\"hot\":\"%s\"", FW_VERSION, cfg.title, cfg.hostname, cfg.manual ? "manual" : "auto", lastTemp, fresh ? "true" : "false", hotName);
  jf(",\"duty\":%d,\"duties\":[%d,%d,%d,%d],\"target\":%d", primaryDuty(), duty[0], duty[1], duty[2], duty[3], target);
  jf(",\"manual_duties\":[%d,%d,%d,%d]", cfg.manualDuty[0], cfg.manualDuty[1], cfg.manualDuty[2], cfg.manualDuty[3]);
  jf(",\"t_cool\":%.0f,\"t_hot\":%.0f,\"duty_cool\":%d", cfg.tCool, cfg.tHot, cfg.dutyCool);
  jf(",\"uptime\":%lu,\"heap\":%u,\"power\":%.1f,\"load\":%.2f", (unsigned long)(millis() / 1000), (unsigned)ESP.getFreeHeap(), powerWatts, cpuLoad);
  jf(",\"rssi\":%d,\"ssid\":\"%s\",\"ip\":\"%s\",\"mac\":\"%s\",\"ap\":%s", WiFi.status() == WL_CONNECTED ? (int)WiFi.RSSI() : 0, cfg.ssid,
     (apMode && WiFi.status() != WL_CONNECTED ? WiFi.softAPIP() : WiFi.localIP()).toString().c_str(), WiFi.macAddress().c_str(), apMode ? "true" : "false");
  jf(",\"failsafe\":%s,\"failsafe_t\":%.0f,\"fan_fail\":%s,\"alert_t\":%.0f,\"push_set\":%s,\"buzzer\":%s",
     failsafeActive ? "true" : "false", cfg.tFailsafe, fanFail ? "true" : "false", cfg.tAlert, cfg.pushToken[0] ? "true" : "false", cfg.buzzer ? "true" : "false");
  jf(",\"quiet_on\":%s,\"quiet_now\":%s,\"quiet_start\":%d,\"quiet_end\":%d,\"quiet_cap\":%d,\"tz\":%d",
     cfg.quietOn ? "true" : "false", quietNow ? "true" : "false", cfg.qStart, cfg.qEnd, cfg.qCap, cfg.tz);
  if (synced) jf(",\"time\":\"%02d:%02d\"", ti.tm_hour, ti.tm_min); else jf(",\"time\":\"\"");
  jf(",\"static_on\":%s,\"static_ip\":\"%s\",\"static_gw\":\"%s\",\"static_mask\":\"%s\"", cfg.staticOn ? "true" : "false", cfg.sIp, cfg.sGw, cfg.sMask);
  jf(",\"last_cmd\":\"%s\",\"last_cmd_val\":%d,\"last_cmd_age\":%lu", lastCmdIp, lastCmdVal, lastCmdMs ? (unsigned long)(since(lastCmdMs) / 1000) : 0UL);
#if ENABLE_BLE
  jf(",\"ble\":%d", bleServer ? (int)bleServer->getConnectedCount() : 0);
#else
  jf(",\"ble\":-1");
#endif
  jf(",\"host\":{\"agent\":%s,\"ctl\":%s,\"name\":\"%s\",\"up\":%lu,\"mem\":%d,\"disk\":%d,\"svcs\":[",
     (lastHostMs && since(lastHostMs) < 30000) ? "true" : "false", cfg.hostCtl ? "true" : "false", hostName, (unsigned long)hostUp, hostMem, hostDisk);
  for (uint8_t i = 0; i < nSvcs; i++) jf("%s{\"n\":\"%s\",\"s\":\"%s\"}", i ? "," : "", hostSvcs[i].name, hostSvcs[i].state);
  jf("],\"scripts\":[");
  for (uint8_t i = 0; i < nScripts; i++) jf("%s\"%s\"", i ? "," : "", hostScripts[i]);
  jf("],\"cmd\":{\"id\":%lu,\"st\":\"%s\",\"ok\":%s,\"msg\":\"%s\"}}", (unsigned long)hostCmd.id,
     hostCmd.st == 0 ? "idle" : (hostCmd.st == 1 ? "pending" : "done"), hostCmd.ok ? "true" : "false", hostCmd.msg);
  jreadings("temps", temps, nTemps, 1);
  jreadings("fans", fans, nFans, 0);
  jreadings("volts", volts, nVolts, 2);
  jf("}");
  sendJson();
}
static void handleHist() {
  REQUIRE_AUTH();
  int n = histCount < HIST_LEN ? histCount : HIST_LEN;
  jbegin(); jf("{\"iv\":%d,\"t\":[", (int)(HIST_IV_MS / 1000));
  for (int i = 0; i < n; i++) { int16_t v = histTemp[(histCount - n + i) % HIST_LEN]; if (v < 0) jf("%snull", i ? "," : ""); else jf("%s%d", i ? "," : "", v); }
  jf("],\"d\":[");
  for (int i = 0; i < n; i++) jf("%s%d", i ? "," : "", histDuty[(histCount - n + i) % HIST_LEN]);
  jf("]}");
  sendJson();
}
static void handleLog() {
  REQUIRE_AUTH();
  int n = logCount < LOG_LEN ? logCount : LOG_LEN;
  jbegin(); jf("{\"log\":[");
  for (int i = 0; i < n; i++) {
    const char* s = logBuf[(logCount - n + i) % LOG_LEN];
    jf("%s\"", i ? "," : "");
    for (; *s && jl < sizeof(jb) - 8; s++) { if (*s == '"' || *s == '\\') jf("\\%c", *s); else if ((uint8_t)*s >= 0x20) jf("%c", *s); }
    jf("\"");
  }
  jf("]}");
  sendJson();
}

// ---------------------------------------------------------------- HTTP: control

static void handleDuty() {
  REQUIRE_AUTH();
  if (!server.hasArg("d")) { sendErr(400, "d required"); return; }
  int d = constrain(server.arg("d").toInt(), 0, DUTY_MAX);
  if (server.hasArg("f")) { int f = constrain(server.arg("f").toInt(), 0, 3); cfg.manualDuty[f] = d; }
  else for (int i = 0; i < 4; i++) cfg.manualDuty[i] = d;
  cfg.manual = true; markStateDirty(); noteCommand(d);
  logmsg("manual: %s=%d from %s", server.hasArg("f") ? "fan" : "all", d, lastCmdIp);
  jbegin(); jf("{\"ok\":true,\"duty\":%d}", manualMax()); sendJson();
}
static void handleAuto() {
  REQUIRE_AUTH();
  cfg.manual = false; autoTarget = -1; markStateDirty(); noteCommand(-1);
  logmsg("auto mode from %s", lastCmdIp);
  sendOk();
}
static void handleCurve() {
  REQUIRE_AUTH();
  float c = server.hasArg("cool") ? server.arg("cool").toFloat() : cfg.tCool;
  float h = server.hasArg("hot")  ? server.arg("hot").toFloat()  : cfg.tHot;
  int  dc = server.hasArg("dc")   ? server.arg("dc").toInt()     : cfg.dutyCool;
  if (!(c >= 10 && c < 140 && h > c && h <= 150 && dc >= 0 && dc <= DUTY_MAX)) { sendErr(400, "invalid curve (10<=cool<hot<=150, 0<=dc<=1023)"); return; }
  cfg.tCool = c; cfg.tHot = h; cfg.dutyCool = dc; autoTarget = -1; saveCurve();
  logmsg("curve: %.0f/%.0f/%d", c, h, dc);
  sendOk();
}
static void handleProfile() {
  REQUIRE_AUTH();
  if (server.hasArg("save")) {
    int idx = server.arg("save").toInt();
    if (idx < 0 || idx >= PROF_COUNT) { sendErr(400, "bad slot"); return; }
    char nm[24]; strlcpy(nm, server.hasArg("name") && server.arg("name").length() ? server.arg("name").c_str() : "Profile", sizeof(nm));
    char clean[24]; cleanName(clean, nm);
    saveProfile(idx, clean); sendOk(); return;
  }
  if (server.hasArg("load")) {
    int idx = server.arg("load").toInt();
    if (idx < 0 || idx >= PROF_COUNT || !loadProfile(idx)) { sendErr(400, "empty or invalid slot"); return; }
    logmsg("profile %d loaded", idx); sendOk(); return;
  }
  jbegin(); jf("[");
  prefs.begin("fanctl", true);
  for (int i = 0; i < PROF_COUNT; i++) {
    char k[16], nm[24];
    snprintf(k, sizeof(k), "p%d_name", i); prefs.getString(k, nm, sizeof(nm)); if (!prefs.isKey(k)) nm[0] = 0;
    snprintf(k, sizeof(k), "p%d_cool", i); float c = prefs.getFloat(k, 0);
    snprintf(k, sizeof(k), "p%d_hot", i);  float h = prefs.getFloat(k, 0);
    snprintf(k, sizeof(k), "p%d_dc", i);   int d = prefs.getInt(k, 0);
    char cn[24]; cleanName(cn, nm);
    jf("%s{\"i\":%d,\"n\":\"%s\",\"c\":%.0f,\"h\":%.0f,\"d\":%d}", i ? "," : "", i, cn, c, h, d);
  }
  prefs.end();
  jf("]"); sendJson();
}
static void handleFailsafe() {
  REQUIRE_AUTH();
  float t = server.arg("t").toFloat();
  if (!(t > cfg.tCool && t < 150)) { sendErr(400, "must be above the cool point and below 150"); return; }
  cfg.tFailsafe = t; saveCurve(); logmsg("failsafe: %.0fC", t); sendOk();
}
static void handleAlert() {
  REQUIRE_AUTH();
  if (server.hasArg("t")) { float t = server.arg("t").toFloat(); if (!(t > 0 && t < 150)) { sendErr(400, "0 < t < 150"); return; } cfg.tAlert = t; }
  if (server.hasArg("buzzer")) cfg.buzzer = server.arg("buzzer") == "1";
  if (server.hasArg("on")) cfg.buzzer = server.arg("on") == "1";        // legacy /buzzer?on=
  saveMisc(); sendOk();
}
static void handleQuiet() {
  REQUIRE_AUTH();
  if (server.hasArg("on"))    cfg.quietOn = server.arg("on") == "1";
  if (server.hasArg("start")) cfg.qStart = constrain(server.arg("start").toInt(), 0, 23);
  if (server.hasArg("end"))   cfg.qEnd   = constrain(server.arg("end").toInt(), 0, 23);
  if (server.hasArg("cap"))   cfg.qCap   = constrain(server.arg("cap").toInt(), 0, DUTY_MAX);
  if (server.hasArg("tz"))    { cfg.tz = constrain(server.arg("tz").toInt(), -12, 14); applyTz(); }
  saveMisc(); sendOk();
}
static void handlePush() {
  REQUIRE_AUTH();
  if (server.hasArg("token")) { strlcpy(cfg.pushToken, server.arg("token").c_str(), sizeof(cfg.pushToken)); lastPushMs = 0; saveMisc(); logmsg("push: token %s", cfg.pushToken[0] ? "set" : "cleared"); }
  if (server.hasArg("t")) { float t = server.arg("t").toFloat(); if (t > 0 && t < 150) { cfg.tAlert = t; saveMisc(); } }
  sendOk();
}
static void handleWifi() {
  REQUIRE_AUTH();
  if (!server.hasArg("ssid")) {
    jbegin(); jf("{\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":%d}", cfg.ssid, WiFi.localIP().toString().c_str(), (int)WiFi.RSSI()); sendJson(); return;
  }
  if (!server.arg("ssid").length() || server.arg("ssid").length() > 32 || server.arg("pass").length() > 64) { sendErr(400, "bad ssid/pass"); return; }
  strlcpy(cfg.ssid, server.arg("ssid").c_str(), sizeof(cfg.ssid));
  strlcpy(cfg.pass, server.arg("pass").c_str(), sizeof(cfg.pass));
  saveWifi(); logmsg("wifi: new credentials for %s", cfg.ssid);
  sendOk();
  wifiApplyAtMs = millis() + 500;          // applied from loop() after the reply is out
}
static void handleStatic() {
  REQUIRE_AUTH();
  if (!server.hasArg("ip")) { jbegin(); jf("{\"on\":%s,\"ip\":\"%s\"}", cfg.staticOn ? "true" : "false", cfg.sIp); sendJson(); return; }
  String ip = server.arg("ip"), gw = server.arg("gw"), mask = server.arg("mask");
  IPAddress a, b, c;
  if (ip.length() == 0) { cfg.staticOn = false; cfg.sIp[0] = cfg.sGw[0] = cfg.sMask[0] = 0; }
  else if (a.fromString(ip) && b.fromString(gw) && c.fromString(mask)) {
    cfg.staticOn = true; strlcpy(cfg.sIp, ip.c_str(), 16); strlcpy(cfg.sGw, gw.c_str(), 16); strlcpy(cfg.sMask, mask.c_str(), 16);
  } else { sendErr(400, "invalid address"); return; }
  saveMisc(); if (stateDirtyMs) commitState();
  logmsg("network: %s, rebooting", cfg.staticOn ? "static IP" : "DHCP");
  sendOk(); rebootAtMs = millis() + 500;
}
static void handleDevice() {
  REQUIRE_AUTH();
  bool reboot = false;
  if (server.hasArg("title")) {
    char t[41]; cleanName2(t, server.arg("title").c_str(), sizeof(t));
    if (!t[0]) { sendErr(400, "title required"); return; }
    strlcpy(cfg.title, t, sizeof(cfg.title));
  }
  if (server.hasArg("hostname")) {
    String h = server.arg("hostname"); h.trim(); h.toLowerCase();
    if (!validHostname(h.c_str())) { sendErr(400, "hostname: 1-32 letters, digits or '-'"); return; }
    if (strcmp(h.c_str(), cfg.hostname) != 0) { strlcpy(cfg.hostname, h.c_str(), sizeof(cfg.hostname)); reboot = true; }
  }
  if (server.hasArg("hostctl")) { cfg.hostCtl = server.arg("hostctl") == "1"; logmsg("device: host control %s", cfg.hostCtl ? "enabled" : "disabled"); }
  saveDevice();
  logmsg("device: title='%s' hostname=%s%s", cfg.title, cfg.hostname, reboot ? " (rebooting)" : "");
  jbegin(); jf("{\"ok\":true,\"reboot\":%s}", reboot ? "true" : "false"); sendJson();
  if (reboot) { if (stateDirtyMs) commitState(); rebootAtMs = millis() + 500; }
}
static bool safeArg(const String& v) {
  if (v.length() > 32) return false;
  for (unsigned i = 0; i < v.length(); i++) { char c = v[i]; if (!(isalnum((unsigned char)c) || c == '_' || c == '.' || c == '@' || c == '-')) return false; }
  return true;
}
static void handleCmd() {
  REQUIRE_AUTH();
  if (!cfg.hostCtl) { sendErr(403, "server control is disabled (Settings > Device)"); return; }
  if (!lastHostMs || since(lastHostMs) > 30000) { sendErr(503, "host agent not connected"); return; }
  if (hostCmd.st == 1) { sendErr(409, "a command is still running"); return; }
  String c = server.arg("c"), n = server.arg("n"), a = server.arg("a");
  static const char* allowed[] = {"ping", "shutdown", "reboot", "bmc_reset", "service", "script"};
  bool okc = false; for (const char* x : allowed) if (c == x) okc = true;
  if (!okc || !safeArg(n) || !safeArg(a)) { sendErr(400, "bad command"); return; }
  hostCmd.id++; hostCmd.st = 1; hostCmd.ok = false; hostCmd.msg[0] = 0; hostCmd.sentMs = millis();
  Serial.printf("C:%lu:%s", (unsigned long)hostCmd.id, c.c_str());
  if (n.length()) Serial.printf(":%s", n.c_str());
  if (a.length()) Serial.printf(":%s", a.c_str());
  Serial.println();
  logmsg("host: cmd %lu %s %s %s from %s", (unsigned long)hostCmd.id, c.c_str(), n.c_str(), a.c_str(), server.client().remoteIP().toString().c_str());
  jbegin(); jf("{\"ok\":true,\"id\":%lu}", (unsigned long)hostCmd.id); sendJson();
}
static void handleReboot() {
  REQUIRE_AUTH();
  if (stateDirtyMs) commitState();
  logmsg("reboot requested from %s", server.client().remoteIP().toString().c_str());
  sendOk(); rebootAtMs = millis() + 500;
}

// ---------------------------------------------------------------- HTTP: OTA upload

static void handleUpdateGET() { server.send(200, "text/plain", "POST a firmware .bin (app image) as multipart field 'firmware' to /update."); }
static void handleUpdatePOST() {
  if (!updateAuth) { sendErr(401, "unauthorized"); return; }
  server.sendHeader("Connection", "close");
  if (Update.hasError()) { jbegin(); jf("{\"ok\":false,\"err\":\"%s\"}", Update.errorString()); server.send(500, "application/json", jb); return; }
  sendOk(); rebootAtMs = millis() + 500;
}
static void handleUpdateUpload() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    updateAuth = authOK();
    if (!updateAuth) { logmsg("update: rejected (unauthorized)"); return; }
    if (stateDirtyMs) commitState();
    logmsg("update: start %s", up.filename.c_str());
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) logmsg("update: %s", Update.errorString());
  } else if (!updateAuth) {
    return;
  } else if (up.status == UPLOAD_FILE_WRITE) {
    esp_task_wdt_reset();                   // a 1.4 MB upload can take longer than the watchdog timeout
    if (Update.write(up.buf, up.currentSize) != up.currentSize) logmsg("update: %s", Update.errorString());
  } else if (up.status == UPLOAD_FILE_END) {
    if (Update.end(true)) logmsg("update: ok (%u bytes), rebooting", (unsigned)up.totalSize);
    else logmsg("update: %s", Update.errorString());
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort(); logmsg("update: aborted");
  }
}

static void handleNotFound() { sendErr(404, "not found"); }

// ---------------------------------------------------------------- WiFi

static void startNetServices() {          // called on every GOT_IP
  if (MDNS.begin(cfg.hostname)) MDNS.addService("http", "tcp", 80);
  if (!otaStarted) { ArduinoOTA.setHostname(cfg.hostname); ArduinoOTA.begin(); otaStarted = true; }
  applyTz();
}
static void onWifiEvent(arduino_event_id_t ev) {   // runs in the network task: only set flags here
  if (ev == ARDUINO_EVENT_WIFI_STA_GOT_IP) { gotIpPending = true; wifiDownSince = 0; }
  else if (ev == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) { if (!wifiDownSince) wifiDownSince = millis() ? millis() : 1; }
}
static void onGotIp() {                               // from loop()
  gotIpPending = false; wifiEverUp = true;
  logmsg("wifi: connected %s ip=%s rssi=%d", cfg.ssid, WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
  startNetServices();
  if (apMode) { WiFi.softAPdisconnect(true); WiFi.mode(WIFI_STA); apMode = false; logmsg("wifi: setup AP closed"); }
}
static void wifiConnect() {
  WiFi.disconnect(false, false);
  if (cfg.staticOn && cfg.sIp[0]) {
    IPAddress ip, gw, mask;
    if (ip.fromString(cfg.sIp) && gw.fromString(cfg.sGw) && mask.fromString(cfg.sMask)) WiFi.config(ip, gw, mask, gw);
  } else {
    WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE);   // back to DHCP
  }
  lastWifiRetry = millis();
  if (!cfg.ssid[0]) return;                // no credentials yet: wifiTick() opens the setup AP
  WiFi.begin(cfg.ssid, cfg.pass);
}
static void wifiTick() {
  if (gotIpPending) onGotIp();
  if (WiFi.status() == WL_CONNECTED) return;
  if (!wifiDownSince) { wifiDownSince = millis() ? millis() : 1; if (wifiEverUp) logmsg("wifi: disconnected"); }
  if (cfg.ssid[0] && since(lastWifiRetry) > WIFI_RETRY_MS) { logmsg("wifi: retrying %s", cfg.ssid); wifiConnect(); }
  if (!apMode && (!cfg.ssid[0] || since(wifiDownSince) > WIFI_AP_FALLBACK_MS)) {
    apMode = true;
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP(cfg.apSsid, AP_PASS);
    logmsg("wifi: %s, setup AP '%s' at %s", cfg.ssid[0] ? "no connection for 2 min" : "no credentials", cfg.apSsid, WiFi.softAPIP().toString().c_str());
  }
}

// ---------------------------------------------------------------- setup / loop

void setup() {
  Serial.setRxBufferSize(2048);
  Serial.begin(115200);

  // fans first: full speed is the safe state until telemetry arrives
  for (int i = 0; i < 4; i++) {
    ledcAttach(FAN_PINS[i], PWM_FREQ, PWM_RES);
    GPIO.pin[FAN_PINS[i]].pad_driver = 1;   // open-drain
    ledcWrite(FAN_PINS[i], DUTY_MAX);
  }
  pinMode(BUZZER_PIN, OUTPUT); digitalWrite(BUZZER_PIN, LOW);

  loadConfig();
  logmsg("boot: %s v%s (%s)", cfg.title, FW_VERSION, cfg.hostname);
  logmsg("cfg: cool=%.0f hot=%.0f dc=%d failsafe=%.0f mode=%s", cfg.tCool, cfg.tHot, cfg.dutyCool, cfg.tFailsafe, cfg.manual ? "MANUAL" : "AUTO");
  if (cfg.manual) for (int i = 0; i < 4; i++) writeDuty(i, cfg.manualDuty[i]);

  // task watchdog: the core already started it at 5 s; stretch to 15 s and watch the loop task
  esp_task_wdt_config_t wdt = { .timeout_ms = 15000, .idle_core_mask = 0, .trigger_panic = true };
  if (esp_task_wdt_reconfigure(&wdt) != ESP_OK) esp_task_wdt_init(&wdt);
  esp_task_wdt_add(NULL);

#if ENABLE_BLE
  initBLE();
#endif

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(cfg.hostname);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);                     // lower latency, steadier connection for a mains-powered device
  WiFi.onEvent(onWifiEvent);
  wifiConnect();
  logmsg(cfg.ssid[0] ? "wifi: connecting to %s" : "wifi: no credentials saved, setup AP will open", cfg.ssid);

  static const char* hdrs[] = { "X-Token", "If-None-Match" };
  server.collectHeaders(hdrs, 2);
  server.on("/", handleRoot);
  server.on("/manifest.json", handleManifest);
  server.on("/auth", handleAuth);
  server.on("/login", handleLogin);
  server.on("/logout", handleLogout);
  server.on("/password", handlePassword);
  server.on("/status", handleStatus);
  server.on("/hist", handleHist);
  server.on("/log", handleLog);
  server.on("/duty", handleDuty);
  server.on("/auto", handleAuto);
  server.on("/curve", handleCurve);
  server.on("/profile", handleProfile);
  server.on("/failsafe", handleFailsafe);
  server.on("/alert", handleAlert);
  server.on("/buzzer", handleAlert);
  server.on("/quiet", handleQuiet);
  server.on("/push", handlePush);
  server.on("/wifi", handleWifi);
  server.on("/static", handleStatic);
  server.on("/device", handleDevice);
  server.on("/cmd", handleCmd);
  server.on("/reboot", handleReboot);
  server.on("/update", HTTP_GET, handleUpdateGET);
  server.on("/update", HTTP_POST, handleUpdatePOST, handleUpdateUpload);
  server.onNotFound(handleNotFound);
  server.begin();
  logmsg("http: listening on :80");
}

void loop() {
  static uint32_t lastControl = 0;
  esp_task_wdt_reset();

  handleSerialInput();

  if (since(lastControl) >= CONTROL_TICK_MS) { lastControl = millis(); controlTick(); }
  buzzTick();

  if (since(lastHistMs) >= HIST_IV_MS) {
    lastHistMs = millis();
    sampleHistory();
#if ENABLE_BLE
    bleTick();
#endif
  }

  if (stateDirtyMs && since(stateDirtyMs) > NVS_DEBOUNCE_MS) commitState();
  if (hostCmd.st == 1 && since(hostCmd.sentMs) > HOST_CMD_TIMEOUT_MS) { hostCmd.st = 2; hostCmd.ok = false; strcpy(hostCmd.msg, "no reply from host agent"); logmsg("host: cmd %lu timed out", (unsigned long)hostCmd.id); }

  wifiTick();
  if (otaStarted && WiFi.status() == WL_CONNECTED) ArduinoOTA.handle();
  server.handleClient();

  if (wifiApplyAtMs && (int32_t)(millis() - wifiApplyAtMs) >= 0) { wifiApplyAtMs = 0; wifiDownSince = 0; wifiConnect(); }
  if (rebootAtMs && (int32_t)(millis() - rebootAtMs) >= 0) { Serial.flush(); ESP.restart(); }

  delay(1);                                 // yield to WiFi/BLE tasks
}
