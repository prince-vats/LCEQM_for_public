// Copy this file to config.h (in the same folder) and enter your own settings.
// config.h is listed in .gitignore, so your settings are not committed.
#pragma once

#define STATION_ID         "STATION01"                     // name of this station (letters, digits, - or _)
#define WIFI_SSID          "your-wifi-name"
#define WIFI_PASSWORD      "your-wifi-password"
#define SERVER_URL         "https://your-server.example.org/"   // ends with /; the firmware adds upload or sync
#define STATION_KEY        ""                              // same value as STATION_KEY on the server ("" = not sent)

#define NTP_SERVER         "pool.ntp.org"
#define UTC_OFFSET_SECONDS 0                               // timestamps in local time, e.g. 19800 for UTC+05:30
#define MEASUREMENT_INTERVAL_MS 3000                       // one record every 3 s
#define SD_CS_PIN          5                               // chip-select pin of the SD card module
