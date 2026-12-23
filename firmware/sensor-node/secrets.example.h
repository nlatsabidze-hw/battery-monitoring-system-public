#pragma once
/* Template for secrets.h.
   Copy this file to secrets.h (same folder) and fill in real values.
   secrets.h is gitignored and is never committed.

   The node tries the WiFi networks in order at boot (first available wins).
   Leave an unused slot's SSID "" to skip it.
   SB_KEY is the Supabase publishable/anon key (same one the dashboard uses). */

const char* WIFI_SSID_1 = "your-wifi-ssid";
const char* WIFI_PASS_1 = "your-wifi-password";
const char* WIFI_SSID_2 = "";   // optional 2nd network
const char* WIFI_PASS_2 = "";
const char* WIFI_SSID_3 = "";   // optional 3rd network
const char* WIFI_PASS_3 = "";

const char* SB_URL = "https://YOUR-PROJECT.supabase.co";
const char* SB_KEY = "sb_publishable_xxxxxxxxxxxxxxxxxxxx";
