#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <Wire.h>
#include <time.h>


#include <SensirionI2cSht4x.h>
#include <InfluxDbClient.h>
#include <InfluxDbCloud.h>

#include "Adafruit_HX711.h"

#include <WiFiMulti.h>

#include "esp_system.h"


// ------------------ WiFi / InfluxDB ------------------


#define WIFI_SSID "---" 
// WiFi password
#define WIFI_PASSWORD "---" 

#define DEVICE "ESP32"
   
#define INFLUXDB_URL "http://sr-labor.ddns.net:8881"
#define INFLUXDB_TOKEN "---"
#define INFLUXDB_ORG "362fecc62545b612"
#define INFLUXDB_BUCKET "irrigation_data"

#define TZ_INFO "UTC1"


InfluxDBClient client(INFLUXDB_URL, INFLUXDB_ORG, INFLUXDB_BUCKET, INFLUXDB_TOKEN, InfluxDbCloud2CACert);


#define DEVICE_ID "esp_1_manual_irrigation"

// ------------------ Pins ------------------
constexpr int WAKE_BTN_PIN  = 3;  // Must be RTC GPIO (0–21) for ESP32-S2 deep sleep wake
constexpr int PUMP_BTN_PIN  = 5;

constexpr int PUMP_IN1_PIN   = 1;
constexpr int DRV_SLEEP_PIN  = 2;

constexpr int SOIL_PIN = 7;
constexpr int HX711_DATA_PIN = 12;
constexpr int HX711_CLK_PIN  = 41;

constexpr int I2C_SDA = 8;
constexpr int I2C_SCL = 9;


// constexpr bool DRV_SLEEP_ACTIVE_LOW = false;

// ------------------ Behavior ------------------

constexpr uint64_t WAKE_INTERVAL_US = 5ULL * 60ULL * 1000000ULL; // 5 minutes

constexpr uint32_t WAIT_FOR_PUMP_MS   = 60 * 1000;
constexpr uint32_t POST_PUMP_DELAY_MS = 20 * 1000;

constexpr int BTN_ACTIVE_LEVEL = LOW;     // assuming INPUT_PULLUP
constexpr int PUMP_ON_LEVEL    = HIGH;
constexpr int PUMP_OFF_LEVEL   = LOW;

// If you rely on internal pullups for wake, keep RTC peripherals on
constexpr bool KEEP_RTC_PERIPH_ON = true;

// Pending queue size for NVS (keep small)
constexpr size_t MAX_PENDING_CHARS = 3000;

// ------------------ Globals ------------------
Preferences prefs;
String pendingLines;

SensirionI2cSht4x sht4x;
Adafruit_HX711 hx711(HX711_DATA_PIN, HX711_CLK_PIN);

// ------------------ Types ------------------
struct Sample {
  float tempC = NAN;
  float humidity = NAN;
  unsigned int soilRaw = 0;
  float soilPct = NAN;
  int32_t load_grams = 0;
  int32_t water_used = 0; // delta load_grams between pre and post samples
};

struct ParsedSample {
  uint32_t ts;     // NEW: epoch seconds of sampling
  String phase;
  float tempC;
  float humidity;
  int soilRaw;
  float soilPct;
  int32_t load_grams;
  int32_t water_used;
  bool pumpUsed;
  uint32_t pumpMs;
};



// ------------------ Helpers ------------------

constexpr uint32_t BTN_DEBOUNCE_MS = 30;

struct DebouncedButton {
  int pin = -1;
  int activeLevel = LOW;
  uint32_t debounceMs = 30;

  int stableState = HIGH;
  int lastRead = HIGH;
  uint32_t lastChange = 0;


  void begin(int p, uint32_t d, int active) {
    pin = p;
    debounceMs = d;
    activeLevel = active;
    lastRead = digitalRead(pin);
    stableState = lastRead;
    lastChange = millis();
  }

  void update() {
    int r = digitalRead(pin);
    if (r != lastRead) {
      lastRead = r;
      lastChange = millis();
    }
    if ((millis() - lastChange) >= debounceMs && stableState != lastRead) {
      stableState = lastRead;
    }
  }

  bool pressed() const {
    return stableState == activeLevel;
  }
};

DebouncedButton pumpBtn;


float soilPercent(int raw) { 

  return 218.79 + raw * (-0.0705);

  // Linear Regression Coefficients: [-0.07049571]
  // Linear Regression Intercept: 218.7905855407901
}

bool readSht40(float &tempC, float &humidity) {
  uint16_t error = sht4x.measureHighPrecision(tempC, humidity);
  if (error) {
    char errorMessage[256];
    errorToString(error, errorMessage, 256);
    Serial.print("SHT40 error: ");
    Serial.println(errorMessage);
    return false;
  }
  return true;
}

int32_t readLoadCell() {
  hx711.begin();
  delay(100);
  // HX711 channel A gain 128
  return (hx711.readChannelBlocking(CHAN_A_GAIN_128) / -409.5); // -409.5 is a calibration constant for the load cell, change for each setup
}

Sample readAllSensors() {
  Sample s;
  int sum = 0;
  int iterations = 50;
  readSht40(s.tempC, s.humidity);

  for(int i = 0; i < iterations; i++) { // reduce sensor fluctuation by averaging
    sum += analogRead(SOIL_PIN);
    delay(100);
  }
  
  if(sum / iterations < 3100) {
    s.soilRaw = sum / iterations;
  }
  else {
    s.soilRaw = 3099;
  }

  s.soilPct = soilPercent(s.soilRaw);
  s.load_grams = readLoadCell();
  return s;
}

void readLoadOnly(Sample &s, Sample &p) {
  for(int i = 0; i < 3; i++) {
    Serial.println(readLoadCell());
    delay(100);
  }
  s.load_grams = readLoadCell();
  s.water_used = s.load_grams - p.load_grams;
}

// void drvSetSleep(bool sleep) {
//   int level = sleep
//     ? (DRV_SLEEP_ACTIVE_LOW ? LOW : HIGH)
//     : (DRV_SLEEP_ACTIVE_LOW ? HIGH : LOW);
//   digitalWrite(DRV_SLEEP_PIN, level);
// }

void pumpCoast() {
  Serial.println("still here before low1");
  digitalWrite(PUMP_IN1_PIN, LOW);
  delay(1000);
    Serial.println("still here before low2");
  digitalWrite(PUMP_IN2_PIN, LOW);
  Serial.println("still here after pump coast");
}

void pumpOnForward() {
  Serial.println("pump activated forward");
  digitalWrite(PUMP_IN1_PIN, HIGH); // 26
  digitalWrite(PUMP_IN2_PIN, LOW);
}



bool isPumpPressed() {
  pumpBtn.update();
  return pumpBtn.pressed();
}


bool waitForPumpPress(uint32_t timeoutMs) {
  Serial.println("waiting for button press");
  uint32_t start = millis();
  while (millis() - start < timeoutMs) {
    if (isPumpPressed()) return true;
    delay(20);
  }
  return false;
}
uint32_t runPumpWhileHeld() {
  Serial.println("runpumpwhileheld called");
  //drvSetSleep(false);
  pumpOnForward();

  uint32_t start = millis();
  while (isPumpPressed()) {
    delay(10);
  }
  Serial.println("pumppress done");
  pumpCoast();
  delay(1000);
  Serial.println("pump set to coast");
  //drvSetSleep(true);

  return millis() - start;
}


String serializeSample(const char* phase, uint32_t ts, const Sample& s, bool pumpUsed, uint32_t pumpMs) {
  String line;
  line.reserve(140);
  line += String(ts); line += ",";
  line += phase; line += ",";
  line += String(s.tempC, 2); line += ",";
  line += String(s.humidity, 2); line += ",";
  line += String(s.soilRaw); line += ",";
  line += String(s.soilPct, 1); line += ",";
  line += String(s.load_grams); line += ",";
  line += String(s.water_used); line += ",";
  line += (pumpUsed ? "1" : "0"); line += ",";
  line += String(pumpMs);
  return line;
}


bool parseLine(const String& line, ParsedSample &out) {
  // Split by comma so we can accept both old (no water_used) and new formats
  String parts[10];
  int count = 0;
  int start = 0;
  while (start <= line.length() && count < 10) {
    int end = line.indexOf(',', start);
    if (end < 0) {
      parts[count++] = line.substring(start);
      break;
    }
    parts[count++] = line.substring(start, end);
    start = end + 1;
  }

  // Old format had 9 fields (no water_used), new format has 10
  if (count < 9) return false;

  bool hasWaterUsed = (count >= 10);

  out.ts       = (uint32_t)parts[0].toInt();
  out.phase    = parts[1];
  out.tempC    = parts[2].toFloat();
  out.humidity = parts[3].toFloat();
  out.soilRaw  = parts[4].toInt();
  out.soilPct  = parts[5].toFloat();
  out.load_grams = (int32_t)parts[6].toInt();

  int idxPumpUsed = hasWaterUsed ? 8 : 7;
  int idxPumpMs   = hasWaterUsed ? 9 : 8;

  out.water_used = hasWaterUsed ? (int32_t)parts[7].toInt() : 0;
  out.pumpUsed = parts[idxPumpUsed].toInt() != 0;
  out.pumpMs   = (uint32_t)parts[idxPumpMs].toInt();

  return true;
}


bool sendSampleToInflux(const ParsedSample &p) {

  Point pt("plant_watering");
  pt.addTag("device", DEVICE_ID);
  pt.addTag("phase", p.phase);

  pt.setTime((time_t)p.ts);
  pt.addField("source_ts", (int64_t)p.ts);     // als field als backup

  pt.addField("temp_c", p.tempC);
  pt.addField("humidity_rh", p.humidity);
  pt.addField("soil_raw", p.soilRaw);
  pt.addField("soil_pct", p.soilPct);
  pt.addField("load_grams", p.load_grams);
  pt.addField("water_used", p.water_used);
  pt.addField("pump_used", p.pumpUsed ? 1 : 0);
  pt.addField("pump_ms", (int32_t)p.pumpMs);

  Serial.println(pt.toLineProtocol()); // See what is actually sent

  return client.writePoint(pt);
}


void loadPending() {
  pendingLines = prefs.getString("pending", "");
  Serial.print("Pending bytes loaded: ");
  Serial.println(pendingLines.length());
}

void savePending() {
  prefs.putString("pending", pendingLines);
}

void appendPending(const String &line) {
  if (line.length() == 0) return;

  // Trim oldest lines if needed
  while (pendingLines.length() + line.length() + 1 > MAX_PENDING_CHARS) {
    int cut = pendingLines.indexOf('\n');
    if (cut < 0) {
      pendingLines = "";
      break;
    }
    pendingLines.remove(0, cut + 1);
  }

  if (pendingLines.length() > 0) pendingLines += "\n";
  pendingLines += line;
  savePending();
  Serial.print("Queued line, total bytes: ");
  Serial.println(pendingLines.length());
}

bool flushPending() {
  if (pendingLines.length() == 0) return true;

  String remaining;
  int start = 0;
  bool ok = true;

  while (start < pendingLines.length()) {
    int end = pendingLines.indexOf('\n', start);
    if (end < 0) end = pendingLines.length();
    String line = pendingLines.substring(start, end);

    ParsedSample p;
    if (ok && parseLine(line, p) && sendSampleToInflux(p)) {
      Serial.print("pending sample sent to influx with pump_ms: ");
      Serial.println(p.pumpMs);
    } else {
      ok = false;
      if (remaining.length() > 0) remaining += "\n";
      remaining += line;
    }

    start = end + 1;
  }
  pendingLines = remaining;
  savePending();
  Serial.print("After flush, pending bytes: ");
  Serial.println(pendingLines.length());
  return ok;
}

bool connectWiFi(WiFiMulti wifiMulti) {
  WiFi.mode(WIFI_STA);
  wifiMulti.addAP(WIFI_SSID, WIFI_PASSWORD);
  uint32_t start = millis();
  long int timeoutMs = 20000;
  while (wifiMulti.run() != WL_CONNECTED && millis() - start < timeoutMs) {
      delay(250);
    }
  if (WiFi.status() == WL_CONNECTED) {
    timeSync(TZ_INFO, "pool.ntp.org", "time.nis.gov");
    return true;
  }
  return false;
}

void disconnectWiFi() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}

void goToSleep() {
  Serial.println("going to sleep...");
  uint64_t mask = 1ULL << WAKE_BTN_PIN;
  constexpr esp_sleep_ext1_wakeup_mode_t WAKE_MODE =
      (BTN_ACTIVE_LEVEL == LOW) ? ESP_EXT1_WAKEUP_ALL_LOW : ESP_EXT1_WAKEUP_ANY_HIGH;

  esp_sleep_enable_ext1_wakeup(mask, WAKE_MODE);
  esp_sleep_enable_timer_wakeup(WAKE_INTERVAL_US);

  delay(50);
  esp_deep_sleep_start();
}


 

// ------------------ Main Flow ------------------
void setup() {
  Serial.begin(115200);
  delay(1000);
  
  client.setWriteOptions(WriteOptions().writePrecision(WritePrecision::S));

  Serial.printf("Reset reason: %d\n", esp_reset_reason());
  // Serial.println("last error of influx");
  // Serial.println(client.getLastErrorMessage());


  pinMode(PUMP_IN1_PIN, OUTPUT);
  pinMode(PUMP_IN2_PIN, OUTPUT);
  pinMode(PUMP_BTN_PIN, INPUT_PULLUP);
  pinMode(WAKE_BTN_PIN, INPUT);
  // pinMode(DRV_SLEEP_PIN, OUTPUT);
  pinMode(SOIL_PIN, INPUT);

  digitalWrite(PUMP_IN1_PIN, LOW);
  digitalWrite(PUMP_IN2_PIN, LOW);

  //drvSetSleep(true); // keep driver asleep until needed


}



void loop() {

  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  bool wokeByTimer  = (cause == ESP_SLEEP_WAKEUP_TIMER);
  bool wokeByButton = (cause == ESP_SLEEP_WAKEUP_EXT1);
  
  WiFiMulti wifiMulti;
  if (wokeByTimer) {
  // Timer wake: read + upload only
  Sample s = readAllSensors();            // or your minimal set
  uint32_t ts = (uint32_t)time(nullptr);

  String line = serializeSample("timer", ts, s, false, 0);

  if (!connectWiFi(wifiMulti)) {
    appendPending(line);
    disconnectWiFi();
    goToSleep();
  }

  flushPending();
  ParsedSample p;
  if (!parseLine(line, p) || !sendSampleToInflux(p)) {
    appendPending(line);
  }
  disconnectWiFi();
  goToSleep();
}

// Button wake (or power‑on reset)
if (wokeByButton || cause == ESP_SLEEP_WAKEUP_UNDEFINED) {

  pumpBtn.begin(PUMP_BTN_PIN, BTN_DEBOUNCE_MS, BTN_ACTIVE_LEVEL);

  Wire.begin(I2C_SDA, I2C_SCL);

  sht4x.begin(Wire, 0x44);

  hx711.begin();

  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);

  prefs.begin("queue", false);
  loadPending(); // get lines from nv storage and save to variable pendinglines

  Serial.println("readin all sensors");

Sample pre = readAllSensors();
  Serial.println("sensor read done");
  
if (connectWiFi(wifiMulti)) {
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  struct tm timeinfo;
  getLocalTime(&timeinfo, 10000); // wait for NTP
}
uint32_t tsPre = (uint32_t)time(nullptr);
Serial.println("before waitforpumppress called");
bool pumpUsed = waitForPumpPress(WAIT_FOR_PUMP_MS);
Serial.println("after pump used called");
delay(100);
uint32_t pumpMs = 0;
Sample post;

if (pumpUsed) {
  Serial.println("if pump used");
  pumpMs = runPumpWhileHeld();
  delay(POST_PUMP_DELAY_MS);
}

uint32_t tsPost = (uint32_t)time(nullptr);
readLoadOnly(post, pre);

String preLine  = serializeSample("pre",  tsPre,  pre,  pumpUsed, pumpMs);
String postLine = pumpUsed ? serializeSample("post", tsPost, post, pumpUsed, pumpMs) : "";

  if (!connectWiFi(wifiMulti)) { // if wifi connect fails, save to buffer and try again later
    Serial.println("WRITING TO BUFFER; WIFI FAILED");
    appendPending(preLine);
    if (pumpUsed) appendPending(postLine);
    disconnectWiFi();
    goToSleep();
  }

  time_t now = time(nullptr);
  Serial.printf("Epoch time after wififailcheck: %ld\n", (long)now); // ----- -- - -- - -- - - - --  - --  - - -- -- - - - - - - - - - -- -- - - -- - - - - - 

  if (client.validateConnection()) {
    Serial.print("Connected to InfluxDB: ");
    Serial.println(client.getServerUrl());
  } else {
    Serial.print("InfluxDB connection failed: ");
    Serial.println(client.getLastErrorMessage());
  }

  bool pendingOk = flushPending();
  bool newOk = pendingOk;

  ParsedSample p1;
  if (newOk && parseLine(preLine, p1)) {
    newOk = sendSampleToInflux(p1);
    
  } else {
    newOk = false;
  }

  if (newOk && pumpUsed) {
    ParsedSample p2;
    if (parseLine(postLine, p2)) {
      newOk = sendSampleToInflux(p2);
    } else {
      newOk = false;
    }
  }

  if (!newOk) {
    Serial.println("there was en error, writing data to buffer instead of influx");
    appendPending(preLine);
    if (pumpUsed) appendPending(postLine);
  }

  disconnectWiFi();
  goToSleep();
}
}
