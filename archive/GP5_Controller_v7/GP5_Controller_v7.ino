/*
 * GP-5 MIDI Controller - v7
 * ESP32-S3-Touch-AMOLED-2.06
 * 
 * FIX: Format BLE MIDI correct (2 bytes header, pas 4)
 * FIX: Utilise Program Change standard (pas SysEx)
 */

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include "Arduino_GFX_Library.h"
#include "pin_config.h"
#include "TouchDrvFT6X36.hpp"
#include "XPowersLib.h"
#include <BLEDevice.h>
#include <BLEClient.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>

// =============================================================================
// CONFIG
// =============================================================================

#define GP5_MAC_ADDRESS "c7:4f:83:98:b5:c6"

#define PATCH_ZONE_1    50
#define PATCH_ZONE_2    51
#define PATCH_ZONE_3    52
#define MIDI_CHANNEL    0

static BLEUUID MIDI_SERVICE_UUID("03b80e5a-ede8-4b33-a751-6ce34ec4c700");
static BLEUUID MIDI_CHAR_UUID("7772e5db-3868-4112-a1a9-f2669d106bf3");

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

// BLE
BLEClient* pClient = nullptr;
BLERemoteCharacteristic* pMidiChar = nullptr;
BLEScan* pBLEScan = nullptr;
BLEAdvertisedDevice* pTargetDevice = nullptr;

// État
enum State { ST_IDLE, ST_SCANNING, ST_FOUND, ST_CONNECTING, ST_CONNECTED, ST_DISCOVERING, ST_READY };
State state = ST_IDLE;
unsigned long stateTime = 0;

// Tap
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
// BLE CALLBACKS
// =============================================================================

class ScanCB : public BLEAdvertisedDeviceCallbacks {
    void onResult(BLEAdvertisedDevice dev) {
        String addr = dev.getAddress().toString().c_str();
        addr.toLowerCase();
        String target = GP5_MAC_ADDRESS;
        target.toLowerCase();
        
        if (addr == target) {
            Serial.println("GP-5 found!");
            BLEDevice::getScan()->stop();
            
            if (pTargetDevice) delete pTargetDevice;
            pTargetDevice = new BLEAdvertisedDevice(dev);
            
            state = ST_FOUND;
            stateTime = millis();
        }
    }
};

class ClientCB : public BLEClientCallbacks {
    void onConnect(BLEClient* c) {
        Serial.println("onConnect!");
        state = ST_CONNECTED;
        stateTime = millis();
    }
    void onDisconnect(BLEClient* c) {
        Serial.println("onDisconnect!");
        state = ST_IDLE;
        pMidiChar = nullptr;
        stateTime = millis();
    }
};

// =============================================================================
// BLE FUNCTIONS
// =============================================================================

void initBLE() {
    Serial.println("BLE init...");
    BLEDevice::init("GP5Ctrl");
    
    pBLEScan = BLEDevice::getScan();
    pBLEScan->setAdvertisedDeviceCallbacks(new ScanCB());
    pBLEScan->setActiveScan(true);
    pBLEScan->setInterval(100);
    pBLEScan->setWindow(99);
    
    Serial.println("BLE ready");
}

void startScan() {
    Serial.println("Scan start...");
    state = ST_SCANNING;
    stateTime = millis();
    updateDisplay();
    pBLEScan->start(5, false);
}

void doConnect() {
    if (!pTargetDevice) {
        Serial.println("No target!");
        state = ST_IDLE;
        return;
    }
    
    Serial.println("Creating client...");
    state = ST_CONNECTING;
    stateTime = millis();
    updateDisplay();
    
    pClient = BLEDevice::createClient();
    pClient->setClientCallbacks(new ClientCB());
    
    Serial.println("Connecting...");
    
    BLEAddress addr = pTargetDevice->getAddress();
    if (pClient->connect(addr, BLE_ADDR_TYPE_RANDOM)) {
        Serial.println("Connect OK!");
    } else {
        Serial.println("Connect FAIL!");
        state = ST_IDLE;
        stateTime = millis();
    }
}

void doDiscovery() {
    Serial.println("Discovery...");
    state = ST_DISCOVERING;
    stateTime = millis();
    
    if (!pClient || !pClient->isConnected()) {
        Serial.println("Not connected!");
        state = ST_IDLE;
        return;
    }
    
    BLERemoteService* svc = pClient->getService(MIDI_SERVICE_UUID);
    if (!svc) {
        Serial.println("No MIDI service!");
        pClient->disconnect();
        state = ST_IDLE;
        return;
    }
    Serial.println("Service found");
    
    pMidiChar = svc->getCharacteristic(MIDI_CHAR_UUID);
    if (!pMidiChar) {
        Serial.println("No MIDI char!");
        pClient->disconnect();
        state = ST_IDLE;
        return;
    }
    Serial.println("Char found");
    
    Serial.println("=== GP-5 READY ===");
    state = ST_READY;
    stateTime = millis();
    updateDisplay();
}

// =============================================================================
// MIDI SEND - FORMAT BLE MIDI CORRECT
// =============================================================================

// BLE MIDI format: [header] [timestamp] [midi_message...]
// header = 0x80 (timestamp high, bit7=1)
// timestamp = 0x80 (timestamp low, bit7=1)
// Pour les messages courts: header + timestamp + message

void sendProgramChange(uint8_t channel, uint8_t program) {
    if (state != ST_READY || !pMidiChar) {
        Serial.println("Not ready!");
        return;
    }
    
    // Format BLE MIDI pour Program Change (2 bytes MIDI)
    // [0x80] [0x80] [0xC0|channel] [program]
    uint8_t pkt[4] = {
        0x80,                           // Header (timestamp high)
        0x80,                           // Timestamp low
        (uint8_t)(0xC0 | (channel & 0x0F)),  // Program Change status
        (uint8_t)(program & 0x7F)       // Program number
    };
    
    Serial.printf("TX PC: ");
    for (int i = 0; i < 4; i++) Serial.printf("%02X ", pkt[i]);
    Serial.println();
    
    pMidiChar->writeValue(pkt, 4, false);
    delay(30);
}

void sendControlChange(uint8_t channel, uint8_t cc, uint8_t value) {
    if (state != ST_READY || !pMidiChar) {
        Serial.println("Not ready!");
        return;
    }
    
    // Format BLE MIDI pour Control Change (3 bytes MIDI)
    // [0x80] [0x80] [0xB0|channel] [cc] [value]
    uint8_t pkt[5] = {
        0x80,                           // Header
        0x80,                           // Timestamp
        (uint8_t)(0xB0 | (channel & 0x0F)),  // Control Change status
        (uint8_t)(cc & 0x7F),           // Controller number
        (uint8_t)(value & 0x7F)         // Value
    };
    
    Serial.printf("TX CC: ");
    for (int i = 0; i < 5; i++) Serial.printf("%02X ", pkt[i]);
    Serial.println();
    
    pMidiChar->writeValue(pkt, 5, false);
    delay(30);
}

void sendPreset(int p) {
    Serial.printf("Preset %d\n", p);
    sendProgramChange(MIDI_CHANNEL, p);
    currentPreset = p;
}

void sendTapTempo() {
    // CC#64 value 127 pour tap tempo (comme dans le screenshot MIDI Scope)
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
                updateDisplay();
            }
        }
    }
    
    activeZone = 3;
    activeZoneTime = now;
    drawZone(3, true);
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
    if (state == ST_READY) { txt = "GP-5 OK"; col = STATUS_OK; }
    else if (state == ST_SCANNING) { txt = "Scanning..."; col = STATUS_WAIT; }
    else if (state == ST_CONNECTING || state == ST_CONNECTED || state == ST_DISCOVERING) { txt = "Connecting..."; col = STATUS_WAIT; }
    else { txt = "Idle"; col = STATUS_WAIT; }
    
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
    Serial.println("\n=== GP-5 v7 ===");
    
    WiFi.mode(WIFI_OFF);
    Wire.begin(IIC_SDA, IIC_SCL);
    
    initDisplay();
    pmuOK = pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
    initTouch();
    updateDisplay();
    
    initBLE();
    delay(200);
    startScan();
}

void loop() {
    unsigned long now = millis();
    
    switch(state) {
        case ST_IDLE:
            if (now - stateTime > 3000) {
                startScan();
            }
            break;
            
        case ST_SCANNING:
            if (now - stateTime > 6000) {
                Serial.println("Scan timeout");
                state = ST_IDLE;
                stateTime = now;
            }
            break;
            
        case ST_FOUND:
            if (now - stateTime > 500) {
                doConnect();
            }
            break;
            
        case ST_CONNECTING:
            if (now - stateTime > 10000) {
                Serial.println("Connect timeout");
                state = ST_IDLE;
                stateTime = now;
            }
            break;
            
        case ST_CONNECTED:
            if (now - stateTime > 1000) {
                doDiscovery();
            }
            break;
            
        case ST_DISCOVERING:
            if (now - stateTime > 10000) {
                Serial.println("Discovery timeout");
                if (pClient) pClient->disconnect();
                state = ST_IDLE;
                stateTime = now;
            }
            break;
            
        case ST_READY:
            if (pClient && !pClient->isConnected()) {
                Serial.println("Connection lost");
                state = ST_IDLE;
                stateTime = now;
                pMidiChar = nullptr;
                updateDisplay();
            }
            break;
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
