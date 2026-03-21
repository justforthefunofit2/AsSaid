/*
 * GP-5 MIDI Controller - v5
 * ESP32-S3-Touch-AMOLED-2.06
 * 
 * Basé sur la version qui se connectait correctement
 * + découverte différée pour éviter stack overflow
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
// GP-5 SYSEX
// =============================================================================

const uint8_t SYSEX_P50[] = {0xF0,0x0E,0x09,0x00,0x01,0x00,0x00,0x00,0x06,0x01,0x01,0x04,0x03,0x03,0x02,0x00,0x00,0x00,0x00,0x00,0x00,0xF7};
const uint8_t SYSEX_P51[] = {0xF0,0x0F,0x0F,0x00,0x01,0x00,0x00,0x00,0x06,0x01,0x01,0x04,0x03,0x03,0x03,0x00,0x00,0x00,0x00,0x00,0x00,0xF7};
const uint8_t SYSEX_P52[] = {0xF0,0x09,0x0D,0x00,0x01,0x00,0x00,0x00,0x06,0x01,0x01,0x04,0x03,0x03,0x04,0x00,0x00,0x00,0x00,0x00,0x00,0xF7};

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
            
            // Copier le device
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
    
    // Créer nouveau client
    pClient = BLEDevice::createClient();
    pClient->setClientCallbacks(new ClientCB());
    
    Serial.println("Connecting...");
    
    // Connecter avec timeout
    if (pClient->connect(pTargetDevice, BLE_ADDR_TYPE_RANDOM)) {
        Serial.println("Connect OK!");
        // state sera mis à ST_CONNECTED par le callback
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
    
    // Obtenir service
    BLERemoteService* svc = pClient->getService(MIDI_SERVICE_UUID);
    if (!svc) {
        Serial.println("No MIDI service!");
        pClient->disconnect();
        state = ST_IDLE;
        return;
    }
    Serial.println("Service found");
    
    // Obtenir caractéristique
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
// MIDI SEND
// =============================================================================

void sendSysEx(const uint8_t* sysex, int len) {
    if (state != ST_READY || !pMidiChar) {
        Serial.println("Not ready!");
        return;
    }
    
    uint8_t pkt[64];
    pkt[0] = 0x80;
    pkt[1] = 0x80;
    pkt[2] = 0x80;
    pkt[3] = 0x80;
    memcpy(&pkt[4], sysex, len);
    
    Serial.print("TX: ");
    for (int i = 0; i < 4 + len; i++) Serial.printf("%02X ", pkt[i]);
    Serial.println();
    
    pMidiChar->writeValue(pkt, 4 + len, false);
    delay(50);
}

void sendPreset(int p) {
    const uint8_t* sx;
    switch(p) {
        case 50: sx = SYSEX_P50; break;
        case 51: sx = SYSEX_P51; break;
        case 52: sx = SYSEX_P52; break;
        default: return;
    }
    Serial.printf("Preset %d\n", p);
    sendSysEx(sx, 22);
    currentPreset = p;
}

void sendDelayTime(int ms) {
    if (state != ST_READY) return;
    if (ms < 20) ms = 20;
    if (ms > 1500) ms = 1500;
    
    int raw = (int)((ms - 20) / 1.95 + 696);
    uint8_t b40 = (raw >> 8) & 0xFF;
    uint8_t b37 = (raw >> 4) & 0x0F;
    uint8_t b38 = raw & 0x0F;
    
    uint8_t sx[38] = {
        0xF0, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x0E, 0x01, 0x01, 0x04, 0x08, 0x00, 0x07,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, b37, b38, 0x04, b40, 0xF7
    };
    
    uint8_t chk = 0;
    for (int i = 3; i <= 36; i++) chk ^= sx[i];
    sx[1] = (chk >> 4) & 0x0F;
    sx[2] = chk & 0x0F;
    
    currentBPM = 60000.0 / ms;
    currentDelayMs = ms;
    Serial.printf("Delay %dms (%.0f BPM)\n", ms, currentBPM);
    sendSysEx(sx, 38);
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
                sendDelayTime(avg);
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
    Serial.println("\n=== GP-5 v5 ===");
    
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
    
    // State machine - TOUT dans loop(), PAS dans callbacks
    switch(state) {
        case ST_IDLE:
            // Attendre un peu puis rescanner
            if (now - stateTime > 3000) {
                startScan();
            }
            break;
            
        case ST_SCANNING:
            // Timeout scan
            if (now - stateTime > 6000) {
                Serial.println("Scan timeout");
                state = ST_IDLE;
                stateTime = now;
            }
            break;
            
        case ST_FOUND:
            // Délai avant connexion
            if (now - stateTime > 500) {
                doConnect();
            }
            break;
            
        case ST_CONNECTED:
            // Délai avant découverte
            if (now - stateTime > 1000) {
                doDiscovery();
            }
            break;
            
        case ST_DISCOVERING:
            // Timeout discovery
            if (now - stateTime > 10000) {
                Serial.println("Discovery timeout");
                if (pClient) pClient->disconnect();
                state = ST_IDLE;
                stateTime = now;
            }
            break;
            
        case ST_READY:
            // Vérifier connexion
            if (pClient && !pClient->isConnected()) {
                Serial.println("Connection lost");
                state = ST_IDLE;
                stateTime = now;
                pMidiChar = nullptr;
                updateDisplay();
            }
            break;
    }
    
    // Reset zone
    if (activeZone >= 0 && now - activeZoneTime > 300) {
        int old = activeZone;
        activeZone = -1;
        drawZone(old, false);
    }
    
    // Battery
    if (now - lastBatteryUpdate > 10000) {
        lastBatteryUpdate = now;
        drawStatusBar();
    }
    
    handleTouch();
    delay(10);
}
