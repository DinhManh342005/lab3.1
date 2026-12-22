/* ============================================================================
Author: Đinh Đức Mạnh
-  LAB 3.1 - HE THONG QUAN LY NONG TRAI THONG MINH (HTTP POLLING)
-  Board : ESP32 DevKit-C V4        Platform: Wokwi + Arduino framework
-  Giao tiep: ESP32 <--(HTTPS POST /api/esp/sync)--> Node.js Server (Khong MQTT)
- ==========================================================================*/

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <DHT.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <ESP32Servo.h>

/* ----------------------------- CAU HINH ---------------------------------- */
#define WIFI_SSID       "Wokwi-GUEST"
#define WIFI_PASS       ""

// DAN LINK CLOUDFLARE TUNNEL HOAC RENDER CUA BAN VAO DAY (GIU DUOI /api/esp/sync)
const char* SERVER_SYNC_URL = "https://gqfok-113-185-45-158.run.pinggy-free.link/api/esp/sync";
const char* DEVICE_KEY      = "smartfarm-hieu-2026";

/* ------------------------------- CHAN GPIO -------------------------------- */
#define PIN_DHT        15   // DHT22 data
#define PIN_SOIL       34   // ADC1 - cam bien do am dat
#define PIN_LDR        35   // ADC1 - cam bien anh sang
#define PIN_TANK       32   // ADC1 - cam bien muc nuoc be
#define PIN_RAIN        4   // DI   - cong tac gat mua (Trai/LOW = mua)
#define PIN_BTN_MODE    5   // DI   - nut doi che do AUTO/MANUAL

#define PIN_PUMP       25   // Relay 1 - bom tuoi
#define PIN_LIGHT      26   // Relay 2 - den chieu sang
#define PIN_FAN        27   // Relay 3 - quat thong gio
#define PIN_SERVO      13   // Servo   - mai che
#define PIN_BUZZER     14   // Buzzer  - canh bao

/* ------------------------------ DOI TUONG -------------------------------- */
DHT dht(PIN_DHT, DHT22);
LiquidCrystal_I2C lcd(0x27, 20, 4);
Servo roofServo;
WiFiClientSecure secureClient;
HTTPClient http;

/* ------------------------- BIEN TRANG THAI ------------------------------- */
struct Sensors {
  float  temp = 0, humi = 0;
  int    soil = 0;
  int    lux  = 0;
  int    tank = 0;
  bool   rain = false;
} sv;

struct Devices {
  bool pump  = false;
  bool light = false;
  bool fan   = false;
  int  roof  = 0;       // 0 = mo, 45 = mo 1/2, 60 = mo he, 90 = dong
} dev;

struct Config {
  int soilMin = 40;
  int tempMax = 33;
  int luxMin  = 300;
  int luxMax  = 1500;
  int tankMin = 20;
} cfg;

bool autoMode      = true;
bool alarmOn       = false;
bool serverOnline  = false;
String alarmMsg    = "";

int  lastAckSeq    = 0;
bool needQuickSync = false;

unsigned long tSensor = 0, tSync = 0, tLcd = 0, tBtn = 0;
const unsigned long SYNC_INTERVAL_MS = 1500; // Chu ky polling 1.5 giay
uint8_t lcdPage = 0;

/* ========================== TIEN ICH / HELPER ============================ */
int adcToPercent(int raw) {
  return constrain(map(raw, 0, 4095, 0, 100), 0, 100);
}

void applyDevices() {
  digitalWrite(PIN_PUMP,  dev.pump  ? HIGH : LOW);
  digitalWrite(PIN_LIGHT, dev.light ? HIGH : LOW);
  digitalWrite(PIN_FAN,   dev.fan   ? HIGH : LOW);
  roofServo.write(dev.roof);
}

/* ============================ DOC CAM BIEN =============================== */
void readSensors() {
  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (!isnan(t)) sv.temp = t;
  if (!isnan(h)) sv.humi = h;

  sv.soil = adcToPercent(analogRead(PIN_SOIL));
  sv.tank = adcToPercent(analogRead(PIN_TANK));

  int rawL = analogRead(PIN_LDR);
  sv.lux   = map(rawL, 4095, 0, 0, 2000);
  sv.rain  = (digitalRead(PIN_RAIN) == LOW);
}

/* ======================== DIEU KHIEN TU DONG ============================= */
void autoControl() {
  if (!autoMode) return;

  Devices prev = dev;

  // 1. Tuoi tieu: dat kho + khong mua + be con nuoc
  if (sv.soil < cfg.soilMin && !sv.rain && sv.tank > cfg.tankMin) {
    dev.pump = true;
  } else if (sv.soil >= cfg.soilMin + 10 || sv.rain || sv.tank <= cfg.tankMin) {
    dev.pump = false;
  }

  // 2. Thong gio theo nhiet do (tre 2 do)
  if (sv.temp > cfg.tempMax) {
    dev.fan = true;
  } else if (sv.temp < cfg.tempMax - 2) {
    dev.fan = false;
  }

  // 3. Chieu sang bo sung khi thieu sang
  if (sv.lux < cfg.luxMin) {
    dev.light = true;
  } else if (sv.lux > cfg.luxMin + 100) {
    dev.light = false;
  }

  // 4. Mai che: dong (90) khi mua hoac nang to, mo (0) khi tanh mua va nang diu
  if (sv.rain || sv.lux >= cfg.luxMax) {
    dev.roof = 90;
  } else if (!sv.rain && sv.lux <= cfg.luxMax - 150) {
    dev.roof = 0;
  }

  if (prev.pump != dev.pump || prev.light != dev.light ||
      prev.fan != dev.fan || prev.roof != dev.roof) {
    applyDevices();
    needQuickSync = true;
  }
}

void checkAlarm() {
  alarmMsg = "";
  if (sv.tank < cfg.tankMin)          alarmMsg = "CANH BAO: Can nuoc!";
  else if (sv.temp > cfg.tempMax + 5) alarmMsg = "CANH BAO: Qua nong!";
  else if (sv.soil < 10)              alarmMsg = "CANH BAO: Dat qua kho!";

  bool want = alarmMsg.length() > 0;
  if (want != alarmOn) {
    alarmOn = want;
    digitalWrite(PIN_BUZZER, alarmOn ? HIGH : LOW);
  }
}

/* ================================ LCD ==================================== */
const char* roofLabel() {
  if (dev.roof >= 85) return "DONG";
  if (dev.roof >= 55) return "MO HE";
  if (dev.roof >= 30) return "MO 1/2";
  return "MO";
}

void updateLcd() {
  char l[21];
  lcd.clear();
  if (lcdPage == 0) {
    lcd.setCursor(0, 0); lcd.print("  SMART FARM HVKTMM ");
    snprintf(l, 21, "Nhiet do : %5.1f C", sv.temp);        lcd.setCursor(0, 1); lcd.print(l);
    snprintf(l, 21, "Am k.khi : %5.1f %%", sv.humi);       lcd.setCursor(0, 2); lcd.print(l);
    snprintf(l, 21, "Am dat   : %3d %%  %s", sv.soil, sv.rain ? "MUA" : "");
    lcd.setCursor(0, 3); lcd.print(l);
  } else if (lcdPage == 1) {
    lcd.setCursor(0, 0); lcd.print("--- MOI TRUONG ---");
    snprintf(l, 21, "Anh sang : %4d lux", sv.lux);         lcd.setCursor(0, 1); lcd.print(l);
    snprintf(l, 21, "Muc nuoc : %3d %%", sv.tank);         lcd.setCursor(0, 2); lcd.print(l);
    snprintf(l, 21, "Che do   : %s", autoMode ? "AUTO" : "MANUAL");
    lcd.setCursor(0, 3); lcd.print(l);
  } else {
    lcd.setCursor(0, 0); lcd.print("--- THIET BI ---");
    snprintf(l, 21, "Bom:%s  Den:%s", dev.pump ? "ON " : "OFF", dev.light ? "ON" : "OFF");
    lcd.setCursor(0, 1); lcd.print(l);
    snprintf(l, 21, "Quat:%s Mai:%s", dev.fan ? "ON " : "OFF", roofLabel());
    lcd.setCursor(0, 2); lcd.print(l);
    lcd.setCursor(0, 3);
    lcd.print(alarmMsg.length() ? alarmMsg : (serverOnline ? "HTTP: Online" : "HTTP: Offline"));
  }
  lcdPage = (lcdPage + 1) % 3;
}

/* ========================== XU LY LENH TU SERVER ========================= */
void applyCommandFromServer(JsonObject d) {
  if (d.containsKey("mode")) {
    autoMode = (String((const char*)d["mode"]) == "auto");
    Serial.printf("[CMD] Che do -> %s\n", autoMode ? "AUTO" : "MANUAL");
  }
  if (!autoMode) {
    if (d.containsKey("pump"))  dev.pump  = d["pump"].as<int>()  != 0;
    if (d.containsKey("light")) dev.light = d["light"].as<int>() != 0;
    if (d.containsKey("fan"))   dev.fan   = d["fan"].as<int>()   != 0;
    if (d.containsKey("roof"))  dev.roof  = constrain(d["roof"].as<int>(), 0, 180);
  }
  if (d.containsKey("soilMin")) cfg.soilMin = d["soilMin"];
  if (d.containsKey("tempMax")) cfg.tempMax = d["tempMax"];
  if (d.containsKey("luxMin"))  cfg.luxMin  = d["luxMin"];
  if (d.containsKey("luxMax"))  cfg.luxMax  = d["luxMax"];
  if (d.containsKey("tankMin")) cfg.tankMin = d["tankMin"];

  if (autoMode) autoControl();
  applyDevices();
}

/* =========================== HTTP POLLING SYNC =========================== */
void syncWithServer(bool isAckPacket) {
  if (WiFi.status() != WL_CONNECTED) {
    serverOnline = false;
    return;
  }

  // 1. Dong goi JSON trang thai & cam bien
  StaticJsonDocument<384> reqDoc;
  reqDoc["temp"]   = round(sv.temp * 10) / 10.0;
  reqDoc["humi"]   = round(sv.humi * 10) / 10.0;
  reqDoc["soil"]   = sv.soil;
  reqDoc["lux"]    = sv.lux;
  reqDoc["tank"]   = sv.tank;
  reqDoc["rain"]   = sv.rain;
  reqDoc["mode"]   = autoMode ? "auto" : "manual";
  reqDoc["alarm"]  = alarmMsg;
  reqDoc["ackSeq"] = lastAckSeq;
  reqDoc["isAck"]  = isAckPacket;

  JsonObject o = reqDoc.createNestedObject("dev");
  o["pump"]  = dev.pump;
  o["light"] = dev.light;
  o["fan"]   = dev.fan;
  o["roof"]  = dev.roof;

  String reqBody;
  serializeJson(reqDoc, reqBody);

  // 2. Gui HTTPS POST (bat setReuse de tai su dung ket noi TLS, giam do tre)
  http.setReuse(true);
  http.setTimeout(4000);
  if (!http.begin(secureClient, SERVER_SYNC_URL)) {
    Serial.println("[HTTP] Khong khoi tao duoc URL!");
    serverOnline = false;
    return;
  }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Device-Key", DEVICE_KEY);

  int httpCode = http.POST(reqBody);

  if (httpCode == 200) {
    serverOnline = true;
    String resBody = http.getString();
    StaticJsonDocument<512> resDoc;
    DeserializationError err = deserializeJson(resDoc, resBody);

    if (!err && !resDoc["cmd"].isNull()) {
      int cmdSeq = resDoc["cmdSeq"] | 0;
      Serial.printf("[HTTP <- CMD #%d] %s\n", cmdSeq, resBody.c_str());

      // Neu lenh moi hon lenh cuoi cung da gui xac nhan, thi thuc thi lenh va gui xac nhan nguoc len Server
      applyCommandFromServer(resDoc["cmd"].as<JsonObject>());
      lastAckSeq = cmdSeq;
      // Danh dau gui xac nhan nguoc len Server ngay lap tuc
      needQuickSync = true;
    } else if (!isAckPacket) {
      Serial.printf("[HTTP OK] %s\n", reqBody.c_str());
    }
  } else {
    serverOnline = false;
    Serial.printf("[HTTP LOI] Code = %d (%s)\n", httpCode, http.errorToString(httpCode).c_str());
    http.end(); // Dong ket noi loi de tao lai phien moi o luot sau
  }
}

/* ================================ WIFI =================================== */
void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(false);
  delay(100);
  lcd.setCursor(0, 2); lcd.print("Ket noi WiFi...     ");
  Serial.print("[WiFi] Dang ket noi");
  WiFi.begin(WIFI_SSID, WIFI_PASS, 6);

  unsigned long tStart = millis();
  while (WiFi.status() != WL_CONNECTED) {
    delay(250);
    Serial.print(".");
    if (millis() - tStart > 15000) {
      WiFi.disconnect(false);
      delay(100);
      WiFi.begin(WIFI_SSID, WIFI_PASS, 6);
      tStart = millis();
    }
  }
  Serial.printf("\n[WiFi] OK - IP: %s\n", WiFi.localIP().toString().c_str());
  lcd.setCursor(0, 2); lcd.print("WiFi OK! Sync...    ");
  lcd.setCursor(0, 3); lcd.print(WiFi.localIP().toString());
}

/* ================================ SETUP ================================== */
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n=== SMART FARM HTTP POLLING - LAB 3.1 ===");

  pinMode(PIN_RAIN,     INPUT_PULLUP);
  pinMode(PIN_BTN_MODE, INPUT_PULLUP);
  pinMode(PIN_PUMP,     OUTPUT);
  pinMode(PIN_LIGHT,    OUTPUT);
  pinMode(PIN_FAN,      OUTPUT);
  pinMode(PIN_BUZZER,   OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);

  Wire.begin(21, 22);
  lcd.init();
  Wire.setClock(400000);
  lcd.backlight();
  lcd.setCursor(0, 0); lcd.print("  SMART FARM HVKTMM ");
  lcd.setCursor(0, 1); lcd.print("Khoi dong HTTP...   ");

  connectWiFi();

  // Bo qua kiem tra chung chi SSL cho Cloudflare Tunnel / Render tren Wokwi
  secureClient.setInsecure();

  analogReadResolution(12);
  dht.begin();

  roofServo.setPeriodHertz(50);
  roofServo.attach(PIN_SERVO, 500, 2400);
  roofServo.write(0);
  applyDevices();

  readSensors();
  syncWithServer(false);
}

/* ================================= LOOP ================================== */
void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    serverOnline = false;
    connectWiFi();
  }

  // Nut cung doi che do AUTO/MANUAL
  if (digitalRead(PIN_BTN_MODE) == LOW && millis() - tBtn > 400) {
    tBtn = millis();
    autoMode = !autoMode;
    Serial.printf("[BTN] Che do -> %s\n", autoMode ? "AUTO" : "MANUAL");
    if (autoMode) autoControl();
    needQuickSync = true;
  }

  // Doc cam bien moi 300ms
  if (millis() - tSensor >= 300) {
    tSensor = millis();
    bool prevRain = sv.rain;
    readSensors();
    autoControl();
    checkAlarm();
    applyDevices();

    if (prevRain != sv.rain) {
      Serial.printf("[RAIN] Thoi tiet -> %s\n", sv.rain ? "DANG MUA" : "TANH RAO");
      needQuickSync = true;
      updateLcd();
    }
  }

  // Dong bo nhanh ngay khi vua thuc thi lenh hoac gat cong tac mua
  if (needQuickSync) {
    needQuickSync = false;
    syncWithServer(true);
    tSync = millis();
  }

  // Dong bo HTTP Polling dinh ky moi 1.5 giay
  if (millis() - tSync >= SYNC_INTERVAL_MS) {
    tSync = millis();
    syncWithServer(false);
  }

  if (millis() - tLcd >= 2500) {
    tLcd = millis();
    updateLcd();
  }
}