/*
 * GP-5 MIDI Controller - v8
 * ESP32-S3-Touch-AMOLED-2.06
 *
 * ARCHITECTURE CORRECTE:
 * - ESP32 = BLE MIDI SERVER (périphérique)
 * - GP-5 = BLE MIDI CLIENT (se connecte à nous)
 * - On envoie via NOTIFY, pas writeValue
 */

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include "Arduino_GFX_Library.h"
#include "pin_config.h"
#include "TouchDrvFT6X36.hpp"
#include "XPowersLib.h"
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>

// =============================================================================
// CONFIG
// =============================================================================

#define DEVICE_NAME     "GP5-MIDI-Ctrl"

#define PATCH_ZONE_1    50
#define PATCH_ZONE_2    51
#define PATCH_ZONE_3    52
#define MIDI_CHANNEL    0

// Standard BLE MIDI UUIDs
#define MIDI_SERVICE_UUID        "03b80e5a-ede8-4b33-a751-6ce34ec4c700"
#define MIDI_CHARACTERISTIC_UUID "7772e5db-3868-4112-a1a9-f2669d106bf3"

#define BG_COLOR         0x0000
#define LINE_COLOR       0x4208
#define TEXT_COLOR       0xFFFF
#define ACTIVE_COLOR     0x07E0
#define TAP_COLOR        0xF800
#define STATUS_OK        0x07E0
#define STATUS_WAIT      0xFD20

// =============================================================================
// GLOBALS
// =============================================================================

Arduino_DataBus *bus = new Arduino_ESP32QSPI(
    LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_GFX *gfx = new Arduino_CO5300(bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 22, 0, 0, 0);

TouchDrvFT6X36 touch;
int16_t touch_x, touch_y;
unsigned long lastTouchTime = 0;

XPowersPMU pmu;
bool pmuOK = false;
int batteryPercent = -1;
unsigned long lastBatteryUpdate = 0;

// BLE Server
BLEServer* pServer = nullptr;
BLECharacteristic* pMidiChar = nullptr;
bool deviceConnected = false;
bool oldDeviceConnected = false;

// Tap tempo
unsigned long tapTimes[4] = {0};
int tapCount = 0;
float currentBPM = 120.0;
int currentDelayMs = 500;
unsigned long lastTapTime = 0;

int activeZone = -1;
unsigned long activeZoneTime = 0;
int currentPreset = 50;

void updateDisplay();
void drawZone(int zone, bool active);

// =============================================================================
// BLE SERVER CALLBACKS
// =============================================================================

class ServerCallbacks : public BLEServerCallbacks {
    void onConnect(BLEServer* pServer) {
        Serial.println("=== GP-5 CONNECTED ===");
        deviceConnected = true;
    }

    void onDisconnect(BLEServer* pServer) {
        Serial.println("=== GP-5 DISCONNECTED ===");
        deviceConnected = false;
    }
};

// =============================================================================
// BLE INIT
// =============================================================================

void initBLE() {
    Serial.println("BLE Server init...");

    BLEDevice::init(DEVICE_NAME);

    // Créer le serveur
    pServer = BLEDevice::createServer();
    pServer->setCallbacks(new ServerCallbacks());

    // Créer le service MIDI
    BLEService* pService = pServer->createService(MIDI_SERVICE_UUID);

    // Créer la caractéristique MIDI
    pMidiChar = pService->createCharacteristic(
        MIDI_CHARACTERISTIC_UUID,
        BLECharacteristic::PROPERTY_READ |
        BLECharacteristic::PROPERTY_WRITE |
        BLECharacteristic::PROPERTY_WRITE_NR |
        BLECharacteristic::PROPERTY_NOTIFY
    );

    // Ajouter le descripteur pour notifications
    pMidiChar->addDescriptor(new BLE2902());

    // Démarrer le service
    pService->start();

    // Démarrer l'advertising
    BLEAdvertising* pAdvertising = BLEDevice::getAdvertising();
    pAdvertising->addServiceUUID(MIDI_SERVICE_UUID);
    pAdvertising->setScanResponse(true);
    pAdvertising->setMinPreferred(0x06);
    pAdvertising->setMinPreferred(0x12);
    pAdvertising->start();

    Serial.println("BLE Server ready - waiting for GP-5...");
    Serial.printf("Device name: %s\n", DEVICE_NAME);
}

// =============================================================================
// MIDI SEND via NOTIFY
// =============================================================================

void sendProgramChange(uint8_t channel, uint8_t program) {
    if (!deviceConnected || !pMidiChar) {
        Serial.println("Not connected!");
        return;
    }

    // Format BLE MIDI: [header] [timestamp] [status] [data]
    uint8_t pkt[4] = {
        0x80,                                // Header (timestamp high)
        0x80,                                // Timestamp low
        (uint8_t)(0xC0 | (channel & 0x0F)),  // Program Change
        (uint8_t)(program & 0x7F)            // Program number
    };

    Serial.printf("TX PC: %02X %02X %02X %02X\n", pkt[0], pkt[1], pkt[2], pkt[3]);

    pMidiChar->setValue(pkt, 4);
    pMidiChar->notify();
    delay(20);
}

void sendControlChange(uint8_t channel, uint8_t cc, uint8_t value) {
    if (!deviceConnected || !pMidiChar) {
        Serial.println("Not connected!");
        return;
    }

    // Format BLE MIDI: [header] [timestamp] [status] [cc] [value]
    uint8_t pkt[5] = {
        0x80,                                // Header
        0x80,                                // Timestamp
        (uint8_t)(0xB0 | (channel & 0x0F)),  // Control Change
        (uint8_t)(cc & 0x7F),                // CC number
        (uint8_t)(value & 0x7F)              // Value
    };

    Serial.printf("TX CC: %02X %02X %02X %02X %02X\n", pkt[0], pkt[1], pkt[2], pkt[3], pkt[4]);

    pMidiChar->setValue(pkt, 5);
    pMidiChar->notify();
    delay(20);
}

void sendPreset(int p) {
    Serial.printf("Preset %d\n", p);
    sendProgramChange(MIDI_CHANNEL, p);
    currentPreset = p;
}

void sendTapTempo() {
    Serial.println("Tap Tempo CC64");
    sendControlChange(MIDI_CHANNEL, 64, 127);
}

// =============================================================================
// TAP TEMPO
// =============================================================================

void processTap() {
    unsigned long now = millis();
    if (now - lastTapTime < 180) return;
    if (now - lastTapTime > 3000) tapCount = 0;

    lastTapTime = now;
    tapTimes[tapCount % 4] = now;
    tapCount++;
    Serial.printf("TAP %d\n", tapCount);

    // Envoyer CC64 pour chaque tap
    sendTapTempo();

    // Calculer BPM pour affichage
    if (tapCount >= 2) {
        unsigned long tot = 0;
        int n = min(tapCount - 1, 3);
        for (int i = 0; i < n; i++) {
            int a = (tapCount - 1 - i) % 4;
            int b = (tapCount - 2 - i) % 4;
            if (tapTimes[a] > tapTimes[b]) tot += tapTimes[a] - tapTimes[b];
        }
        if (n > 0 && tot > 0) {
            int avg = tot / n;
            if (avg >= 200 && avg <= 1500) {
                currentBPM = 60000.0 / avg;
                currentDelayMs = avg;
            }
        }
    }

    activeZone = 3;
    activeZoneTime = now;
    drawZone(3, true);
    drawStatusBar();
}

// =============================================================================
// DISPLAY
// =============================================================================

void initDisplay() {
    gfx->begin();
    gfx->fillScreen(BG_COLOR);
}

void drawStatusBar() {
    gfx->fillRect(0, 0, LCD_WIDTH, 50, BG_COLOR);
    gfx->setTextSize(2);

    const char* txt;
    uint16_t col;
    if (deviceConnected) {
        txt = "GP-5 OK";
        col = STATUS_OK;
    } else {
        txt = "Waiting...";
        col = STATUS_WAIT;
    }

    gfx->setTextColor(col);
    gfx->setCursor(10, 5);
    gfx->print(txt);

    if (pmuOK && pmu.isBatteryConnect()) {
        batteryPercent = pmu.getBatteryPercent();
        char s[8]; sprintf(s, "%d%%", batteryPercent);
        int16_t x1, y1; uint16_t w, h;
        gfx->getTextBounds(s, 0, 0, &x1, &y1, &w, &h);
        gfx->setCursor(LCD_WIDTH - w - 10, 5);
        gfx->print(s);
    }

    gfx->setTextColor(ACTIVE_COLOR);
    char info[24]; sprintf(info, "%.0f BPM | P%d", currentBPM, currentPreset);
    int16_t x1, y1; uint16_t w, h;
    gfx->getTextBounds(info, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((LCD_WIDTH - w) / 2, 28);
    gfx->print(info);
}

void drawZone(int z, bool act) {
    int hw = LCD_WIDTH / 2;
    int hh = (LCD_HEIGHT - 50) / 2;
    int x = (z % 2) * hw;
    int y = 50 + (z / 2) * hh;

    uint16_t bg = act ? (z == 3 ? TAP_COLOR : ACTIVE_COLOR) : BG_COLOR;
    gfx->fillRect(x + 2, y + 2, hw - 4, hh - 4, bg);
    gfx->drawRect(x, y, hw, hh, LINE_COLOR);

    gfx->setTextColor(TEXT_COLOR);
    gfx->setTextSize(4);
    const char* lbl;
    switch(z) { case 0: lbl="P50"; break; case 1: lbl="P51"; break; case 2: lbl="P52"; break; default: lbl="TAP"; }
    int16_t x1, y1; uint16_t w, h;
    gfx->getTextBounds(lbl, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor(x + (hw - w) / 2, y + (hh - h) / 2);
    gfx->print(lbl);
}

void updateDisplay() {
    gfx->fillScreen(BG_COLOR);
    drawStatusBar();
    for (int i = 0; i < 4; i++) drawZone(i, false);
}

// =============================================================================
// TOUCH
// =============================================================================

void initTouch() {
    pinMode(TP_RESET, OUTPUT);
    digitalWrite(TP_RESET, LOW); delay(10);
    digitalWrite(TP_RESET, HIGH); delay(50);
    touch.setPins(TP_RESET, TP_INT);
    touch.begin(Wire, 0x38, IIC_SDA, IIC_SCL);
}

void handleTouch() {
    if (!touch.getPoint(&touch_x, &touch_y)) return;
    unsigned long now = millis();
    if (touch_y <= 50) return;

    int hw = LCD_WIDTH / 2;
    int hh = (LCD_HEIGHT - 50) / 2;
    int col = (touch_x < hw) ? 0 : 1;
    int row = ((touch_y - 50) < hh) ? 0 : 1;
    int zone = row * 2 + col;

    if (zone != 3 && now - lastTouchTime < 250) return;
    lastTouchTime = now;

    switch(zone) {
        case 0: sendPreset(50); break;
        case 1: sendPreset(51); break;
        case 2: sendPreset(52); break;
        case 3: processTap(); return;
    }
    activeZone = zone;
    activeZoneTime = now;
    drawZone(zone, true);
    drawStatusBar();
}

// =============================================================================
// SETUP & LOOP
// =============================================================================

void setup() {
    Serial.begin(115200);
    delay(500);
    Serial.println("\n=== GP-5 v8 (SERVER) ===");

    WiFi.mode(WIFI_OFF);
    Wire.begin(IIC_SDA, IIC_SCL);

    initDisplay();
    pmuOK = pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
    initTouch();
    updateDisplay();

    initBLE();
}

void loop() {
    unsigned long now = millis();

    // Gérer reconnexion
    if (!deviceConnected && oldDeviceConnected) {
        delay(500);
        pServer->startAdvertising();
        Serial.println("Advertising restarted");
        oldDeviceConnected = deviceConnected;
        updateDisplay();
    }

    if (deviceConnected && !oldDeviceConnected) {
        oldDeviceConnected = deviceConnected;
        updateDisplay();
    }

    // Reset zone highlight
    if (activeZone >= 0 && now - activeZoneTime > 300) {
        int old = activeZone;
        activeZone = -1;
        drawZone(old, false);
    }

    // Battery update
    if (now - lastBatteryUpdate > 10000) {
        lastBatteryUpdate = now;
        drawStatusBar();
    }

    handleTouch();
    delay(10);
}
