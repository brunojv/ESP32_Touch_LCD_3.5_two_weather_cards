#include <WiFi.h>
#include <PubSubClient.h>
#include <Arduino_GFX_Library.h>
#include "TCA9554.h"
#include <Wire.h>
#include <ArduinoJson.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#include "secrets.h"

// ==================================================
// MQTT/WIF CONFIGURATION
// ==================================================

// Imported from from header 

// ==================================================
// DISPLAY CONFIGURATION
// WAVESHARE ESP32-TOUCH-LCD-3.5
// ==================================================

#define GFX_BL 25

TCA9554 TCA(0x20);

Arduino_DataBus *bus = new Arduino_ESP32SPI(
    27,  // DC
    5,   // CS
    18,  // SCK
    23,  // MOSI
    19   // MISO
);

Arduino_GFX *gfx = new Arduino_ST7796(
    bus,
    GFX_NOT_DEFINED,
    0,
    true
);

// ==================================================
// WIFI AND MQTT CLIENTS
// Only the communication task accesses these.
// ==================================================

WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

// ==================================================
// SHARED WEATHER DATA
// ==================================================

struct WeatherData {
    float temperature = 0.0;
    float humidity = 0.0;
    float pressure = 0.0;

    bool hasTemperature = false;
    bool hasHumidity = false;
    bool hasPressure = false;

    bool wifiConnected = false;
    bool mqttConnected = false;

    bool dirtyTemperature = false;
    bool dirtyHumidity = false;
    bool dirtyPressure = false;
    bool dirtyStatus = true;
};

WeatherData weather;
portMUX_TYPE weatherMux = portMUX_INITIALIZER_UNLOCKED;

// ==================================================
// CONNECTION MANAGEMENT - CORE 0
// ==================================================

unsigned long lastWiFiAttempt = 0;
unsigned long lastMQTTAttempt = 0;
const unsigned long RECONNECT_INTERVAL = 5000;

// ==================================================
// COLOURS (RGB565)
// ==================================================

#define BG_COLOR       0x0861  // deep navy
#define PANEL_COLOR    0x18E3  // dark blue-grey
#define PANEL_EDGE     0x2965
#define WHITE_COLOR    0xFFFF
#define MUTED_COLOR    0x9CF3
#define TEMP_COLOR     0xFD20  // warm amber
#define HUM_COLOR      0x07FF  // cyan
#define PRESS_COLOR    0x5FE0  // green
#define OFF_COLOR      0xF986  // soft red
#define HEADER_COLOR   0xFFFF

// ==================================================
// DISPLAY GEOMETRY - LANDSCAPE 480 x 320
// ==================================================

const int SCREEN_W = 480;
const int SCREEN_H = 320;

const int CARD_Y = 88;
const int CARD_W = 220;
const int CARD_H = 165;

const int X_TEMP = 12;
const int X_HUM = 248;

// ==================================================
// FUNCTION DECLARATIONS
// ==================================================

void initDisplay();
void communicationTask(void* parameter);
void connectWiFi();
void connectMQTT();
bool parsePressure(const char* message, float &value);
void mqttCallback(char* topic, byte* payload, unsigned int length);

void drawDashboard();
void drawWeatherCard(int x, const char* title, const char* unit, uint16_t accent, uint8_t iconType);
void drawThermometerIcon(int x, int y, uint16_t color);
void drawDropIcon(int x, int y, uint16_t color);
void drawGaugeIcon(int x, int y, uint16_t color);
void drawValue(int x, const char* value, uint16_t color);
void drawStatus(bool wifi, bool mqttConnected);
void updateDisplay();

// ==================================================
// DISPLAY INITIALIZATION
// ==================================================

void initDisplay() {
    Wire.begin(21, 22);

    TCA.begin();
    TCA.pinMode1(0, OUTPUT);

    TCA.write1(0, HIGH);
    delay(10);
    TCA.write1(0, LOW);
    delay(10);
    TCA.write1(0, HIGH);
    delay(200);

    if (!gfx->begin()) {
        Serial.println("Display initialization failed!");
        while (true) {
            delay(1000);
        }
    }

    gfx->setRotation(1);

    Serial.printf(
        "Display resolution: %d x %d\n",
        gfx->width(),
        gfx->height()
    );

    pinMode(GFX_BL, OUTPUT);
    digitalWrite(GFX_BL, HIGH);
    gfx->fillScreen(BG_COLOR);

    Serial.println("Display initialized.");
}

// ==================================================
// WIFI CONNECTION - CORE 0 ONLY
// ==================================================

void connectWiFi() {
    if (WiFi.status() == WL_CONNECTED) return;

    unsigned long now = millis();
    if (now - lastWiFiAttempt < RECONNECT_INTERVAL) return;

    lastWiFiAttempt = now;
    Serial.println("Connecting to WiFi...");
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

// ==================================================
// PARSE NUMERIC PRESSURE TOPIC - CORE 0 ONLY
// ==================================================

bool parsePressure(const char* message, float &value) {
    char* endPointer;
    value = strtof(message, &endPointer);

    if (endPointer == message) return false;

    while (*endPointer == ' ' || *endPointer == '\t' ||
           *endPointer == '\r' || *endPointer == '\n') {
        endPointer++;
    }

    return (*endPointer == '\0') && isfinite(value);
}

// ==================================================
// MQTT CALLBACK - CORE 0 ONLY
// Keep the existing topic names and JSON field names.
// ==================================================

void mqttCallback(char* topic, byte* payload, unsigned int length) {
    char message[256];

    if (length == 0 || length >= sizeof(message)) {
        Serial.println("MQTT payload too large.");
        return;
    }

    memcpy(message, payload, length);
    message[length] = '\0';

    Serial.println();
    Serial.println("MQTT MESSAGE RECEIVED");
    Serial.print("Topic: ");
    Serial.println(topic);
    Serial.print("Payload: ");
    Serial.println(message);

    // Node 1: JSON temperature and humidity
    if (strcmp(topic, TOPIC_WEATHER) == 0) {
        StaticJsonDocument<256> doc;
        DeserializationError error = deserializeJson(doc, message);

        if (error) {
            Serial.print("JSON parsing failed: ");
            Serial.println(error.c_str());
            return;
        }

        float temp = doc["outside_temperature"] | NAN;
        float hum  = doc["outside_humidity"] | NAN;

        portENTER_CRITICAL(&weatherMux);

        if (isfinite(temp)) {
            weather.temperature = temp;
            weather.hasTemperature = true;
            weather.dirtyTemperature = true;
        }

        if (isfinite(hum)) {
            weather.humidity = hum;
            weather.hasHumidity = true;
            weather.dirtyHumidity = true;
        }

        portEXIT_CRITICAL(&weatherMux);

        if (isfinite(temp)) Serial.printf("Temperature: %.2f C\n", temp);
        else Serial.println("Temperature field missing or invalid.");

        if (isfinite(hum)) Serial.printf("Humidity: %.2f %%\n", hum);
        else Serial.println("Humidity field missing or invalid.");
    }

    // Node 2: numeric string (retained exactly as in the working sketch)
    else if (strcmp(topic, TOPIC_PRESSURE) == 0) {
        float value;

        if (parsePressure(message, value)) {
            portENTER_CRITICAL(&weatherMux);
            weather.pressure = value;
            weather.hasPressure = true;
            weather.dirtyPressure = true;
            portEXIT_CRITICAL(&weatherMux);

            Serial.printf("Pressure topic value: %.2f\n", value);
        } else {
            Serial.println("Invalid pressure string.");
        }
    }
}

// ==================================================
// MQTT CONNECTION - CORE 0 ONLY
// ==================================================

void connectMQTT() {
    if (WiFi.status() != WL_CONNECTED) return;
    if (mqtt.connected()) return;

    unsigned long now = millis();
    if (now - lastMQTTAttempt < RECONNECT_INTERVAL) return;

    lastMQTTAttempt = now;
    Serial.println("Connecting to MQTT broker...");

    String clientID = "WeatherDisplay-";
    clientID += String((uint32_t)ESP.getEfuseMac(), HEX);

    bool connected = false;

    if (strlen(MQTT_USER) > 0) {
        connected = mqtt.connect(
            clientID.c_str(),
            MQTT_USER,
            MQTT_PASSWORD
        );
    } else {
        connected = mqtt.connect(clientID.c_str());
    }

    if (connected) {
        Serial.println("MQTT connected!");
        mqtt.subscribe(TOPIC_WEATHER);
        mqtt.subscribe(TOPIC_PRESSURE);

        Serial.println("Subscribed to:");
        Serial.println(TOPIC_WEATHER);
        Serial.println(TOPIC_PRESSURE);
    } else {
        Serial.print("MQTT connection failed: ");
        Serial.println(mqtt.state());
    }
}

// ==================================================
// COMMUNICATION TASK - CORE 0
// ==================================================

void communicationTask(void* parameter) {
    Serial.println("Communication task started on Core 0.");

    for (;;) {
        connectWiFi();
        connectMQTT();

        if (mqtt.connected()) {
            mqtt.loop();
        }

        bool wifiNow = (WiFi.status() == WL_CONNECTED);
        bool mqttNow = mqtt.connected();

        portENTER_CRITICAL(&weatherMux);

        if (weather.wifiConnected != wifiNow ||
            weather.mqttConnected != mqttNow) {
            weather.wifiConnected = wifiNow;
            weather.mqttConnected = mqttNow;
            weather.dirtyStatus = true;
        }

        portEXIT_CRITICAL(&weatherMux);

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// ==================================================
// SMALL LINE-ART ICONS
// Drawn with primitives; no extra icon library needed.
// ==================================================

void drawThermometerIcon(int x, int y, uint16_t color) {
    // Stem and bulb
    gfx->drawRoundRect(x + 5, y, 10, 25, 5, color);
    gfx->fillCircle(x + 10, y + 27, 7, color);
    gfx->drawFastVLine(x + 10, y + 7, 17, color);
    gfx->fillCircle(x + 10, y + 27, 3, PANEL_COLOR);
}

void drawDropIcon(int x, int y, uint16_t color) {
    // Stylised droplet made from a pointed top and rounded lower body.
    gfx->drawLine(x + 10, y, x + 2, y + 14, color);
    gfx->drawLine(x + 10, y, x + 18, y + 14, color);
    gfx->drawRoundRect(x + 2, y + 10, 16, 19, 8, color);
    gfx->drawPixel(x + 10, y + 1, color);
}

void drawGaugeIcon(int x, int y, uint16_t color) {
    // Semi-circular gauge.
    gfx->drawCircle(x + 12, y + 18, 12, color);
    gfx->fillRect(x, y + 19, 25, 13, PANEL_COLOR);
    gfx->drawLine(x + 12, y + 18, x + 20, y + 9, color);
    gfx->fillCircle(x + 12, y + 18, 3, color);
    gfx->drawFastHLine(x + 2, y + 18, 5, color);
    gfx->drawFastHLine(x + 17, y + 18, 5, color);
}

// ==================================================
// DRAW ONE WEATHER CARD - STATIC PART
// ==================================================

void drawWeatherCard(
    int x,
    const char* title,
    const char* unit,
    uint16_t accent,
    uint8_t iconType
) {
    gfx->fillRoundRect(x, CARD_Y, CARD_W, CARD_H, 13, PANEL_COLOR);
    gfx->drawRoundRect(x, CARD_Y, CARD_W, CARD_H, 13, PANEL_EDGE);

    // Coloured accent strip at the top of each card.
    gfx->fillRoundRect(x + 12, CARD_Y + 10, CARD_W - 24, 3, 2, accent);

    // Icon and title. Arduino_GFX's built-in font is used here.
    if (iconType == 0) drawThermometerIcon(x + 12, CARD_Y + 28, accent);
    if (iconType == 1) drawDropIcon(x + 12, CARD_Y + 27, accent);
    if (iconType == 2) drawGaugeIcon(x + 10, CARD_Y + 27, accent);

    gfx->setFont(nullptr);
    gfx->setTextSize(1);
    gfx->setTextColor(accent);
    gfx->setCursor(x + 43, CARD_Y + 42);
    gfx->print(title);

    // Unit label.
    gfx->setTextSize(1);
    gfx->setTextColor(MUTED_COLOR);
    gfx->setCursor(x + 14, CARD_Y + 146);
    gfx->print(unit);
}

// ==================================================
// DRAW THE COMPLETE STATIC DASHBOARD - ONCE
// ==================================================

void drawDashboard() {
    gfx->fillScreen(BG_COLOR);
    gfx->setFont(nullptr);

    // Header
    gfx->setTextSize(2);
    gfx->setTextColor(HEADER_COLOR);
    gfx->setCursor(15, 16);
    gfx->print("WEATHER");

    gfx->setTextColor(HUM_COLOR);
    gfx->print(" STATION");

    gfx->setTextSize(1);
    gfx->setTextColor(MUTED_COLOR);
    gfx->setCursor(15, 48);
    gfx->print("LIVE ENVIRONMENT MONITOR");

    // Header separator
    gfx->drawFastHLine(15, 68, 450, PANEL_EDGE);

    drawWeatherCard(X_TEMP, "TEMPERATURE", "DEGREES C", TEMP_COLOR, 0);
    drawWeatherCard(X_HUM, "HUMIDITY", "RELATIVE %", HUM_COLOR, 1);

    // Initial values
    drawValue(X_TEMP, "--.-", TEMP_COLOR);
    drawValue(X_HUM, "--.-", HUM_COLOR);

    drawStatus(false, false);
}

// ==================================================
// UPDATE ONE VALUE ONLY - CORE 1
// ==================================================

void drawValue(int x, const char* value, uint16_t color) {
    // Clear the larger number field without disturbing the card header.
    gfx->fillRect(x + 7, CARD_Y + 55, CARD_W - 14, 100, PANEL_COLOR);

    gfx->setFont(nullptr);
    // Size 8 is 60% larger than the previous size 5.
    gfx->setTextSize(8);
    gfx->setTextColor(color);

    // Built-in font is 6 pixels wide per character at text size 1.
    int textWidth = strlen(value) * 6 * 8;
    int textX = x + (CARD_W - textWidth) / 2;

    // Position the 64-pixel-high text within the card.
    gfx->setCursor(textX, CARD_Y + 82);
    gfx->print(value);

    gfx->setTextSize(1);
}

// ==================================================
// CONNECTION STATUS - CORE 1
// ==================================================

void drawStatus(bool wifi, bool mqttConnected) {
    gfx->fillRect(0, 265, SCREEN_W, 55, BG_COLOR);
    gfx->drawFastHLine(15, 265, 450, PANEL_EDGE);

    // Wi-Fi indicator
    uint16_t wifiColor = wifi ? PRESS_COLOR : OFF_COLOR;
    gfx->fillCircle(25, 290, 5, wifiColor);

    gfx->setFont(nullptr);
    gfx->setTextSize(1);
    gfx->setTextColor(wifiColor);
    gfx->setCursor(38, 287);
    gfx->print(wifi ? "WIFI CONNECTED" : "WIFI OFFLINE");

    // MQTT indicator
    uint16_t mqttColor = mqttConnected ? PRESS_COLOR : OFF_COLOR;
    gfx->fillCircle(270, 290, 5, mqttColor);

    gfx->setTextColor(mqttColor);
    gfx->setCursor(283, 287);
    gfx->print(mqttConnected ? "MQTT ONLINE" : "MQTT OFFLINE");
}

// ==================================================
// DISPLAY UPDATE - CORE 1 ONLY
// ==================================================

void updateDisplay() {
    WeatherData local;

    bool updateTemp;
    bool updateHum;
    bool updatePress;
    bool updateConnection;

    // Snapshot shared values and clear dirty flags atomically.
    portENTER_CRITICAL(&weatherMux);

    local = weather;

    updateTemp = weather.dirtyTemperature;
    updateHum = weather.dirtyHumidity;
    updatePress = weather.dirtyPressure;
    updateConnection = weather.dirtyStatus;

    weather.dirtyTemperature = false;
    weather.dirtyHumidity = false;
    weather.dirtyPressure = false;
    weather.dirtyStatus = false;

    portEXIT_CRITICAL(&weatherMux);

    char valueText[20];

    if (updateTemp && local.hasTemperature) {
        snprintf(valueText, sizeof(valueText), "%.1f", local.temperature);
        drawValue(X_TEMP, valueText, TEMP_COLOR);
    }

    if (updateHum && local.hasHumidity) {
        snprintf(valueText, sizeof(valueText), "%.1f", local.humidity);
        drawValue(X_HUM, valueText, HUM_COLOR);
    }

    if (updateConnection) {
        drawStatus(local.wifiConnected, local.mqttConnected);
    }
}

// ==================================================
// SETUP - ARDUINO LOOP / DISPLAY ON CORE 1
// ==================================================

void setup() {
    Serial.begin(115200);
    delay(500);

    Serial.println();
    Serial.println("==========================");
    Serial.println(" MQTT WEATHER DASHBOARD ");
    Serial.println("==========================");

    initDisplay();
    drawDashboard();

    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);

    mqtt.setServer(MQTT_SERVER, MQTT_PORT);
    mqtt.setCallback(mqttCallback);
    mqtt.setBufferSize(512);
    mqtt.setKeepAlive(30);
    mqtt.setSocketTimeout(5);

    BaseType_t taskCreated = xTaskCreatePinnedToCore(
        communicationTask,
        "CommunicationTask",
        8192,
        NULL,
        1,
        NULL,
        0
    );

    if (taskCreated != pdPASS) {
        Serial.println("ERROR: Could not create communication task!");
    } else {
        Serial.println("Communication task started on Core 0.");
    }

    Serial.println("Display task running on Core 1.");
}

// ==================================================
// MAIN LOOP - CORE 1: DISPLAY ONLY
// ==================================================

void loop() {
    updateDisplay();
    delay(10);
}
