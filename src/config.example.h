#pragma once
// Copy this file to config.h (same folder) and fill in your local values.
// config.h is listed in .gitignore and must never be committed.
//
// Wi-Fi: the ESP32 supports 2.4 GHz only. Use a 2.4 GHz SSID, not a 5 GHz one.

#define WIFI_SSID "your-2.4ghz-ssid"
#define WIFI_PASS "your-wifi-password"

// Philips TV with JointSpace v6 on the same LAN (HTTPS on port 1926,
// self-signed certificate; the lamp only performs read-only GET requests).
#define TV_HOST "192.168.1.100"
#define TV_PORT 1926

// Per-channel black level reported by the TV on a black screen.
// For Philips 70PUS8108/60 the black screen is (11,11,11); set 0 to disable.
#define TV_BLACK_FLOOR 11
