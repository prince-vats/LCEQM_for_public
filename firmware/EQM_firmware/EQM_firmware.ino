// =====================================================================
//  EQM firmware framework (ESP32, Arduino framework + FreeRTOS)
//
//  Core data-acquisition and transmission framework of a low-cost
//  environmental quality monitor:
//    - a measurement task (core 1) reads the sensors at a fixed interval,
//      timestamps each record with a real-time clock (RTC) that is
//      synchronized from an NTP server, stores every record in a daily file
//      on the SD card, and sends it to the server over HTTPS (POST /upload);
//    - records that cannot be sent are added to a queue file on the SD card;
//    - a retransmission task (core 0) sends the queued records (POST /sync)
//      whenever the network is available, without interrupting measurements.
//      Its progress is kept as a byte-offset pointer, so records already
//      sent are not sent again after a restart. The queue is compacted
//      periodically and cleared if it grows beyond a size limit (the records
//      then remain only in the daily files);
//    - a 120 s watchdog, an hourly restart with safe closure of the SD card,
//      and rotation of the local log file keep the device running unattended.
//
//  Sensor-specific code is NOT included: the functions in the section
//  "SENSOR PLACEHOLDERS" return "no value" (NAN) and must be filled in for the
//  sensors you use. Settings (Wi-Fi, server address, station name, key) are in
//  config.h: copy config.example.h to config.h and edit it.
//
//  Record sent to the server and stored on the SD card (one line, comma-separated):
//    STATION_ID,YYYY-MM-DD HH:MM:SS,<value of each field in FIELD_NAMES>
//  A value that could not be read is written as NaN.
//
//  Required libraries (Arduino Library Manager): RTClib (Adafruit), NTPClient.
//  Board: ESP32 (Arduino-ESP32 core 3.x or newer).
// =====================================================================

#if __has_include("config.h")
#include "config.h"
#else
#include "config.example.h"
#warning "config.h not found: using config.example.h. Copy it to config.h and enter your settings."
#endif

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <WiFiUdp.h>
#include <NTPClient.h>
#include <Wire.h>
#include <RTClib.h>
#include "FS.h"
#include "SD.h"
#include "SPI.h"
#include "math.h"
#include <esp_task_wdt.h>
#include <esp_system.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

// ─────────────────────────────────────────────────────────────────────
//  FIELDS (one per value in a record; keep the same list on the server)
// ─────────────────────────────────────────────────────────────────────
const char* FIELD_NAMES[] = {
  "pm1", "pm2_5", "pm10", "co2", "co", "voc",
  "temperature", "humidity", "wind_speed", "noise"
};
const int N_FIELDS = sizeof(FIELD_NAMES) / sizeof(FIELD_NAMES[0]);

// ─────────────────────────────────────────────────────────────────────
//  FILES AND LIMITS
// ─────────────────────────────────────────────────────────────────────
const char* queue_file    = "/FailedData.csv";  // records that could not be sent
const char* sync_ptr_file = "/SyncPtr.txt";     // byte offset of the next record to resend
const char* temp_file     = "/temp.tmp";        // scratch file while the queue is compacted
const char* log_file      = "/system.log";      // local event log (errors, warnings, start-ups)

const uint32_t QUEUE_HARD_CAP  = 100UL * 1024 * 1024; // queue cleared above 100 MB still to send
const uint32_t TRIM_THRESHOLD  = 1UL * 1024 * 1024;   // compact once 1 MB has been resent
const uint32_t LOG_MAX_SIZE    = 512UL * 1024;        // local log rotated at 512 KB
const uint8_t  MAX_SYNC_ATTEMPTS = 3;                 // failures in a row before a pause
const uint32_t SYNC_BACKOFF_MS   = 30000;             // pause after MAX_SYNC_ATTEMPTS failures
const unsigned long RESET_INTERVAL = 60UL * 60UL * 1000UL; // hourly restart
#define WDT_TIMEOUT_S 120                             // watchdog: 120 s per task

// ─────────────────────────────────────────────────────────────────────
//  SHARED STATE
// ─────────────────────────────────────────────────────────────────────
SemaphoreHandle_t sdMutex = NULL;          // one task at a time on the SD card
TaskHandle_t measureTaskHandle = NULL;
TaskHandle_t syncTaskHandle    = NULL;
volatile bool reqd_sync          = true;   // the queue has records to resend
volatile bool systemReady        = false;  // tasks wait until setup() has finished
volatile bool systemShuttingDown = false;  // hourly restart: tasks stop cleanly

RTC_DS3231 rtc;
WiFiUDP ntpUDP;
NTPClient timeClient(ntpUDP, NTP_SERVER, UTC_OFFSET_SECONDS, 60000);

String currentDate     = "";
String currentFilename = "";

void measurementTask(void* parameter);
void syncTask(void* parameter);
void measureOnce();
void sendRecord(const String& data);
int  resendRecord(const String& line);
void createDailyFile(const String& filename);
bool ensureFileExists(const char* path);
long readSyncPointerNoMutex();         // "NoMutex": the caller holds sdMutex
void writeSyncPointerNoMutex(long offset);
void compactQueue(long ptrOffset);
void logEvent(const char* level, const char* message);
void controlledReset();
void connectWiFi();
void addAuthHeaders(HTTPClient& http);

// =====================================================================
//  SENSOR PLACEHOLDERS
//  Fill these in for your sensors. Each value goes into the field of the same
//  name in FIELD_NAMES. Return NAN when there is no valid reading.
// =====================================================================
void setupSensors() {
  // Start your sensors here (serial ports, I2C, analog pins...).
}

void readParticulateMatter(float& pm1, float& pm2_5, float& pm10) {
  pm1 = pm2_5 = pm10 = NAN;   // replace with your particulate matter sensor
}

float readCO2()      { return NAN; }   // replace with your CO2 sensor
float readCO()       { return NAN; }   // replace with your CO sensor
float readVOC()      { return NAN; }   // replace with your VOC sensor

void readTemperatureHumidity(float& temperature, float& humidity) {
  temperature = humidity = NAN;       // replace with your temperature / humidity sensor
}

float readWindSpeed() { return NAN; }  // replace with your wind sensor
float readNoise()     { return NAN; }  // replace with your noise sensor

// Fills values[] in the order of FIELD_NAMES.
void readSensors(float* values) {
  readParticulateMatter(values[0], values[1], values[2]);
  values[3] = readCO2();
  values[4] = readCO();
  values[5] = readVOC();
  readTemperatureHumidity(values[6], values[7]);
  values[8] = readWindSpeed();
  values[9] = readNoise();
}

// =====================================================================
//  SETUP
// =====================================================================
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println();
  Serial.println("EQM firmware framework starting");

  connectWiFi();

  // Watchdog: every task must report within WDT_TIMEOUT_S, otherwise the device restarts.
  esp_task_wdt_delete(NULL);
  esp_task_wdt_deinit();
  esp_task_wdt_config_t wdt_config = {
    .timeout_ms     = WDT_TIMEOUT_S * 1000,
    .idle_core_mask = (1 << portNUM_PROCESSORS) - 1,
    .trigger_panic  = true
  };
  esp_task_wdt_init(&wdt_config);
  esp_task_wdt_add(NULL);

  // SD card
  bool sd_ok = false;
  for (int attempt = 0; attempt < 3 && !sd_ok; attempt++) {
    sd_ok = SD.begin(SD_CS_PIN);
    if (!sd_ok) { SD.end(); delay(300); }
  }
  if (!sd_ok) {
    Serial.println("SD card not found - restarting");
    delay(1000);
    ESP.restart();
  }
  esp_task_wdt_reset();

  setupSensors();

  if (!rtc.begin()) {
    Serial.println("RTC not found - restarting");
    delay(1000);
    ESP.restart();
  }

  // Set the RTC from NTP when the network is available
  if (WiFi.status() == WL_CONNECTED) {
    timeClient.begin();
    if (timeClient.update()) {
      rtc.adjust(DateTime(timeClient.getEpochTime()));
      Serial.println("RTC set from NTP");
    } else {
      Serial.println("NTP update failed - RTC not set this time");
    }
  }
  esp_task_wdt_reset();

  sdMutex = xSemaphoreCreateMutex();
  if (sdMutex == NULL) {
    Serial.println("Could not create SD mutex - restarting");
    ESP.restart();
  }

  char bootMsg[96];
  snprintf(bootMsg, sizeof(bootMsg), "Start-up: station %s, reset reason %d", STATION_ID, (int)esp_reset_reason());
  logEvent("BOOT", bootMsg);

  // A compaction interrupted by a power cut leaves temp.tmp, which holds the compacted queue: restore it.
  if (SD.exists(temp_file)) {
    if (SD.exists(queue_file)) SD.remove(queue_file);
    if (SD.rename(temp_file, queue_file)) {
      File pf = SD.open(sync_ptr_file, FILE_WRITE);
      if (pf) { pf.print("0"); pf.close(); }
      logEvent("INFO", "Interrupted queue compaction restored");
    } else {
      SD.remove(temp_file);
      logEvent("ERROR", "Could not restore interrupted queue compaction");
    }
  }

  // Anything left in the queue?
  reqd_sync = false;
  if (SD.exists(queue_file)) {
    File f = SD.open(queue_file, FILE_READ);
    if (f) {
      long ptr = readSyncPointerNoMutex();
      reqd_sync = f.size() > (uint32_t)(ptr < 0 ? 0 : ptr);
      f.close();
    }
  }
  esp_task_wdt_reset();

  // Measurement on core 1 (higher priority), retransmission on core 0
  BaseType_t m = xTaskCreatePinnedToCore(measurementTask, "MeasureTask", 12288, NULL, 2, &measureTaskHandle, 1);
  BaseType_t s = xTaskCreatePinnedToCore(syncTask,        "SyncTask",    10240, NULL, 1, &syncTaskHandle,    0);
  if (m != pdPASS || s != pdPASS) {
    Serial.println("Could not create tasks - restarting");
    ESP.restart();
  }

  esp_task_wdt_delete(NULL);
  systemReady = true;
  vTaskDelete(NULL);           // the two tasks take over; loop() is never used
}

void loop() {
  vTaskDelay(portMAX_DELAY);
}

// =====================================================================
//  MEASUREMENT TASK (core 1)
// =====================================================================
void measurementTask(void* parameter) {
  esp_task_wdt_add(NULL);
  while (!systemReady) { vTaskDelay(pdMS_TO_TICKS(100)); esp_task_wdt_reset(); }

  while (true) {
    if (systemShuttingDown) { esp_task_wdt_delete(NULL); vTaskDelete(NULL); }
    esp_task_wdt_reset();

    // Hourly restart, with the SD card released first
    if (millis() >= RESET_INTERVAL) {
      logEvent("INFO", "Hourly restart");
      systemShuttingDown = true;              // the sync task stops at its next step
      vTaskDelay(pdMS_TO_TICKS(500));
      if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
        SD.end();
      }
      delay(100);
      ESP.restart();
    }

    unsigned long started = millis();
    measureOnce();

    // Wait for the rest of the measurement interval (the sync task runs meanwhile)
    while (millis() - started < MEASUREMENT_INTERVAL_MS) {
      vTaskDelay(pdMS_TO_TICKS(50));
      esp_task_wdt_reset();
    }
  }
}

// One record: read the sensors, store it on the SD card, send it.
void measureOnce() {
  DateTime now = rtc.now();

  char dateBuf[11];
  snprintf(dateBuf, sizeof(dateBuf), "%04d-%02d-%02d", now.year(), now.month(), now.day());
  String newDate = String(dateBuf);
  if (newDate != currentDate) {
    currentDate = newDate;
    currentFilename = "/data_" + String(STATION_ID) + "_" + currentDate + ".csv";
    if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
      createDailyFile(currentFilename);
      xSemaphoreGive(sdMutex);
    }
  }

  float values[N_FIELDS];
  readSensors(values);

  char ts[20];
  snprintf(ts, sizeof(ts), "%04d-%02d-%02d %02d:%02d:%02d",
           now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second());
  String data = String(STATION_ID) + "," + ts;
  for (int i = 0; i < N_FIELDS; i++) {
    data += ",";
    data += isfinite(values[i]) ? String(values[i], 2) : String("NaN");
  }
  Serial.println(data);

  // Every record goes to the daily file first
  if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
    File dataFile = SD.open(currentFilename, FILE_APPEND);
    if (!dataFile) {
      xSemaphoreGive(sdMutex);
      controlledReset();
      return;
    }
    bool ok = dataFile.println(data);
    dataFile.flush();
    bool failed = !ok || dataFile.getWriteError();
    dataFile.close();
    xSemaphoreGive(sdMutex);
    if (failed) { controlledReset(); return; }
  } else {
    logEvent("WARN", "SD busy: record not written to the daily file this time");
  }

  sendRecord(data);
}

// Send one record now; if that fails, add it to the queue for the sync task.
void sendRecord(const String& data) {
  int code = -1;
  if (WiFi.status() == WL_CONNECTED) {
    WiFiClientSecure client;
    client.setInsecure();        // encrypted; add your server's certificate (setCACert) to also verify it
    HTTPClient http;
    http.begin(client, String(SERVER_URL) + "upload");
    http.addHeader("Content-Type", "text/plain");
    addAuthHeaders(http);
    code = http.POST(data);
    http.end();
  }
  if (code == 200) {
    Serial.println("Sent");
    return;
  }
  Serial.printf("Not sent (HTTP %d) - queued\n", code);
  reqd_sync = true;
  if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
    if (ensureFileExists(queue_file)) {
      File q = SD.open(queue_file, FILE_APPEND);
      if (q) { q.println(data); q.flush(); q.close(); }
    }
    xSemaphoreGive(sdMutex);
  } else {
    logEvent("WARN", "SD busy: record not queued (it is still in the daily file)");
  }
}

// =====================================================================
//  RETRANSMISSION TASK (core 0)
//  Sends the queued records one by one from the byte-offset pointer onwards.
// =====================================================================
void syncTask(void* parameter) {
  esp_task_wdt_add(NULL);
  while (!systemReady) { vTaskDelay(pdMS_TO_TICKS(100)); esp_task_wdt_reset(); }

  uint8_t failures = 0;

  while (true) {
    if (systemShuttingDown) { esp_task_wdt_delete(NULL); vTaskDelete(NULL); }
    esp_task_wdt_reset();

    if (!reqd_sync) { vTaskDelay(pdMS_TO_TICKS(5000)); continue; }
    if (WiFi.status() != WL_CONNECTED) {
      failures = 0;
      vTaskDelay(pdMS_TO_TICKS(10000));
      continue;
    }

    // Pointer and queue size
    long ptrOffset = 0;
    uint32_t fileSize = 0;
    bool exists = false;
    if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
      exists = SD.exists(queue_file);
      if (exists) {
        ptrOffset = readSyncPointerNoMutex();
        File f = SD.open(queue_file, FILE_READ);
        if (f) { fileSize = f.size(); f.close(); }
      }
      xSemaphoreGive(sdMutex);
    } else {
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }

    if (ptrOffset < 0) ptrOffset = 0;
    uint32_t remaining = (exists && (uint32_t)ptrOffset < fileSize) ? fileSize - (uint32_t)ptrOffset : 0;

    // Nothing left, or more than the size limit left: clear the queue
    if (!exists || remaining == 0 || remaining > QUEUE_HARD_CAP) {
      if (remaining > QUEUE_HARD_CAP) logEvent("WARN", "Queue above size limit: cleared (records remain in the daily files)");
      if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
        SD.remove(queue_file);
        SD.remove(sync_ptr_file);
        xSemaphoreGive(sdMutex);
      }
      reqd_sync = false;
      failures = 0;
      continue;
    }

    // Compact the queue once enough of it has been resent
    if ((uint32_t)ptrOffset >= TRIM_THRESHOLD) {
      compactQueue(ptrOffset);
      continue;
    }

    // Read one record at the pointer
    String line = "";
    long newOffset = ptrOffset;
    bool readOK = false;
    if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
      File f = SD.open(queue_file, FILE_READ);
      if (f) {
        if (f.seek((uint32_t)ptrOffset)) {
          line = f.readStringUntil('\n');
          newOffset = (long)f.position();
          readOK = newOffset > ptrOffset;
        }
        f.close();
      }
      xSemaphoreGive(sdMutex);
    }
    if (!readOK) { vTaskDelay(pdMS_TO_TICKS(2000)); continue; }

    line.trim();
    int code = line.length() > 0 ? resendRecord(line) : 200;   // an empty line is simply skipped
    esp_task_wdt_reset();

    if (code == 200 || code == 400 || code == 422) {
      // sent, or refused by the server as malformed (sending it again would not help): move on
      if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
        writeSyncPointerNoMutex(newOffset);
        xSemaphoreGive(sdMutex);
      }
      failures = 0;
    } else if (++failures >= MAX_SYNC_ATTEMPTS) {
      failures = 0;
      for (uint32_t i = 0; i < SYNC_BACKOFF_MS / 1000 && !systemShuttingDown; i++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_task_wdt_reset();
      }
      continue;
    }
    vTaskDelay(pdMS_TO_TICKS(200));
  }
}

int resendRecord(const String& line) {
  if (WiFi.status() != WL_CONNECTED) return -1;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.begin(client, String(SERVER_URL) + "sync");
  http.addHeader("Content-Type", "text/plain");
  addAuthHeaders(http);
  int code = http.POST(line);
  http.end();
  return code;
}

// Copies the part of the queue still to send to temp.tmp in small chunks (the SD card is
// released between chunks, so measuring is not held up), then replaces the queue with it.
void compactQueue(long ptrOffset) {
  const size_t CHUNK = 2048;
  static uint8_t buf[CHUNK];
  bool ok = true;

  if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(5000)) != pdTRUE) return;
  if (SD.exists(temp_file)) SD.remove(temp_file);
  xSemaphoreGive(sdMutex);

  uint32_t readPos = (uint32_t)ptrOffset;
  while (true) {
    esp_task_wdt_reset();
    if (systemShuttingDown) { ok = false; break; }
    if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(5000)) != pdTRUE) { ok = false; break; }
    File src = SD.open(queue_file, FILE_READ);
    if (!src) { xSemaphoreGive(sdMutex); ok = false; break; }
    size_t n = src.seek(readPos) ? src.read(buf, CHUNK) : 0;
    src.close();
    if (n == 0) { xSemaphoreGive(sdMutex); break; }
    File dst = SD.open(temp_file, FILE_APPEND);
    if (!dst) { xSemaphoreGive(sdMutex); ok = false; break; }
    dst.write(buf, n);
    dst.close();
    readPos += n;
    xSemaphoreGive(sdMutex);
    vTaskDelay(pdMS_TO_TICKS(5));
  }

  if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(5000)) != pdTRUE) return;   // temp.tmp is restored at the next start
  if (ok) {
    SD.remove(queue_file);
    if (SD.rename(temp_file, queue_file)) writeSyncPointerNoMutex(0);
  } else {
    SD.remove(temp_file);
  }
  xSemaphoreGive(sdMutex);
  logEvent("INFO", ok ? "Queue compacted" : "Queue compaction stopped; will try again");
}

// =====================================================================
//  SD CARD HELPERS (the caller holds sdMutex)
// =====================================================================
void createDailyFile(const String& filename) {
  if (SD.exists(filename)) return;
  File f = SD.open(filename, FILE_WRITE);
  if (!f) return;
  f.print("station_id,timestamp");
  for (int i = 0; i < N_FIELDS; i++) { f.print(","); f.print(FIELD_NAMES[i]); }
  f.println();
  f.close();
}

bool ensureFileExists(const char* path) {
  if (SD.exists(path)) return true;
  File f = SD.open(path, FILE_WRITE);
  if (!f) return false;
  f.close();
  return true;
}

long readSyncPointerNoMutex() {
  if (!SD.exists(sync_ptr_file)) return 0;
  File pf = SD.open(sync_ptr_file, FILE_READ);
  if (!pf) return 0;
  String val = pf.readString();
  pf.close();
  val.trim();
  if (val.length() == 0) return 0;
  for (int i = 0; i < (int)val.length(); i++) {
    if (!isDigit(val[i])) return 0;          // damaged pointer: start from the beginning
  }
  return val.toInt();
}

void writeSyncPointerNoMutex(long offset) {
  File pf = SD.open(sync_ptr_file, FILE_WRITE);  // FILE_WRITE replaces the old value
  if (pf) { pf.print(offset); pf.flush(); pf.close(); }
}

// Local event log on the SD card (never called while holding sdMutex). Rotated at LOG_MAX_SIZE.
void logEvent(const char* level, const char* message) {
  DateTime now = rtc.now();
  char entry[200];
  snprintf(entry, sizeof(entry), "%04d-%02d-%02d %02d:%02d:%02d [%s] %s",
           now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second(), level, message);
  Serial.println(entry);
  if (sdMutex == NULL) return;
  if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    File check = SD.open(log_file, FILE_READ);
    if (check) {
      bool full = check.size() >= LOG_MAX_SIZE;
      check.close();
      if (full) SD.remove(log_file);
    }
    File logF = SD.open(log_file, FILE_APPEND);
    if (logF) { logF.println(entry); logF.close(); }
    xSemaphoreGive(sdMutex);
  }
}

// An SD card that cannot be written: release it and restart.
void controlledReset() {
  logEvent("ERROR", "SD card write failed - restarting");
  SD.end();
  SPI.end();
  delay(100);
  ESP.restart();
}

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  for (int i = 0; i < 20 && WiFi.status() != WL_CONNECTED; i++) delay(1000);
  Serial.println(WiFi.status() == WL_CONNECTED ? "Wi-Fi connected" : "No Wi-Fi yet (records are queued until it connects)");
}

void addAuthHeaders(HTTPClient& http) {
  if (strlen(STATION_KEY) > 0) http.addHeader("X-Station-Key", STATION_KEY);
}
