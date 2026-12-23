/* ============================================================================
   BATTERY MONITORING SYSTEM  —  sensor-node provisioning
   Superior Laundry Equipment / warehouse stackers

   Writes WiFi + Supabase credentials into the ESP32's NVS (Preferences,
   namespace "batmon") ONE TIME, so battery_node.ino can carry no secrets.
   This SAME sketch is flashed, unchanged, on every node — identity and
   calibration come from the Supabase `sensor_nodes` table, not from here.

   HOW TO USE:
     1) Fill in WiFi + Supabase below (same for every node).
     2) Upload this sketch, open Serial Monitor @115200.
     3) It writes the values and prints them back. Done.
     4) Upload battery_node.ino — it prints its MAC; add a sensor_nodes row
        for that MAC (stacker_id, nominal_v, cal) to register the node.

   Re-run only when WiFi or the Supabase project changes.

   SECURITY: SB_KEY is the Supabase anon key (same one the desk display uses).
   It can insert readings. See docs/architecture.md 4.2 for the production plan
   (device-authenticated ingestion endpoint, no DB key on the node).
   ============================================================================ */

#include <Preferences.h>

/* -------- CONFIG -------- */
// Credentials live in secrets.h, which is gitignored and never committed.
// First time: copy secrets.example.h → secrets.h (same folder) and fill in
// WiFi (SSID/pass, up to 3) + Supabase URL/key. Same values for every node.
#include "secrets.h"

// Identity (stacker_id, nominal, chemistry, divider_ratio) and calibration (cal)
// are NOT set here — the node reads them from the Supabase `sensor_nodes` table
// by its MAC address. So this same sketch is flashed, unchanged, on every node.
/* --------------------------------------------------------- */

Preferences prefs;

void setup() {
  Serial.begin(115200);
  delay(500);

  prefs.begin("batmon", false);          // read-write
  prefs.putString("ssid",  WIFI_SSID_1);
  prefs.putString("pass",  WIFI_PASS_1);
  prefs.putString("ssid2", WIFI_SSID_2);
  prefs.putString("pass2", WIFI_PASS_2);
  prefs.putString("ssid3", WIFI_SSID_3);
  prefs.putString("pass3", WIFI_PASS_3);
  prefs.putString("sburl", SB_URL);
  prefs.putString("sbkey", SB_KEY);
  prefs.end();

  Serial.println("\n=== provisioned (namespace batmon) ===");
  Serial.printf("wifi 1 : %s\n", WIFI_SSID_1);
  Serial.printf("wifi 2 : %s\n", WIFI_SSID_2);
  Serial.printf("wifi 3 : %s\n", WIFI_SSID_3);
  Serial.printf("sburl  : %s\n", SB_URL);
  Serial.printf("sbkey  : %s...\n", String(SB_KEY).substring(0, 8).c_str());
  Serial.println("Now upload battery_node.ino. It prints its MAC on boot — add a");
  Serial.println("sensor_nodes row for that MAC (stacker_id, nominal_v, cal) to register it.");

  // CALIBRATION is now ONLINE — no re-flash:
  //   1) note the voltage the node reports and the real multimeter voltage.
  //   2) cal = multimeter_V / reported_V.
  //   3) update the node's sensor_nodes row: set cal = <value>.
  //   The node applies it within a few minutes.
}

void loop() {}
