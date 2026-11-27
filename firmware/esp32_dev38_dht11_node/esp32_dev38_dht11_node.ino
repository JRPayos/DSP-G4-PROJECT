/*
 * Project DSP-DFT — Node Firmware (38-Pin ESP32 Dev Module / ESP32-WROOM-32 + DHT11)
 *
 * Setup Instructions (Arduino IDE):
 *   1. Select Board: "ESP32 Dev Module" (38-pin ESP32-WROOM-32, CP2102/CH340 USB-UART;
 *      no "USB CDC On Boot" setting needed; use 115200 baud in Serial Monitor).
 *   2. Install libraries via Library Manager:
 *        - "DHT sensor library" by Adafruit
 *        - "Adafruit Unified Sensor" by Adafruit
 *      (WiFi, WiFiClientSecure, HTTPClient, LittleFS, and time.h are built into
 *       the ESP32 Arduino Core 2.x / 3.x.)
 *   3. Copy "secrets.example.h" -> "secrets.h" in this same folder and set your
 *      2.4 GHz Wi-Fi SSID/password, Firebase RTDB URL, and ROOM_ID ("room_1".."room_3").
 *
 * 38-Pin ESP32 Wiring Note:
 *   - DO NOT use GPIO 6–11 (wired to internal SPI flash; using them causes boot loops/crashes).
 *   - Avoid strapping pins (GPIO 0, 2, 5, 12, 15) and input-only pins (GPIO 34–39).
 *   - Pins below (GPIO 4, 18, 19, 21) are all safe, non-flash, non-strapping GPIOs on the
 *     right header of the 38-pin ESP32 Dev Module.
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <time.h>
#include <DHT.h>
#include "secrets.h"

// --- PIN DEFINITIONS (38-pin ESP32 Dev Module — safe non-flash, non-strapping GPIOs) ---
#define DHTPIN     4   // DHT11 DATA (3.3V powered; add 10k pull-up if bare 4-pin sensor)
#define DHTTYPE    DHT11
#define LED_GREEN  18  // Solid ON when Wi-Fi connected & no queued backlog
#define LED_YELLOW 19  // Blinks on sensor sampling, LittleFS queueing, and cloud upload
#define LED_RED    21  // ON on Wi-Fi disconnect, NTP/sensor error, or pending offline queue

// --- SAMPLING & NTP CONFIG ---
// Set to 15 for 1-week production run (672 samples); use 1 for quick bench testing.
const int SAMPLE_INTERVAL_MIN = 15;

// Trigger an immediate reading + upload on boot for quick deployment verification.
// Set to false if you only want strict :00/:15/:30/:45 timestamps in RTDB.
const bool UPLOAD_ON_BOOT = true;

// NTP settings (UTC+8, Asia/Manila)
const char* NTP_SERVER_1 = "pool.ntp.org";
const char* NTP_SERVER_2 = "time.nist.gov";
const char* NTP_SERVER_3 = "time.google.com";
const long  GMT_OFFSET   = 8 * 3600;
const int   DST_OFFSET   = 0;

// Minimum sane Unix epoch (~Nov 2023) to verify NTP synchronization
const time_t MIN_VALID_EPOCH = 1700000000LL;

// Non-blocking Wi-Fi reconnect cadence (ms)
const unsigned long WIFI_RETRY_INTERVAL_MS = 30000UL;

// --- LITTLEFS OFFLINE FAILSAFE QUEUE ---
const char* QUEUE_PATH           = "/queue.jsonl";
const char* QUEUE_TMP_PATH       = "/queue.tmp";
const int   MAX_BUFFERED_RECORDS = 1000; // >10 days at 15-min intervals
const int   MAX_FLUSH_PER_PASS   = 20;   // Cap per pass so scheduled slots stay on time

DHT dht(DHTPIN, DHTTYPE);
time_t lastSampledSlot = 0;
unsigned long lastWiFiAttemptMs = 0;
bool littleFsReady = false;

// --- LED HELPERS ---
void setStatusOK() {
  digitalWrite(LED_GREEN, HIGH);
  digitalWrite(LED_RED, LOW);
}

void setStatusError() {
  digitalWrite(LED_GREEN, LOW);
  digitalWrite(LED_RED, HIGH);
}

void blinkYellow(int times, int durationMs) {
  for (int i = 0; i < times; i++) {
    digitalWrite(LED_YELLOW, HIGH);
    delay(durationMs);
    digitalWrite(LED_YELLOW, LOW);
    if (i < times - 1) {
      delay(durationMs);
    }
  }
}

// --- SENSOR MEDIAN EDGE DENOISING ---
float getMedian(float vals[], int count) {
  if (count == 1) return vals[0];
  if (count == 2) return (vals[0] + vals[1]) / 2.0f;
  if (vals[0] > vals[1]) { float t = vals[0]; vals[0] = vals[1]; vals[1] = t; }
  if (vals[1] > vals[2]) { float t = vals[1]; vals[1] = vals[2]; vals[2] = t; }
  if (vals[0] > vals[1]) { float t = vals[0]; vals[0] = vals[1]; vals[1] = t; }
  return vals[1];
}

bool readDHTMedian(float &outTemp, float &outHum) {
  float temps[3];
  float hums[3];
  int valid = 0;

  for (int i = 0; i < 3; i++) {
    blinkYellow(1, 120); // Single yellow blink per sample collected
    float h = dht.readHumidity();
    float t = dht.readTemperature();

    // Reject NaNs and impossible sensor glitches outside DHT11 operating envelope
    if (!isnan(h) && !isnan(t) && t >= 0.0f && t <= 50.0f && h >= 0.0f && h <= 100.0f) {
      temps[valid] = t;
      hums[valid] = h;
      valid++;
    } else {
      Serial.print("[DHT11] Invalid reading on attempt ");
      Serial.println(i + 1);
    }

    if (i < 2) {
      delay(2000); // Allow DHT11 >=2s recovery between reads
    }
  }

  if (valid == 0) {
    return false;
  }
  if (valid < 3) {
    Serial.print("[DHT11] Warning: only ");
    Serial.print(valid);
    Serial.println("/3 readings valid.");
  }

  outTemp = getMedian(temps, valid);
  outHum  = getMedian(hums, valid);
  return true;
}

// --- LITTLEFS QUEUE & FIREBASE REST HELPERS ---
int countQueuedRecords() {
  if (!littleFsReady || !LittleFS.exists(QUEUE_PATH)) {
    return 0;
  }
  File f = LittleFS.open(QUEUE_PATH, FILE_READ);
  if (!f) {
    return 0;
  }
  int count = 0;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() > 0) {
      count++;
    }
  }
  f.close();
  return count;
}

bool appendToQueue(const char* epochStr, const char* payload) {
  if (!littleFsReady) {
    Serial.println("[BUFFER] LittleFS unavailable; cannot queue offline record.");
    return false;
  }
  int currentCount = countQueuedRecords();
  if (currentCount >= MAX_BUFFERED_RECORDS) {
    Serial.println("[BUFFER] Queue full (MAX_BUFFERED_RECORDS reached); dropping oldest-skip.");
    return false;
  }

  File f = LittleFS.open(QUEUE_PATH, FILE_APPEND);
  if (!f) {
    Serial.println("[BUFFER] Failed to open queue file for append.");
    return false;
  }
  f.print(epochStr);
  f.print('|');
  f.println(payload);
  f.close();

  blinkYellow(2, 180); // 2 slow yellow blinks = buffered locally to LittleFS
  Serial.print("[BUFFER] Queued record ");
  Serial.print(epochStr);
  Serial.print(" (queue size: ");
  Serial.print(currentCount + 1);
  Serial.println(")");
  return true;
}

bool uploadToFirebase(const char* epochStr, const char* payload) {
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  // Open test-mode RTDB endpoint keyed by Unix timestamp: /<ROOM_ID>/<epoch>.json
  String endpoint = String(FIREBASE_URL) + "/" + ROOM_ID + "/" + epochStr + ".json";

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient https;
  https.setTimeout(10000);
  if (!https.begin(client, endpoint)) {
    Serial.println("[HTTP] Failed to initialize HTTPS connection.");
    return false;
  }
  https.addHeader("Content-Type", "application/json");

  int httpCode = https.PUT(String(payload));
  if (httpCode >= 200 && httpCode < 300) {
    Serial.print("[FIREBASE] PUT ");
    Serial.print(epochStr);
    Serial.print(" OK (HTTP ");
    Serial.print(httpCode);
    Serial.print(") -> ");
    Serial.println(payload);
    https.end();
    return true;
  }

  Serial.print("[FIREBASE] ERROR (HTTP ");
  Serial.print(httpCode);
  Serial.print("): ");
  if (httpCode > 0) {
    Serial.println(https.getString());
  } else {
    Serial.println(https.errorToString(httpCode));
  }
  https.end();
  return false;
}

bool flushQueue() {
  if (!littleFsReady || !LittleFS.exists(QUEUE_PATH) || WiFi.status() != WL_CONNECTED) {
    return false;
  }

  File inFile = LittleFS.open(QUEUE_PATH, FILE_READ);
  if (!inFile) {
    Serial.println("[BUFFER] Failed to open queue for reading.");
    return false;
  }
  File outFile = LittleFS.open(QUEUE_TMP_PATH, FILE_WRITE);
  if (!outFile) {
    Serial.println("[BUFFER] Failed to open temp queue for writing.");
    inFile.close();
    return false;
  }

  int flushed = 0;
  int remaining = 0;

  while (inFile.available()) {
    String line = inFile.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) {
      continue;
    }

    int sepIdx = line.indexOf('|');
    if (sepIdx <= 0 || sepIdx >= (int)line.length() - 1) {
      Serial.print("[BUFFER] Dropping malformed queue entry: ");
      Serial.println(line);
      continue;
    }

    String epochStr = line.substring(0, sepIdx);
    String payload  = line.substring(sepIdx + 1);

    if (flushed < MAX_FLUSH_PER_PASS && WiFi.status() == WL_CONNECTED &&
        uploadToFirebase(epochStr.c_str(), payload.c_str())) {
      flushed++;
      blinkYellow(1, 80);
    } else {
      outFile.println(line);
      remaining++;
    }
  }

  inFile.close();
  outFile.close();

  LittleFS.remove(QUEUE_PATH);
  if (remaining > 0) {
    if (!LittleFS.rename(QUEUE_TMP_PATH, QUEUE_PATH)) {
      Serial.println("[BUFFER] ERROR: Failed to rename temp queue file.");
      return false;
    }
  } else {
    LittleFS.remove(QUEUE_TMP_PATH);
  }

  Serial.print("[BUFFER] Flush pass complete — uploaded: ");
  Serial.print(flushed);
  Serial.print(", remaining: ");
  Serial.println(remaining);
  return (remaining == 0);
}

// --- WI-FI & NTP HELPERS ---
bool isTimeValid() {
  return time(nullptr) >= MIN_VALID_EPOCH;
}

bool ensureWiFi(bool forceAttempt) {
  if (WiFi.status() == WL_CONNECTED) {
    return true;
  }

  unsigned long nowMs = millis();
  if (!forceAttempt && (nowMs - lastWiFiAttemptMs < WIFI_RETRY_INTERVAL_MS)) {
    return false;
  }
  lastWiFiAttemptMs = nowMs;

  setStatusError();
  Serial.print("[WIFI] Connecting");
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) {
    delay(500);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print(" Connected! IP: ");
    Serial.println(WiFi.localIP());
    if (!littleFsReady || !LittleFS.exists(QUEUE_PATH)) {
      setStatusOK();
    }
    return true;
  }

  Serial.println(" FAILED!");
  setStatusError();
  return false;
}

// --- SAMPLE + UPLOAD OR BUFFER ---
void captureAndPublish(time_t recordEpoch) {
  struct tm timeinfo;
  localtime_r(&recordEpoch, &timeinfo);

  float tempC = 0.0f;
  float humidity = 0.0f;
  if (!readDHTMedian(tempC, humidity)) {
    Serial.println("[DHT11] Sampling skipped: all 3 read attempts failed.");
    setStatusError();
    return;
  }

  char epochStr[24];
  char dateStr[11]; // YYYY-MM-DD
  char timeStr[9];  // HH:MM:SS
  snprintf(epochStr, sizeof(epochStr), "%lld", (long long)recordEpoch);
  strftime(dateStr, sizeof(dateStr), "%Y-%m-%d", &timeinfo);
  strftime(timeStr, sizeof(timeStr), "%H:%M:%S", &timeinfo);

  char payload[128];
  snprintf(payload, sizeof(payload),
           "{\"date\":\"%s\",\"time\":\"%s\",\"humidity\":%.1f,\"temp\":%.1f}",
           dateStr, timeStr, humidity, tempC);

  if (WiFi.status() == WL_CONNECTED && uploadToFirebase(epochStr, payload)) {
    blinkYellow(3, 100); // 3 quick yellow blinks = pushed to cloud
    bool queueEmpty = !littleFsReady || !LittleFS.exists(QUEUE_PATH) || flushQueue();
    if (queueEmpty) {
      setStatusOK();
    } else {
      setStatusError();
    }
  } else {
    appendToQueue(epochStr, payload);
    setStatusError();
  }
}

void setup() {
  Serial.begin(115200);
  delay(2000);
  Serial.println("\n=== Project DSP-DFT: ESP32 Dev Module (38-pin) + DHT11 Node Boot ===");

  pinMode(LED_GREEN, OUTPUT);
  pinMode(LED_YELLOW, OUTPUT);
  pinMode(LED_RED, OUTPUT);

  // Boot lamp test (all 3 LEDs ON for 0.5s)
  digitalWrite(LED_GREEN, HIGH);
  digitalWrite(LED_YELLOW, HIGH);
  digitalWrite(LED_RED, HIGH);
  delay(500);
  digitalWrite(LED_GREEN, LOW);
  digitalWrite(LED_YELLOW, LOW);
  digitalWrite(LED_RED, LOW);

  littleFsReady = LittleFS.begin(true);
  if (littleFsReady) {
    Serial.print("[BUFFER] LittleFS mounted. Queued records: ");
    Serial.println(countQueuedRecords());
  } else {
    Serial.println("[BUFFER] WARNING: LittleFS mount failed!");
  }

  dht.begin();
  ensureWiFi(true);
  configTime(GMT_OFFSET, DST_OFFSET, NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3);

  struct tm timeinfo;
  if (WiFi.status() == WL_CONNECTED && getLocalTime(&timeinfo, 10000)) {
    Serial.println(&timeinfo, "[NTP] Synced: %Y-%m-%d %H:%M:%S (UTC+8)");

    if (littleFsReady && LittleFS.exists(QUEUE_PATH)) {
      flushQueue();
    }

    if (UPLOAD_ON_BOOT) {
      time_t now = time(nullptr);
      captureAndPublish(now);
      if (timeinfo.tm_min % SAMPLE_INTERVAL_MIN == 0) {
        lastSampledSlot = now - timeinfo.tm_sec;
      }
    } else if (!littleFsReady || !LittleFS.exists(QUEUE_PATH)) {
      setStatusOK();
    }
  } else {
    Serial.println("[STARTUP] Wi-Fi or NTP sync incomplete; will retry in loop.");
    setStatusError();
  }
}

void loop() {
  // Monitor Wi-Fi and resync NTP / flush backlog upon reconnect
  if (WiFi.status() != WL_CONNECTED) {
    setStatusError();
    if (ensureWiFi(false) && !isTimeValid()) {
      configTime(GMT_OFFSET, DST_OFFSET, NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3);
    }
  } else {
    if (!isTimeValid()) {
      configTime(GMT_OFFSET, DST_OFFSET, NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3);
      delay(1000);
    }
    if (littleFsReady && LittleFS.exists(QUEUE_PATH)) {
      if (flushQueue()) {
        setStatusOK();
      } else {
        setStatusError();
      }
    }
  }

  // Trigger sampling strictly once per NTP-aligned 15-min slot (:00, :15, :30, :45)
  time_t now = time(nullptr);
  if (now >= MIN_VALID_EPOCH) {
    struct tm timeinfo;
    localtime_r(&now, &timeinfo);

    if (timeinfo.tm_min % SAMPLE_INTERVAL_MIN == 0) {
      time_t slotEpoch = now - timeinfo.tm_sec;
      if (slotEpoch != lastSampledSlot) {
        lastSampledSlot = slotEpoch;
        captureAndPublish(slotEpoch);
      }
    }
  }

  delay(1000);
}
