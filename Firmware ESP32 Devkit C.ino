#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Wire.h>
#include "esp_sleep.h"
#include "Adafruit_SHT31.h"

// ---------- CONFIG ----------
const char* WIFI_SSID  = "roja";
const char* WIFI_PASS  = "12345678";
const char* SCRIPT_URL = "https://script.google.com/macros/s/AKfycbwYUqg3Z2RndXD88h0vzi3vZWGKng9aY31tk0pSy9pucZtjtyYXwJzmgOK0kJzUJkIi/exec";
const char* API_KEY    = "capstone_e1_key";   // same as Code.gs

const uint32_t CYCLE_MS         = 300000;  // one data point every 5 min
const uint32_t WARMUP_MS        = 120000;  // AGS10 warm-up, first power-up only
const uint32_t BOOT_OVERHEAD_MS = 400;     // boot time not counted by millis()

#define SDA_A 21
#define SCL_A 22
#define SDA_B 16
#define SCL_B 17
#define I2C_FREQ 10000      // AGS10 needs <= 15 kHz
#define AGS10_ADDR 0x1A

// ---------- battery monitor ----------
#define BAT_PIN 34                 // ADC1 pin (ADC2 does not work while WiFi is on)
const float DIVIDER_RATIO = 2.0;   // (R1+R2)/R2 -> 100k + 100k = 2.0
const float BAT_CAL       = 0.994;  // fine-tune against a multimeter (see notes)

Adafruit_SHT31 sht1(&Wire);
Adafruit_SHT31 sht2(&Wire);

// ---------- AGS10 ----------
uint8_t crc8(const uint8_t *data, int len) {
  uint8_t crc = 0xFF;
  for (int i = 0; i < len; i++) {
    crc ^= data[i];
    for (int b = 0; b < 8; b++)
      crc = (crc & 0x80) ? (crc << 1) ^ 0x31 : (crc << 1);
  }
  return crc;
}

// TVOC in ppb, -1 = error, -2 = not ready
long readAGS10(TwoWire &bus) {
  bus.beginTransmission(AGS10_ADDR);
  bus.write((uint8_t)0x00);
  if (bus.endTransmission() != 0) return -1;
  delay(30);
  if (bus.requestFrom((uint8_t)AGS10_ADDR, (uint8_t)5) != 5) return -1;
  uint8_t buf[5];
  for (int i = 0; i < 5; i++) buf[i] = bus.read();
  if (crc8(buf, 4) != buf[4]) return -1;
  if (buf[0] & 0x01) return -2;
  return ((long)buf[1] << 16) | ((long)buf[2] << 8) | buf[3];
}

// retry a few times (AGS10 must not be read faster than ~1.5 s)
long readAGS10Retry(TwoWire &bus) {
  long v = -1;
  for (int i = 0; i < 5; i++) {
    v = readAGS10(bus);
    if (v >= 0) return v;
    delay(2000);
  }
  return v;
}

// ---------- battery voltage ----------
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

// ---------- JSON helpers (skip invalid values) ----------
void addFloat(String &json, const char* key, float v) {
  if (isnan(v)) return;
  if (json.length() > 1) json += ",";
  json += "\"" + String(key) + "\":" + String(v, 2);
}

void addInt(String &json, const char* key, long v) {
  if (v < 0) return;
  if (json.length() > 1) json += ",";
  json += "\"" + String(key) + "\":" + String(v);
}

// ---------- WiFi + upload ----------
bool connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) delay(250);
  return WiFi.status() == WL_CONNECTED;
}

void upload(const String &json) {
  if (!connectWiFi()) { Serial.println("WiFi failed, data lost for this cycle"); return; }

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  http.setTimeout(10000);
  http.begin(client, SCRIPT_URL);
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(json);
  Serial.printf("HTTP %d: %s\n", code, http.getString().c_str());
  http.end();

  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}

void setup() {
  Serial.begin(115200);
  delay(200);

  // First power-up / reset (not a timer wake-up): let the AGS10s warm up once
  if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_TIMER) {
    Serial.println("First boot: warming up AGS10 for 120 s...");
    Serial.flush();
    esp_sleep_enable_timer_wakeup((uint64_t)WARMUP_MS * 1000ULL);
    esp_light_sleep_start();
  }

  uint32_t t0 = millis();   // active time is measured from here

  // 1) read everything (sensors are already powered and warm)
  Wire.begin(SDA_A, SCL_A, I2C_FREQ);
  Wire1.begin(SDA_B, SCL_B, I2C_FREQ);

  bool ok1 = sht1.begin(0x44);
  bool ok2 = sht2.begin(0x45);

  float temp1  = ok1 ? sht1.readTemperature() : NAN;
  float humid1 = ok1 ? sht1.readHumidity()    : NAN;
  float temp2  = ok2 ? sht2.readTemperature() : NAN;
  float humid2 = ok2 ? sht2.readHumidity()    : NAN;
  long  tvoc1  = readAGS10Retry(Wire);
  long  tvoc2  = readAGS10Retry(Wire1);
  float vbat_raw = readBatteryVoltage();  // read before WiFi turns on (less voltage sag)
  float vbat = batteryPercent(vbat_raw);

  Serial.printf("S1: %.2f C, %.2f %%RH, TVOC %ld | S2: %.2f C, %.2f %%RH, TVOC %ld\n",
                temp1, humid1, tvoc1, temp2, humid2, tvoc2);

  Serial.printf("Battery: %.2f %\n", vbat);

  // 2) upload
  String data = "{";
  addFloat(data, "temp1",  temp1);
  addFloat(data, "humid1", humid1);
  addInt  (data, "tvoc1",  tvoc1);
  addFloat(data, "temp2",  temp2);
  addFloat(data, "humid2", humid2);
  addInt  (data, "tvoc2",  tvoc2);
  addFloat(data, "vbat",   vbat);
  data += "}";

  if (data.length() > 2) {
    String json = "{\"api_key\":\"" + String(API_KEY) + "\"," + data.substring(1);
    upload(json);
  } else {
    Serial.println("No valid readings, nothing sent");
  }

  // 3) deep sleep for the rest of the 5-minute cycle (3V3 rail stays on)
  uint32_t elapsed = (millis() - t0) + BOOT_OVERHEAD_MS;
  uint32_t sleepMs = (elapsed < CYCLE_MS) ? (CYCLE_MS - elapsed) : 1000;
  Serial.printf("Deep sleep for %lu s\n", (unsigned long)(sleepMs / 1000));
  Serial.flush();
  esp_sleep_enable_timer_wakeup((uint64_t)sleepMs * 1000ULL);
  esp_deep_sleep_start();
}

void loop() {
  // never reached: every cycle runs in setup() after a deep-sleep reset
}