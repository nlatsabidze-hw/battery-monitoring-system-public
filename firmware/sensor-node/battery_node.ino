/* ============================================================================
   BATTERY MONITORING SYSTEM  —  sensor node  (one per battery)
   Superior Laundry Equipment / warehouse stackers

   Hardware (this node):
     24 V / 36 V battery  --[fuse]--> wide-input buck (XL7015, 8-80V -> 5V) -> ESP32 5V
     battery (+) --[R1]--+--[R2]-- GND        voltage divider
                         |
                       [C 0.1uF]-- GND        RC filter on the ADC node
                         |
                         +--> ADS1115 A0       16-bit I2C ADC
     ADS1115  VDD=3.3V  GND=GND  SDA/SCL=I2C  ADDR=GND (0x48)

   What it does:
     Samples the battery voltage locally at 1 Hz, and reports to the cloud
     sparingly per the project's reporting contract (docs/architecture.md 4.3):
       - heartbeat: one row every ~60 s when the voltage is stable
       - report-by-exception: send immediately on a significant change
       - median of the window (not mean) so motor load-sag doesn't skew it
       - jitter each send; buffer offline and backfill on reconnect

   It writes one row to Supabase `readings`:  { stacker_id, voltage [, current] }.
   `current` (A) is included only on nodes that have a Hall current clamp (YHDC
   HSTS30 on ADS1115 A2-A3); it is the mean over the reporting interval, which is
   what coulomb counting integrates. created_at is set by the server for live
   rows; backfilled rows carry their own measured timestamp.

   SECURITY NOTE (docs/architecture.md 4.2 / 7):
     This build POSTs straight to PostgREST with the anon key (what the current
     schema grants and what the desk display already does). That key can insert
     arbitrary readings. The documented production design is to POST to a
     device-authenticated ingestion endpoint that holds the service-role key
     server-side, with no database key on the node. SB_URL below is just an
     endpoint string, so you can repoint it at that function later without
     touching this logic. TLS is currently setInsecure() (see architecture 7) —
     verify/pin the CA before field deployment.

   LIBRARIES (Arduino Library Manager):
     - Adafruit ADS1X15
     - ArduinoJson   (only used for safe JSON building)

   Credentials/config are NOT compiled in — they live in NVS (Preferences),
   written once by sensor-node/provision/provision.ino, so this image carries
   no secrets and can be built publicly.
   ============================================================================ */

#include <WiFi.h>
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <Wire.h>
#include <Adafruit_ADS1X15.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <HTTPUpdate.h>
#include <ArduinoJson.h>
#include <time.h>
#include <math.h>

/* ------------------------------- WIRING ----------------------------------- */
// I2C pins to the ADS1115. Defaults are the classic ESP32 (WROOM-32 / ESP32-D)
// I2C pins, which is this build's board.
//   ESP32-D / WROOM-32 : SDA=21  SCL=22   (these defaults)
//   ESP32-C3           : SDA=4   SCL=5    (C3 has no GPIO22)
#define I2C_SDA        21
#define I2C_SCL        22
#define ADS_ADDR       0x48        // ADDR tied to GND

/* ------------------------- MEASUREMENT CONSTANTS -------------------------- */
// Divider ratio = (R1 + R2) / R2.  220k / 10k = 23.0 ; 150k / 10k = 16.0.
// This is the NOMINAL value; calibrate per node (see CAL below) because real
// resistors have tolerance. The provisioned NVS value overrides this default.
#define DIVIDER_RATIO_DEFAULT  23.0f

// ADS1115 gain. GAIN_ONE = +/-4.096 V full scale -> plenty of headroom:
// at ratio 23 it can read up to 4.096*23 = 94 V, and resolution is
// 0.1875 mV/bit * 23 ~= 4.3 mV at the battery. Do NOT use a tighter gain:
// lead-acid equalization can push a 36 V pack to ~48 V (48/23 = 2.09 V),
// which would clip GAIN_TWO (+/-2.048 V).
#define ADS_GAIN       GAIN_ONE

/* --------------------------- REPORTING CONTRACT --------------------------- */
#define SAMPLE_MS          1000UL     // 1 Hz local sampling
#define WINDOW_N           60         // rolling window = last 60 samples (~60 s)
#define HEARTBEAT_MS       60000UL    // send at least this often when stable
#define JITTER_MS          5000UL     // +/- random jitter added to each window
// "significant change" deadband is computed from the pack size:
//   0.10 V per 12 V block  ->  36 V = 0.30 V, 24 V = 0.20 V
#define DEADBAND_PER_BLOCK 0.10f
#define THRESH_HYST        0.15f      // hysteresis around the charge threshold

#define OFFLINE_CAP        180        // buffered rows kept while offline
#define TZ_INFO            "UTC0"     // timestamps are stored/sent in UTC

/* ----------------------- CONFIG FROM SERVER (sensor_nodes) ---------------- */
// Identity + calibration come from the Supabase `sensor_nodes` row whose `mac`
// matches this chip, fetched at boot and every FETCH_CFG_MS, and cached in NVS.
// So one firmware image serves every node, and cal / stacker_id can be changed
// online (edit the row) with no re-flash. WiFi + Supabase creds still come from
// NVS (provisioned once over USB). An unregistered node (stacker_id 0) does not
// post until a row is added for its MAC.
#define FETCH_CFG_MS   300000UL       // re-read config every 5 min

/* -------------------------------- OTA ------------------------------------- */
// Flash once over USB; after that updates arrive wirelessly, exactly like the
// desk display (desk_display_4in.ino). Two paths:
//   - ArduinoOTA : push over the LAN from the IDE.
//   - pull-OTA   : on boot + hourly, fetch this node's version.txt from a public
//                  GitHub release and self-flash if the build number is newer.
// The node uses its OWN release channel (tag/asset prefix "sensor-node") so it
// never pulls the desk display's firmware, which lives under "latest".
// SECURITY (docs/architecture.md 7): setInsecure() + version-only trust, same as
// the display. Verify/pin TLS and sign images before field deployment.
#define OTA_HOSTNAME  "stacker-node"
#ifndef FW_VERSION
#define FW_VERSION    0                // CI overrides this with the build number
#endif
#define FW_REPO       "nlatsabidze-hw/battery-monitoring-system-fw"  // public: OTA bins only
#define FW_ASSET      "sensor-node"    // release tag + asset prefix for this firmware
#define FW_CHECK_MS   3600000UL        // check hourly

/* ------------------------------- GLOBALS ---------------------------------- */
Preferences prefs;
WiFiMulti wifiMulti;
String WIFI_SSID, WIFI_PASS, SB_URL, SB_KEY;
String nodeMac;                        // this chip's STA MAC = its identity
int    STACKER_ID   = 0;               // 0 = unregistered (no sensor_nodes row yet)
float  NOMINAL_V    = 36.0f;
String CHEM         = "lead";          // "lead" | "lifepo4"
float  DIVIDER_RATIO = DIVIDER_RATIO_DEFAULT;
float  CAL          = 1.0f;             // fine calibration multiplier (NVS "cal")
// Hall current-clamp scale, mV per amp (sensor_nodes.current_mv_per_a). 0 = no
// clamp on this node -> no current is read or reported. A NEGATIVE value flips
// the sign, so a reversed clamp arrow is corrected online with no reflash.
float  CUR_MV_PER_A = 0.0f;
// Zero-offset tare (Amps): reported = raw - CUR_OFFSET_A, so a value measured at
// rest (no load) makes idle current read ~0. Per-node (sensor_nodes.current_offset_a).
float  CUR_OFFSET_A = 0.0f;

Adafruit_ADS1115 ads;
bool adsOk = false;

float   sampleBuf[WINDOW_N];
int     sampleCount = 0;                // fills up to WINDOW_N, then slides
uint32_t lastSampleMs = 0;
uint32_t windowStartMs = 0;
uint32_t curHeartbeatMs = HEARTBEAT_MS; // jittered per window

float   lastSentV = NAN;                // last value actually reported
bool    charging  = false;              // hysteresis state for threshold crossing
bool    haveSent  = false;

// current accumulated since the last send -> interval mean (A) posted with the row
double  curSum = 0.0;
int     curN   = 0;

// offline ring buffer (value + epoch seconds)
struct Pending { float v; time_t t; };
Pending offline[OFFLINE_CAP];
int offHead = 0, offTail = 0, offLen = 0;

/* ------------------------------- HELPERS ---------------------------------- */
float chargeThreshold() {
  return (CHEM == "lifepo4") ? NOMINAL_V * 1.12f : NOMINAL_V * 1.10f;
}
float deadbandV() {
  float blocks = NOMINAL_V / 12.0f;
  if (blocks < 1.0f) blocks = 1.0f;
  return DEADBAND_PER_BLOCK * blocks;
}

// median of the current window (robust against motor load-sag transients)
float windowMedian() {
  int n = sampleCount;
  if (n <= 0) return NAN;
  static float tmp[WINDOW_N];
  for (int i = 0; i < n; i++) tmp[i] = sampleBuf[i];
  // simple insertion sort — n <= 60
  for (int i = 1; i < n; i++) {
    float k = tmp[i]; int j = i - 1;
    while (j >= 0 && tmp[j] > k) { tmp[j + 1] = tmp[j]; j--; }
    tmp[j + 1] = k;
  }
  return (n & 1) ? tmp[n / 2] : 0.5f * (tmp[n / 2 - 1] + tmp[n / 2]);
}

void pushSample(float v) {
  if (sampleCount < WINDOW_N) {
    sampleBuf[sampleCount++] = v;
  } else {
    for (int i = 1; i < WINDOW_N; i++) sampleBuf[i - 1] = sampleBuf[i];
    sampleBuf[WINDOW_N - 1] = v;
  }
}

// read one battery-voltage sample through the divider
bool readBatteryVolts(float& out) {
  if (!adsOk) return false;
  int16_t raw = ads.readADC_SingleEnded(0);      // channel A0
  float vAdc = ads.computeVolts(raw);            // volts at the ADC pin
  out = vAdc * DIVIDER_RATIO * CAL;              // scale back up to the battery
  return true;
}

// read one pack-current sample from the Hall clamp (ADS1115 A2=Vout, A3=Vref).
// Differential A2-A3 is 0 at 0 A, so it self-cancels the sensor's 2.5V bias and
// supply drift. Returns false when no clamp is configured on this node.
bool readCurrentA(float& out) {
  if (!adsOk || CUR_MV_PER_A == 0.0f) return false;
  ads.setGain(GAIN_FOUR);                        // +/-1.024V FS fits the +/-0.625V signal with margin
  int16_t raw = ads.readADC_Differential_2_3();  // Vout - Vref
  float vdiff = ads.computeVolts(raw);           // volts, using the gain just set
  ads.setGain(ADS_GAIN);                         // restore GAIN_ONE for the A0 battery read
  out = vdiff / (CUR_MV_PER_A * 0.001f) - CUR_OFFSET_A;  // A; sign follows CUR_MV_PER_A, minus the rest-tare offset
  return true;
}

uint32_t jitteredWindow() {
  // HEARTBEAT_MS +/- up to JITTER_MS so nodes don't all post on the same tick
  long j = (long)random(-(long)JITTER_MS, (long)JITTER_MS + 1);
  long w = (long)HEARTBEAT_MS + j;
  if (w < 1000) w = 1000;
  return (uint32_t)w;
}

/* ------------------------------- NETWORK ---------------------------------- */
// POST one reading. If measuredAt != 0 it is sent as created_at (backfill);
// otherwise the server stamps created_at = now(). `cur` (A) is included only when
// not NaN (nodes with a current clamp). Returns true on 2xx.
bool postReading(float v, time_t measuredAt, float cur) {
  if (WiFi.status() != WL_CONNECTED) return false;
  if (SB_URL.length() == 0) return false;

  WiFiClientSecure client; client.setInsecure(); client.setTimeout(10000);   // TODO: verify/pin CA (arch 7)
  HTTPClient https; https.setConnectTimeout(8000); https.setTimeout(10000);   // never hang the node on a stalled POST
  if (!https.begin(client, SB_URL + "/rest/v1/readings")) return false;
  https.addHeader("apikey", SB_KEY);
  https.addHeader("Authorization", String("Bearer ") + SB_KEY);
  https.addHeader("Content-Type", "application/json");
  https.addHeader("Prefer", "return=minimal");

  // Build JSON by hand (values are numeric/known) to keep it tiny.
  char body[160];
  int n = snprintf(body, sizeof(body),
                   "{\"stacker_id\":%d,\"voltage\":%.3f", STACKER_ID, v);
  if (!isnan(cur))
    n += snprintf(body + n, sizeof(body) - n, ",\"current\":%.3f", cur);
  if (measuredAt != 0) {
    struct tm tmv; gmtime_r(&measuredAt, &tmv);
    char ts[24];
    strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tmv);
    n += snprintf(body + n, sizeof(body) - n, ",\"created_at\":\"%s\"", ts);
  }
  snprintf(body + n, sizeof(body) - n, "}");
  int code = https.POST((uint8_t*)body, strlen(body));
  https.end();
  bool ok = (code >= 200 && code < 300);
  Serial.printf("POST %.3f V -> %d %s\n", v, code, ok ? "ok" : "FAIL");
  return ok;
}

void offlinePush(float v, time_t t) {
  offline[offHead] = { v, t };
  offHead = (offHead + 1) % OFFLINE_CAP;
  if (offLen < OFFLINE_CAP) offLen++;
  else offTail = (offTail + 1) % OFFLINE_CAP;   // overwrite oldest
  Serial.printf("buffered (offline len=%d)\n", offLen);
}

// drain a few buffered rows per call so a long outage backfills gradually
void offlineDrain() {
  int budget = 5;
  while (offLen > 0 && budget-- > 0) {
    Pending p = offline[offTail];
    if (!postReading(p.v, p.t, NAN)) break;      // still offline — stop, keep order (buffered rows carry no current)
    offTail = (offTail + 1) % OFFLINE_CAP;
    offLen--;
  }
}

// send now (live). On failure, buffer with the current timestamp.
void sendReading(float v) {
  time_t now = time(nullptr);
  bool timeOk = (now > 1700000000);              // NTP has synced
  float cur = (curN > 0) ? (float)(curSum / curN) : NAN;  // interval-mean current (A), or none
  if (postReading(v, 0, cur)) {
    // live row sent; server stamped created_at
  } else if (timeOk) {
    offlinePush(v, now);
  }
  curSum = 0.0; curN = 0;                         // start a fresh integration interval
  lastSentV = v;
  haveSent  = true;
}

/* -------------------------------- CONFIG ---------------------------------- */
void loadConfig() {
  prefs.begin("batmon", true);                   // same namespace as the display
  WIFI_SSID     = prefs.getString("ssid", "");
  WIFI_PASS     = prefs.getString("pass", "");
  // register every stored WiFi network; WiFiMulti connects to the first available
  if (WIFI_SSID.length()) wifiMulti.addAP(WIFI_SSID.c_str(), WIFI_PASS.c_str());
  String s2 = prefs.getString("ssid2", ""), p2 = prefs.getString("pass2", "");
  String s3 = prefs.getString("ssid3", ""), p3 = prefs.getString("pass3", "");
  if (s2.length()) wifiMulti.addAP(s2.c_str(), p2.c_str());
  if (s3.length()) wifiMulti.addAP(s3.c_str(), p3.c_str());
  SB_URL        = prefs.getString("sburl", "");
  SB_KEY        = prefs.getString("sbkey", "");
  STACKER_ID    = prefs.getInt("stid", 0);       // 0 until the server config arrives
  NOMINAL_V     = prefs.getFloat("nomv", 36.0f);
  CHEM          = prefs.getString("chem", "lead");
  DIVIDER_RATIO = prefs.getFloat("ratio", DIVIDER_RATIO_DEFAULT);
  CAL           = prefs.getFloat("cal", 1.0f);
  CUR_MV_PER_A  = prefs.getFloat("curmva", 0.0f);
  CUR_OFFSET_A  = prefs.getFloat("curoff", 0.0f);
  prefs.end();
  Serial.printf("cfg: ssid='%s' id=%d nom=%.1f chem=%s ratio=%.3f cal=%.4f curmva=%.3f curoff=%.2f url_set=%d\n",
                WIFI_SSID.c_str(), STACKER_ID, NOMINAL_V, CHEM.c_str(),
                DIVIDER_RATIO, CAL, CUR_MV_PER_A, CUR_OFFSET_A, SB_URL.length() > 0);
}

// Fetch this node's config from the Supabase `sensor_nodes` row matching its MAC.
// On success, update the live values and cache them in NVS. Returns true if a row
// was found. Leaves everything unchanged (keeps last cached config) on any failure.
bool fetchConfig() {
  if (WiFi.status() != WL_CONNECTED || SB_URL.length() == 0) return false;
  WiFiClientSecure client; client.setInsecure(); client.setTimeout(10000);   // TODO: verify/pin CA (arch 7)
  HTTPClient https; https.setConnectTimeout(8000); https.setTimeout(10000);   // never hang the node on a stalled config fetch
  String url = SB_URL + "/rest/v1/sensor_nodes?mac=eq." + nodeMac +
               "&select=stacker_id,nominal_v,chemistry,divider_ratio,cal,current_mv_per_a,current_offset_a";
  if (!https.begin(client, url)) return false;
  https.addHeader("apikey", SB_KEY);
  https.addHeader("Authorization", String("Bearer ") + SB_KEY);
  int code = https.GET();
  String body = (code == 200) ? https.getString() : "";
  https.end();
  if (code != 200) { Serial.printf("config fetch: HTTP %d\n", code); return false; }

  JsonDocument doc;
  if (deserializeJson(doc, body) || doc.size() < 1) {
    Serial.printf("config: MAC %s has no sensor_nodes row yet — add one to register it\n",
                  nodeMac.c_str());
    return false;
  }
  JsonObject r  = doc[0];
  STACKER_ID    = r["stacker_id"]    | STACKER_ID;
  NOMINAL_V     = r["nominal_v"]     | NOMINAL_V;
  CHEM          = (const char*)(r["chemistry"] | CHEM.c_str());
  DIVIDER_RATIO = r["divider_ratio"] | DIVIDER_RATIO;
  CAL           = r["cal"]           | CAL;
  CUR_MV_PER_A  = r["current_mv_per_a"] | CUR_MV_PER_A;   // null (no clamp) keeps the current value (default 0)
  CUR_OFFSET_A  = r["current_offset_a"] | CUR_OFFSET_A;   // null keeps the current tare (default 0)

  // cache so the node keeps working offline with the last known config
  prefs.begin("batmon", false);
  prefs.putInt   ("stid",  STACKER_ID);
  prefs.putFloat ("nomv",  NOMINAL_V);
  prefs.putString("chem",  CHEM);
  prefs.putFloat ("ratio", DIVIDER_RATIO);
  prefs.putFloat ("cal",   CAL);
  prefs.putFloat ("curmva", CUR_MV_PER_A);
  prefs.putFloat ("curoff", CUR_OFFSET_A);
  prefs.end();

  Serial.printf("config: id=%d nom=%.1f chem=%s ratio=%.3f cal=%.4f curmva=%.3f curoff=%.2f (from server)\n",
                STACKER_ID, NOMINAL_V, CHEM.c_str(), DIVIDER_RATIO, CAL, CUR_MV_PER_A, CUR_OFFSET_A);
  return true;
}

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  uint32_t t0 = millis();
  while (wifiMulti.run() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(300); Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED)
    Serial.printf("\nWiFi ok: %s\n", WiFi.SSID().c_str());
  else
    Serial.println("\nWiFi failed");
}

/* --------------------------------- OTA ------------------------------------ */
void setupOTA() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.begin();
  Serial.printf("OTA ready as \"%s\" @ %s\n",
                OTA_HOSTNAME, WiFi.localIP().toString().c_str());
}

// check this node's release channel and self-flash if a newer build exists
void otaCheck() {
  if (WiFi.status() != WL_CONNECTED) return;
  String base = String("https://github.com/") + FW_REPO +
                "/releases/download/" + FW_ASSET + "/";

  WiFiClientSecure vc; vc.setInsecure(); vc.setTimeout(10000);
  HTTPClient http; http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS); http.setConnectTimeout(8000); http.setTimeout(10000);
  if (!http.begin(vc, base + FW_ASSET + "-version.txt")) return;
  int code = http.GET(); long remote = -1;
  if (code == 200) remote = http.getString().toInt();
  http.end();
  Serial.printf("OTA check: local=%d remote=%ld\n", FW_VERSION, remote);
  if (remote <= FW_VERSION) return;                 // already up to date

  WiFiClientSecure uc; uc.setInsecure(); uc.setTimeout(20000);   // abort a stalled download instead of hanging the node
  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  t_httpUpdate_return r = httpUpdate.update(uc, base + FW_ASSET + ".bin");  // reboots on success
  if (r == HTTP_UPDATE_FAILED)
    Serial.printf("OTA fail %d: %s\n",
                  httpUpdate.getLastError(), httpUpdate.getLastErrorString().c_str());
}

// Publish this node's running status (firmware version, WiFi RSSI, boot time) into its
// sensor_nodes row, so the version it is actually running — and its signal strength — are
// visible from the dashboard/DB without a serial cable. isBoot also stamps booted_at.
void reportStatus(bool isBoot) {
  if (WiFi.status() != WL_CONNECTED || SB_URL.length() == 0) return;
  char iso[24]; time_t t = time(nullptr); struct tm tmv; gmtime_r(&t, &tmv);
  strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%SZ", &tmv);
  char body[160];
  if (isBoot)
    snprintf(body, sizeof(body),
      "{\"fw_version\":%d,\"rssi\":%d,\"status_at\":\"%s\",\"booted_at\":\"%s\"}",
      FW_VERSION, (int)WiFi.RSSI(), iso, iso);
  else
    snprintf(body, sizeof(body),
      "{\"fw_version\":%d,\"rssi\":%d,\"status_at\":\"%s\"}",
      FW_VERSION, (int)WiFi.RSSI(), iso);
  WiFiClientSecure client; client.setInsecure(); client.setTimeout(10000);
  HTTPClient https; https.setConnectTimeout(8000); https.setTimeout(10000);
  if (!https.begin(client, SB_URL + "/rest/v1/sensor_nodes?mac=eq." + nodeMac)) return;
  https.addHeader("apikey", SB_KEY);
  https.addHeader("Authorization", String("Bearer ") + SB_KEY);
  https.addHeader("Content-Type", "application/json");
  https.addHeader("Prefer", "return=minimal");
  int code = https.sendRequest("PATCH", (uint8_t*)body, strlen(body));
  https.end();
  Serial.printf("status -> %d (fw=%d rssi=%d)\n", code, FW_VERSION, (int)WiFi.RSSI());
}

/* ------------------------------ SETUP/LOOP -------------------------------- */
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\nbattery sensor node");

  loadConfig();

  Wire.begin(I2C_SDA, I2C_SCL);
  ads.setGain(ADS_GAIN);
  adsOk = ads.begin(ADS_ADDR);
  Serial.printf("ADS1115 @0x%02X: %s\n", ADS_ADDR, adsOk ? "ok" : "NOT FOUND");

  connectWiFi();
  nodeMac = WiFi.macAddress();
  Serial.printf("node MAC: %s\n", nodeMac.c_str());
  configTzTime(TZ_INFO, "pool.ntp.org", "time.nist.gov");
  fetchConfig();                                 // pull identity + cal from sensor_nodes
  setupOTA();
  otaCheck();                                    // self-update check on boot (reboots if it updated)
  reportStatus(true);                            // publish running version + signal + boot time

  randomSeed(esp_random());
  windowStartMs  = millis();
  curHeartbeatMs = jitteredWindow();
  lastSampleMs   = millis() - SAMPLE_MS;         // sample immediately
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) connectWiFi();
  ArduinoOTA.handle();                            // LAN push-OTA from the IDE

  uint32_t now = millis();

  // periodic self-update check (pull-OTA from the GitHub release)
  static uint32_t lastOta = 0;
  if (now - lastOta >= FW_CHECK_MS) { lastOta = now; otaCheck(); }

  // periodically re-read config so online cal / identity changes take effect
  static uint32_t lastCfg = 0;
  if (now - lastCfg >= FETCH_CFG_MS) { lastCfg = now; fetchConfig(); reportStatus(false); }

  // 1) local sampling at 1 Hz
  if (now - lastSampleMs >= SAMPLE_MS) {
    lastSampleMs = now;
    float v;
    if (readBatteryVolts(v)) pushSample(v);
    float c;
    if (readCurrentA(c)) { curSum += c; curN++; }   // accumulate for the interval mean
  }

  // 2) decide whether to report (STACKER_ID 0 = unregistered -> stay silent)
  float med = windowMedian();
  if (!isnan(med) && sampleCount >= 3 && STACKER_ID > 0) {
    bool send = false;

    // report-by-exception: crossed the voltage deadband since last send
    if (!haveSent) {
      send = true;                               // first reading after boot
    } else if (fabs(med - lastSentV) >= deadbandV()) {
      send = true;
    }

    // report-by-exception: charge threshold crossing (with hysteresis)
    float th = chargeThreshold();
    bool nowCharging = charging;
    if (med >= th + THRESH_HYST) nowCharging = true;
    else if (med <= th - THRESH_HYST) nowCharging = false;
    if (nowCharging != charging) { charging = nowCharging; send = true; }

    // heartbeat: at least once per (jittered) window
    if (now - windowStartMs >= curHeartbeatMs) send = true;

    if (send) {
      sendReading(med);
      windowStartMs  = now;
      curHeartbeatMs = jitteredWindow();
    }
  }

  // 3) backfill buffered rows when back online
  if (WiFi.status() == WL_CONNECTED && offLen > 0) offlineDrain();

  delay(20);
}
