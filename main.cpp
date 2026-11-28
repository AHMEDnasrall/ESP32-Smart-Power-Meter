// language: C++, file: main.cpp, target: ESP32 + INA219 + R010, PlatformIO
// BENCH PSU MONITOR V10.1
// - auto zero on boot if no load detected
// - MIN_VOLTAGE_V = 0.5V (100kΩ pull-down suppresses phantom to ~0.32V)
// - NVS: shuntOhms + zeroOffset survive reboot/reflash
// - 128-sample hardware averaging
// - EMA software filter
// - Runtime shunt calibration via HTTP + WebSocket
// - Phantom reading clamp below 0.5V

#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_INA219.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <ESPAsyncWebServer.h>
#include <AsyncTCP.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include <esp_idf_version.h>


// ============================================================
// CONFIGURATION
// ============================================================

static constexpr float SHUNT_DEFAULT = 0.04184f;
static constexpr float MAX_CURRENT_A = 8.0f;
static constexpr float MAX_VOLTAGE_V = 25.0f;

// 100kΩ pull-down between VIN+ and GND
// suppresses floating phantom to ~0.32V max
// 0.5V threshold safely above phantom, allows reading from 0.5V
static constexpr float MIN_VOLTAGE_V = 0.5f;

static constexpr float V_ALPHA       = 0.30f;
static constexpr float I_ALPHA       = 0.30f;

static constexpr uint32_t SAMPLE_MS  = 150;
static constexpr uint32_t SEND_MS    = 160;
static constexpr uint32_t SERIAL_MS  = 2000;


// ============================================================
// PINS
// ============================================================

static constexpr uint8_t CAL_PIN = 0;
static constexpr uint8_t LED_PIN = 2;
static constexpr uint8_t SDA_PIN = 21;
static constexpr uint8_t SCL_PIN = 22;


// ============================================================
// NVS
// ============================================================

Preferences prefs;

static constexpr char NVS_NS[]    = "psumeter";
static constexpr char NVS_SHUNT[] = "shunt_ohms";
static constexpr char NVS_ZERO[]  = "zero_offset";


// ============================================================
// INA219
// ============================================================

Adafruit_INA219 ina219(0x40);
bool inaReady = false;


// ============================================================
// INA219 CUSTOM CONFIG
// CAL_REG 0x4000: current_LSB = 8A/32768 = 244µA/bit
// CFG_REG 0x17FF:
//   BRNG=1  → 32V bus
//   PGA=01  → ±80mV shunt (8A × 0.01Ω = 80mV)
//   BADC=1111 → 128-sample avg, 68ms
//   SADC=1111 → 128-sample avg, 68ms
//   MODE=111  → continuous shunt+bus
// ============================================================

// CFG_REG جديد:
// BRNG=1  → 32V bus
// PGA=11  → ±320mV shunt range
// BADC=1111 → 128-sample
// SADC=1111 → 128-sample  
// MODE=111  → continuous
// = 0x3FFF

static void configureINA219() {
    constexpr uint16_t CAL_REG = 0x4000;
    constexpr uint16_t CFG_REG = 0x3FFF;  // PGA=11 → ±320mV

    Wire.beginTransmission(0x40);
    Wire.write(0x05);
    Wire.write((CAL_REG >> 8) & 0xFF);
    Wire.write(CAL_REG & 0xFF);
    Wire.endTransmission();

    Wire.beginTransmission(0x40);
    Wire.write(0x00);
    Wire.write((CFG_REG >> 8) & 0xFF);
    Wire.write(CFG_REG & 0xFF);
    Wire.endTransmission();

    Serial.println("INA219 PGA:  ±320mV");
    Serial.println("INA219 AVG:  128 samples (~136ms)");
}


// ============================================================
// MEASUREMENTS
// ============================================================

float shuntOhms   = SHUNT_DEFAULT;
float zeroOffsetA = 0.0f;

float rawBusV     = 0.0f;
float rawShuntmV  = 0.0f;
float rawInputV   = 0.0f;
float rawCurrentA = 0.0f;
float voltageV    = 0.0f;
float currentA    = 0.0f;
float powerW      = 0.0f;

bool vFilterInit  = false;
bool iFilterInit  = false;


// ============================================================
// OBJECTS
// ============================================================

AsyncWebServer server(80);
AsyncWebSocket  ws("/ws");
WiFiManager     wifiManager;


// ============================================================
// STATE
// ============================================================

bool     serverStarted = false;
bool     lastCalBtn    = HIGH;
uint32_t calPressAt    = 0;
uint32_t lastSampleAt  = 0;
uint32_t lastSendAt    = 0;
uint32_t lastSerialAt  = 0;

volatile bool  resetWifiReq = false;
volatile bool  zeroReq      = false;
volatile bool  calReq       = false;
volatile float calRefA      = 0.0f;
volatile bool  resetCalReq  = false;


// ============================================================
// NVS
// ============================================================

static void nvsLoad() {
    prefs.begin(NVS_NS, true);
    shuntOhms   = prefs.getFloat(NVS_SHUNT, SHUNT_DEFAULT);
    zeroOffsetA = prefs.getFloat(NVS_ZERO,  0.0f);
    prefs.end();
    Serial.printf("NVS SHUNT:  %.5f Ohm\n", shuntOhms);
    Serial.printf("NVS ZERO:   %.6f A\n",   zeroOffsetA);
}

static void nvsSaveShunt() {
    prefs.begin(NVS_NS, false);
    prefs.putFloat(NVS_SHUNT, shuntOhms);
    prefs.end();
    Serial.printf("NVS SAVED SHUNT: %.5f Ohm\n", shuntOhms);
}

static void nvsSaveZero() {
    prefs.begin(NVS_NS, false);
    prefs.putFloat(NVS_ZERO, zeroOffsetA);
    prefs.end();
    Serial.printf("NVS SAVED ZERO: %.6f A\n", zeroOffsetA);
}

static void nvsReset() {
    prefs.begin(NVS_NS, false);
    prefs.clear();
    prefs.end();
    shuntOhms   = SHUNT_DEFAULT;
    zeroOffsetA = 0.0f;
    iFilterInit = false;
    Serial.println("NVS RESET — defaults restored");
}


// ============================================================
// WIFI LED
// ============================================================

static void updateWifiLED() {
    digitalWrite(LED_PIN,
        WiFi.status() == WL_CONNECTED ? HIGH : LOW);
}


// ============================================================
// SHUNT CALIBRATION
// ============================================================

static void calibrateShunt(float refA) {

    if (!inaReady) {
        ws.textAll("{\"event\":\"error\",\"msg\":\"INA219 not ready\"}");
        return;
    }
    if (refA < 0.010f) {
        ws.textAll("{\"event\":\"error\",\"msg\":\"ref_a < 10mA\"}");
        return;
    }

    float sum = 0.0f;
    for (uint8_t i = 0; i < 50; i++) {
        sum += ina219.getShuntVoltage_mV();
        delay(5);
    }
    const float avgShuntV = (sum / 50.0f) / 1000.0f;

    if (avgShuntV < 0.0001f) {
        ws.textAll("{\"event\":\"error\",\"msg\":\"shunt voltage too low\"}");
        return;
    }

    const float newShunt = avgShuntV / refA;
    if (newShunt < 0.001f || newShunt > 1.0f) {
        Serial.printf("CAL FAILED: %.5f Ohm out of range\n", newShunt);
        ws.textAll("{\"event\":\"error\",\"msg\":\"result out of range\"}");
        return;
    }

    shuntOhms   = newShunt;
    iFilterInit = false;
    nvsSaveShunt();

    Serial.println("================================");
    Serial.println("SHUNT CAL COMPLETE");
    Serial.printf( "REF:     %.4f A\n",   refA);
    Serial.printf( "SHUNT V: %.6f V\n",   avgShuntV);
    Serial.printf( "SHUNT R: %.5f Ohm\n", shuntOhms);
    Serial.println("================================");

    JsonDocument doc;
    doc["event"]      = "calibrated";
    doc["shunt_ohms"] = shuntOhms;
    doc["ref_a"]      = refA;
    doc["shunt_mv"]   = avgShuntV * 1000.0f;
    String out; serializeJson(doc, out);
    ws.textAll(out);
}


// ============================================================
// ZERO CALIBRATION
// ============================================================

static void zeroCalibration() {

    if (!inaReady) {
        Serial.println("ZERO FAILED: INA219 NOT READY");
        return;
    }

    Serial.println("================================");
    Serial.println("ZERO CALIBRATION");
    Serial.println("================================");

    float sum = 0.0f;
    for (uint16_t i = 0; i < 200; i++) {
        sum += (ina219.getShuntVoltage_mV() / 1000.0f) / shuntOhms;
        delay(5);
    }

    zeroOffsetA = sum / 200.0f;
    iFilterInit = false;
    currentA    = 0.0f;
    powerW      = 0.0f;
    nvsSaveZero();

    Serial.printf("ZERO OFFSET: %.6f A\n", zeroOffsetA);
    Serial.println("ZERO COMPLETE");
    Serial.println("================================");

    JsonDocument doc;
    doc["event"]       = "zeroed";
    doc["zero_offset"] = zeroOffsetA;
    String out; serializeJson(doc, out);
    ws.textAll(out);
}


// ============================================================
// AUTO ZERO ON BOOT
// reads voltage before warm-up
// if no load detected → zero automatically
// if load connected → use saved NVS zero
// ============================================================

static void autoZeroOnBoot() {

    if (!inaReady) return;

    // quick voltage check — 5 raw reads
    float bootV = 0.0f;
    for (int i = 0; i < 5; i++) {
        bootV += ina219.getBusVoltage_V();
        delay(50);
    }
    bootV /= 5.0f;

    if (bootV < MIN_VOLTAGE_V) {

        // no load — safe to auto zero
        Serial.println("BOOT: no load → auto zero");
        zeroCalibration();

    } else {

        // load connected — use NVS value
        Serial.printf(
            "BOOT: load detected (%.3fV) → NVS zero %.6fA\n",
            bootV, zeroOffsetA
        );
    }
}


// ============================================================
// UPDATE MEASUREMENTS
// ============================================================

static void updateMeasurements() {

    if (!inaReady) return;

    rawBusV    = ina219.getBusVoltage_V();
    rawShuntmV = ina219.getShuntVoltage_mV();
    rawInputV  = rawBusV + (rawShuntmV / 1000.0f);

    rawCurrentA = (rawShuntmV / 1000.0f) / shuntOhms;

    const float correctedA = fmaxf(rawCurrentA - zeroOffsetA, 0.0f);

    // voltage EMA
    if (rawInputV < MIN_VOLTAGE_V) {
        voltageV    = 0.0f;
        vFilterInit = false;
    } else if (!vFilterInit) {
        voltageV    = rawInputV;
        vFilterInit = true;
    } else {
        voltageV += V_ALPHA * (rawInputV - voltageV);
    }

    // current EMA
    if (rawInputV < MIN_VOLTAGE_V) {
        currentA    = 0.0f;
        powerW      = 0.0f;
        iFilterInit = false;
    } else if (!iFilterInit) {
        currentA    = correctedA;
        iFilterInit = true;
    } else {
        currentA += I_ALPHA * (correctedA - currentA);
    }

    powerW = voltageV * currentA;
}


// ============================================================
// TELEMETRY
// ============================================================

static void sendTelemetry() {

    JsonDocument doc;
    doc["v"]          = voltageV;
    doc["i"]          = currentA;
    doc["p"]          = powerW;
    doc["raw_i"]      = rawCurrentA;
    doc["bus_v"]      = rawBusV;
    doc["shunt_mv"]   = rawShuntmV;
    doc["zero_a"]     = zeroOffsetA;
    doc["shunt_ohms"] = shuntOhms;
    doc["ov"]         = (voltageV > MAX_VOLTAGE_V);
    doc["oc"]         = (currentA > MAX_CURRENT_A);
    doc["ts"]         = millis();
    String out; serializeJson(doc, out);
    ws.textAll(out);
}


// ============================================================
// WEBSOCKET MESSAGE
// ============================================================

static void handleWsMessage(void *arg, uint8_t *data, size_t len) {

    if (!arg || !data || !len) return;
    AwsFrameInfo *info = (AwsFrameInfo*)arg;
    if (!info->final || info->index != 0 ||
        info->len != len || info->opcode != WS_TEXT) return;

    JsonDocument doc;
    if (deserializeJson(doc, data, len)) return;

    const char *cmd = doc["cmd"] | "";

    if      (strcmp(cmd, "zero")      == 0) { zeroReq = true; }
    else if (strcmp(cmd, "reset_cal") == 0) { resetCalReq = true; }
    else if (strcmp(cmd, "ping")      == 0) { ws.textAll("{\"event\":\"pong\"}"); }
    else if (strcmp(cmd, "calibrate") == 0) {
        const float ref = doc["ref_a"] | 0.0f;
        if (ref >= 0.010f) { calRefA = ref; calReq = true; }
        else ws.textAll("{\"event\":\"error\",\"msg\":\"ref_a < 10mA\"}");
    }
}


// ============================================================
// WEBSOCKET EVENT
// ============================================================

static void onWsEvent(
    AsyncWebSocket *s, AsyncWebSocketClient *client,
    AwsEventType type, void *arg, uint8_t *data, size_t len)
{
    if (type == WS_EVT_CONNECT) {
        Serial.printf("WS #%lu from %s\n",
            client->id(),
            client->remoteIP().toString().c_str());
        sendTelemetry();
    } else if (type == WS_EVT_DATA) {
        handleWsMessage(arg, data, len);
    }
}


// ============================================================
// WEB SERVER
// ============================================================

static void startWebServer() {

    if (serverStarted) return;

    ws.onEvent(onWsEvent);
    server.addHandler(&ws);

    server.on("/", HTTP_GET, [](AsyncWebServerRequest *r) {
        r->send(200, "text/plain", "BENCH PSU MONITOR V10.1");
    });

    server.on("/status", HTTP_GET, [](AsyncWebServerRequest *r) {
        JsonDocument doc;
        doc["ip"]         = WiFi.localIP().toString();
        doc["v"]          = voltageV;
        doc["i"]          = currentA;
        doc["p"]          = powerW;
        doc["raw_i"]      = rawCurrentA;
        doc["shunt_mv"]   = rawShuntmV;
        doc["bus_v"]      = rawBusV;
        doc["zero_a"]     = zeroOffsetA;
        doc["shunt_ohms"] = shuntOhms;
        doc["ov"]         = (voltageV > MAX_VOLTAGE_V);
        doc["oc"]         = (currentA > MAX_CURRENT_A);
        String out; serializeJson(doc, out);
        r->send(200, "application/json", out);
    });

    server.on("/zero", HTTP_GET, [](AsyncWebServerRequest *r) {
        zeroReq = true;
        r->send(200, "text/plain",
            "Zero queued — disconnect load first.");
    });

    server.on("/calibrate", HTTP_GET, [](AsyncWebServerRequest *r) {
        if (!r->hasParam("ref")) {
            r->send(400, "text/plain",
                "Usage: /calibrate?ref=<amps>");
            return;
        }
        const float ref = r->getParam("ref")->value().toFloat();
        if (ref < 0.010f) {
            r->send(400, "text/plain", "ref must be >= 0.010 A");
            return;
        }
        calRefA = ref; calReq = true;
        char buf[128];
        snprintf(buf, sizeof(buf),
            "Calibration queued.\nref = %.4f A\ncurrent shunt = %.5f Ohm",
            ref, shuntOhms);
        r->send(200, "text/plain", buf);
    });

    server.on("/reset-cal", HTTP_GET, [](AsyncWebServerRequest *r) {
        resetCalReq = true;
        r->send(200, "text/plain", "Cal reset queued.");
    });

    server.on("/resetwifi", HTTP_GET, [](AsyncWebServerRequest *r) {
        r->send(200, "text/plain", "WiFi reset. Restarting...");
        resetWifiReq = true;
    });

    server.begin();
    serverStarted = true;

    const String ip = WiFi.localIP().toString();
    Serial.printf("HTTP:      http://%s/\n",             ip.c_str());
    Serial.printf("STATUS:    http://%s/status\n",       ip.c_str());
    Serial.printf("CALIBRATE: http://%s/calibrate?ref=\n",ip.c_str());
    Serial.printf("ZERO:      http://%s/zero\n",         ip.c_str());
    Serial.printf("RESET-CAL: http://%s/reset-cal\n",    ip.c_str());
    Serial.printf("WEBSOCKET: ws://%s/ws\n",             ip.c_str());
}


// ============================================================
// BUTTON — BOOT hold 2s = zero
// ============================================================

static void checkButton() {
    const bool now = digitalRead(CAL_PIN);
    if (now == LOW  && lastCalBtn == HIGH) calPressAt = millis();
    if (now == HIGH && lastCalBtn == LOW)
        if (millis() - calPressAt >= 2000) zeroReq = true;
    lastCalBtn = now;
}


// ============================================================
// WATCHDOG — silent
// ============================================================

static void startWatchdog() {
#if ESP_IDF_VERSION_MAJOR >= 5
    esp_task_wdt_config_t cfg = {};
    cfg.timeout_ms     = 10000;
    cfg.idle_core_mask = (1U << portNUM_PROCESSORS) - 1U;
    cfg.trigger_panic  = true;
    esp_task_wdt_init(&cfg);
#else
    esp_task_wdt_init(10, true);
#endif
    esp_task_wdt_add(NULL);
}


// ============================================================
// SETUP
// ============================================================

void setup() {

    Serial.begin(115200);
    delay(500);

    Serial.println();
    Serial.println("================================");
    Serial.println("  BENCH PSU MONITOR V10.1");
    Serial.println("  INA219 + R010 + 100kΩ PD");
    Serial.println("================================");

    pinMode(LED_PIN, OUTPUT);
    digitalWrite(LED_PIN, LOW);
    pinMode(CAL_PIN, INPUT_PULLUP);

    Wire.begin(SDA_PIN, SCL_PIN);
    Wire.setClock(400000);

    inaReady = ina219.begin();
    if (inaReady) {
        ina219.setCalibration_32V_2A();
        configureINA219();
        Serial.println("INA219 OK");
    } else {
        Serial.println("INA219 NOT FOUND");
    }

    // load NVS first — autoZero needs zeroOffsetA + shuntOhms
    nvsLoad();

    Serial.printf("SHUNT:    %.5f Ohm\n", shuntOhms);
    Serial.printf("ZERO:     %.6f A\n",   zeroOffsetA);
    Serial.printf("MIN VOLT: %.1f V\n",   MIN_VOLTAGE_V);
    Serial.println("================================");

    // auto zero if no load at boot
    autoZeroOnBoot();

    // warm-up reads
    for (int i = 0; i < 15; i++) {
        updateMeasurements();
        delay(150);
    }

    wifiManager.setConnectTimeout(15);
    wifiManager.setConfigPortalTimeout(180);
    Serial.println("WIFI CONNECTING...");

    if (wifiManager.autoConnect("PSU-MONITOR-SETUP")) {
        Serial.printf("WIFI OK: %s\n",
            WiFi.localIP().toString().c_str());
        WiFi.setSleep(false);
        digitalWrite(LED_PIN, HIGH);
    } else {
        Serial.println("WIFI FAILED");
    }

    startWebServer();
    startWatchdog();

    Serial.println();
    Serial.println("================================");
    Serial.println("         READY");
    Serial.println("================================");
    Serial.println("BOOT 2s        → ZERO");
    Serial.println("/zero          → ZERO");
    Serial.println("/calibrate?ref → SHUNT CAL");
    Serial.println("/reset-cal     → DEFAULTS");
    Serial.println("/status        → JSON");
    Serial.println("/resetwifi     → RESET WIFI");
    Serial.println("WS {cmd:calibrate,ref_a:1.0}");
    Serial.println("WS {cmd:zero}");
    Serial.println("WS {cmd:reset_cal}");
    Serial.println("================================");
}


// ============================================================
// LOOP
// ============================================================

void loop() {

    esp_task_wdt_reset();
    updateWifiLED();

    if (resetWifiReq) {
        resetWifiReq = false;
        wifiManager.resetSettings();
        delay(500);
        ESP.restart();
    }

    if (resetCalReq) {
        resetCalReq = false;
        nvsReset();
        iFilterInit = false;
        JsonDocument doc;
        doc["event"]      = "cal_reset";
        doc["shunt_ohms"] = shuntOhms;
        doc["zero_a"]     = zeroOffsetA;
        String out; serializeJson(doc, out);
        ws.textAll(out);
        Serial.println("CAL RESET TO DEFAULTS");
    }

    if (calReq)  { calReq  = false; calibrateShunt(calRefA); }
    if (zeroReq) { zeroReq = false; zeroCalibration(); }

    checkButton();

    const uint32_t now = millis();

    if (now - lastSampleAt >= SAMPLE_MS) {
        lastSampleAt = now;
        updateMeasurements();
    }

    if (now - lastSendAt >= SEND_MS) {
        lastSendAt = now;
        if (serverStarted) {
            ws.cleanupClients();
            sendTelemetry();
        }
    }

    if (now - lastSerialAt >= SERIAL_MS) {
        lastSerialAt = now;
        Serial.println();
        Serial.println("===== LIVE =====");
        Serial.printf("V:    %.3f V\n",   voltageV);
        Serial.printf("I:    %.4f A\n",   currentA);
        Serial.printf("P:    %.3f W\n",   powerW);
        Serial.printf("RAW:  %.4f A\n",   rawCurrentA);
        Serial.printf("SHmV: %.3f mV\n",  rawShuntmV);
        Serial.printf("ZERO: %.6f A\n",   zeroOffsetA);
        Serial.printf("R:    %.5f Ohm\n", shuntOhms);
        Serial.printf("WIFI: %s\n",
            WiFi.status() == WL_CONNECTED ? "OK" : "DOWN");
        if (voltageV > MAX_VOLTAGE_V) Serial.println("!! OV !!");
        if (currentA > MAX_CURRENT_A) Serial.println("!! OC !!");
        Serial.println("================");
    }

    delay(2);
}