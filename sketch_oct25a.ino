#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <time.h>
#include <sys/time.h>
#include <esp_system.h>
#include "Adafruit_SHT31.h"

// =====================================================
// CONFIGURATION
// =====================================================

const char* WIFI_SSID = "Vila Qita Bawah";
const char* WIFI_PASS = "qurotaayun";

const char* SCRIPT_URL = "https://script.google.com/macros/s/AKfycbwYUqg3Z2RndXD88h0vzi3vZWGKng9aY31tk0pSy9pucZtjtyYXwJzmgOK0kJzUJkIi/exec";
const char* API_KEY    = "capstone_e1_key";

// Set false for Serial-only logging (Wi-Fi is then never started)
const bool SHEETS_UPLOAD_ENABLED = false;

// Timing
const uint32_t SAMPLE_MS          = 5000UL;     // sensor + battery read period
const uint32_t SHEETS_INTERVAL_MS = 300000UL;   // Sheets upload period (5 min)
const uint32_t AGS10_WARMUP_MS    = 120000UL;   // TVOC ignored until warmed up
const uint32_t WIFI_TIMEOUT_MS    = 20000UL;
const uint32_t NTP_TIMEOUT_MS     = 20000UL;

const char* NTP_SERVER_1 = "pool.ntp.org";
const char* NTP_SERVER_2 = "time.google.com";

// I2C (AGS10 requires a slow clock, <= ~15 kHz)
#define SDA_A 21
#define SCL_A 22
#define SDA_B 16
#define SCL_B 17
#define I2C_FREQ 10000
#define AGS10_ADDR 0x1A

// Battery monitor (vbat in Sheets = percentage 0-100)
#define BAT_PIN 34
const float DIVIDER_RATIO = 2.0f;   // 100k + 100k divider
const float BAT_CAL = 0.994f;

// =====================================================
// OBJECTS / STATE
// =====================================================

Adafruit_SHT31 sht1(&Wire);
Adafruit_SHT31 sht2(&Wire);

bool sht1OK = false;
bool sht2OK = false;

// Latest readings
float temp1 = NAN, humid1 = NAN, temp2 = NAN, humid2 = NAN;
long  tvoc1 = -1, tvoc2 = -1;
float batteryVoltage = 0, batteryPct = 0;

uint32_t bootMs = 0;
uint32_t lastSample = 0;
uint32_t lastUpload = 0;
uint32_t counter = 0;

// =====================================================
// AGS10
// =====================================================

uint8_t crc8(const uint8_t* data, int len) {
  uint8_t crc = 0xFF;
  for (int i = 0; i < len; i++) {
    crc ^= data[i];
    for (int b = 0; b < 8; b++) {
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
  }
  return crc;
}

// Returns TVOC in ppb; -1 = communication/CRC error; -2 = sensor not ready.
long readAGS10(TwoWire& bus) {
  bus.beginTransmission(AGS10_ADDR);
  bus.write((uint8_t)0x00);
  if (bus.endTransmission() != 0) return -1;

  delay(30);

  if (bus.requestFrom((uint8_t)AGS10_ADDR, (uint8_t)5) != 5) return -1;

  uint8_t buf[5];
  for (int i = 0; i < 5; i++) buf[i] = (uint8_t)bus.read();

  if (crc8(buf, 4) != buf[4]) return -1;
  if (buf[0] & 0x01) return -2;

  return ((long)buf[1] << 16) | ((long)buf[2] << 8) | (long)buf[3];
}

// =====================================================
// BATTERY
// =====================================================

float readBatteryVoltage() {
  analogSetPinAttenuation(BAT_PIN, ADC_11db);

  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) {
    sum += analogReadMilliVolts(BAT_PIN);
    delay(1);
  }
  return (sum / 16.0f) / 1000.0f * DIVIDER_RATIO * BAT_CAL;
}

float batteryPercent(float voltage) {
  float percent = ((voltage - 3.5f) / (3.9f - 3.5f)) * 100.0f;
  return constrain(percent, 0.0f, 100.0f);
}

// =====================================================
// JSON HELPERS
// =====================================================

void addFloat(String& json, const char* key, float value) {
  if (!isfinite(value)) return;
  if (json.length() > 1) json += ",";
  json += "\""; json += key; json += "\":"; json += String(value, 2);
}

void addInt(String& json, const char* key, long value) {
  if (value < 0) return;
  if (json.length() > 1) json += ",";
  json += "\""; json += key; json += "\":"; json += String(value);
}

// =====================================================
// WIFI + NTP
// =====================================================

bool connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return true;

  WiFi.persistent(false);
  WiFi.disconnect(true);
  delay(200);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);

  Serial.printf("Connecting to Wi-Fi: %s\n", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  const unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_TIMEOUT_MS) {
    delay(500);
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("Wi-Fi connected, IP: ");
    Serial.println(WiFi.localIP());
    return true;
  }

  Serial.printf("Wi-Fi failed. Status: %d\n", (int)WiFi.status());
  return false;
}

bool timeIsValid() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return tv.tv_sec >= 1704067200;   // 2024-01-01 UTC sanity floor
}

bool syncTimeNTP() {
  if (timeIsValid()) return true;

  Serial.println("Synchronizing clock with NTP...");
  configTime(0, 0, NTP_SERVER_1, NTP_SERVER_2);

  const unsigned long start = millis();
  while (millis() - start < NTP_TIMEOUT_MS) {
    if (timeIsValid()) {
      Serial.println("NTP time available.");
      return true;
    }
    delay(500);
  }

  Serial.println("NTP synchronization failed.");
  return false;
}

void makeUuidV4(char* output, size_t outputSize) {
  uint8_t bytes[16];
  for (int i = 0; i < 16; i += 4) {
    const uint32_t r = esp_random();
    bytes[i]     = (uint8_t)(r >> 24);
    bytes[i + 1] = (uint8_t)(r >> 16);
    bytes[i + 2] = (uint8_t)(r >> 8);
    bytes[i + 3] = (uint8_t)r;
  }
  bytes[6] = (bytes[6] & 0x0F) | 0x40;
  bytes[8] = (bytes[8] & 0x3F) | 0x80;

  snprintf(output, outputSize,
           "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           bytes[0], bytes[1], bytes[2], bytes[3],
           bytes[4], bytes[5], bytes[6], bytes[7],
           bytes[8], bytes[9], bytes[10], bytes[11],
           bytes[12], bytes[13], bytes[14], bytes[15]);
}

bool createSampleTime(String& sampledAt, String& sampleId) {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  if (tv.tv_sec < 1704067200) return false;

  struct tm utcTime;
  if (gmtime_r(&tv.tv_sec, &utcTime) == nullptr) return false;

  const unsigned int ms = (unsigned int)(tv.tv_usec / 1000);

  char iso[32];
  snprintf(iso, sizeof(iso), "%04d-%02d-%02dT%02d:%02d:%02d.%03uZ",
           utcTime.tm_year + 1900, utcTime.tm_mon + 1, utcTime.tm_mday,
           utcTime.tm_hour, utcTime.tm_min, utcTime.tm_sec, ms);

  char compact[32];
  snprintf(compact, sizeof(compact), "%04d%02d%02dT%02d%02d%02d%03uZ",
           utcTime.tm_year + 1900, utcTime.tm_mon + 1, utcTime.tm_mday,
           utcTime.tm_hour, utcTime.tm_min, utcTime.tm_sec, ms);

  char uuid[37];
  makeUuidV4(uuid, sizeof(uuid));

  sampledAt = String(iso);
  sampleId = "tofusense-" + String(compact) + "-" + String(uuid);
  return true;
}

// =====================================================
// GOOGLE SHEETS
// =====================================================

bool uploadSheets(const String& sampleId, const String& sampledAt) {
  String data = "{";
  addFloat(data, "temp1", temp1);
  addFloat(data, "humid1", humid1);
  addInt(data, "tvoc1", tvoc1);
  addFloat(data, "temp2", temp2);
  addFloat(data, "humid2", humid2);
  addInt(data, "tvoc2", tvoc2);
  addFloat(data, "vbat", batteryPct);
  data += "}";

  String json = "{\"api_key\":\"" + String(API_KEY) + "\",";
  json += "\"sample_id\":\"" + sampleId + "\",";
  json += "\"sampled_at\":\"" + sampledAt + "\",";
  json += data.substring(1);

  // Step 1: POST (redirect not followed automatically)
  WiFiClientSecure client1;
  client1.setInsecure();

  HTTPClient http1;
  http1.setTimeout(15000);
  http1.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
  const char* wantedHeaders[] = {"Location"};
  http1.collectHeaders(wantedHeaders, 1);

  if (!http1.begin(client1, SCRIPT_URL)) {
    Serial.println("Sheets HTTP begin failed.");
    return false;
  }

  http1.addHeader("Content-Type", "application/json");
  const int postCode = http1.POST(json);
  String response = http1.getString();
  const String location = http1.header("Location");
  http1.end();

  Serial.printf("Sheets POST status: %d\n", postCode);

  // Step 2: follow redirect with GET
  if ((postCode == 301 || postCode == 302 || postCode == 303 ||
       postCode == 307 || postCode == 308) && location.length() > 0) {
    WiFiClientSecure client2;
    client2.setInsecure();

    HTTPClient http2;
    http2.setTimeout(15000);
    http2.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);

    if (http2.begin(client2, location)) {
      const int getCode = http2.GET();
      response = http2.getString();
      Serial.printf("Sheets redirect GET status: %d\n", getCode);
      http2.end();
    } else {
      Serial.println("Sheets redirect begin failed.");
      return false;
    }
  }

  Serial.println(response);
  return response.indexOf("\"ok\":true") >= 0;
}

void doSheetsUpload() {
  if (!connectWiFi()) return;
  if (!syncTimeNTP()) return;

  String sampledAt, sampleId;
  if (!createSampleTime(sampledAt, sampleId)) return;

  const bool ok = uploadSheets(sampleId, sampledAt);
  Serial.printf("SHEETS RESULT: %s\n", ok ? "ACCEPTED" : "REJECTED / CHECK RESPONSE");
}

// =====================================================
// SETUP / LOOP
// =====================================================

void setup() {
  Serial.begin(115200);
  delay(200);

  Wire.begin(SDA_A, SCL_A, I2C_FREQ);
  Wire1.begin(SDA_B, SCL_B, I2C_FREQ);

  sht1OK = sht1.begin(0x44);
  sht2OK = sht2.begin(0x45);
  if (!sht1OK) Serial.println("SHT31 #1 not found at 0x44");
  if (!sht2OK) Serial.println("SHT31 #2 not found at 0x45");

  // if (SHEETS_UPLOAD_ENABLED) {
  //   if (connectWiFi()) syncTimeNTP();
  // }

  bootMs = millis();
  lastSample = bootMs;
  lastUpload = bootMs;

  Serial.println("counter,temp1,humid1,tvoc1,temp2,humid2,tvoc2,vbat_V,vbat_pct");
}

void loop() {
  const uint32_t now = millis();
  if (now - lastSample < SAMPLE_MS) return;

  lastSample += SAMPLE_MS;
  if (now - lastSample > SAMPLE_MS) lastSample = now;   // resync if we fell behind (e.g. after an upload)

  counter++;

  // SHT31
  temp1  = sht1OK ? sht1.readTemperature() : NAN;
  humid1 = sht1OK ? sht1.readHumidity()    : NAN;
  temp2  = sht2OK ? sht2.readTemperature() : NAN;
  humid2 = sht2OK ? sht2.readHumidity()    : NAN;

  // AGS10 (ignored during warm-up)
  if (now - bootMs >= AGS10_WARMUP_MS) {
    tvoc1 = readAGS10(Wire);
    tvoc2 = readAGS10(Wire1);
  } else {
    tvoc1 = -2;
    tvoc2 = -2;
  }

  // Battery
  batteryVoltage = readBatteryVoltage();
  batteryPct = batteryPercent(batteryVoltage);

  Serial.printf("%lu,%.2f,%.2f,%ld,%.2f,%.2f,%ld,%.2f,%.1f\n",
                (unsigned long)counter,
                temp1, humid1, tvoc1,
                temp2, humid2, tvoc2,
                batteryVoltage, batteryPct);

  // Periodic Sheets upload (blocks for a few seconds)
  // if (SHEETS_UPLOAD_ENABLED && now - lastUpload >= SHEETS_INTERVAL_MS) {
  //   lastUpload = now;
  //   doSheetsUpload();
  // }
}