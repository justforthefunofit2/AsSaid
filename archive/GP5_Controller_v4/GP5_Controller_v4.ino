/*
 * GP-5 MIDI Controller - v4 STACK FIX
 * ESP32-S3-Touch-AMOLED-2.06
 * 
 * Fix: Stack overflow BTU_TASK
 * - Découverte de services différée
 * - Pas d'opérations lourdes dans les callbacks
 * - Configuration BLE optimisée
 */

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include "Arduino_GFX_Library.h"
#include "pin_config.h"
#include "TouchDrvFT6X36.hpp"
#include "XPowersLib.h"

// BLE avec config personnalisée
#include <BLEDevice.h>
#include <BLEClient.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>

// =============================================================================
// CONFIGURATION
// =============================================================================

#define GP5_MAC_ADDRESS "c7:4f:83:98:b5:c6"

#define PATCH_ZONE_1    50
#define PATCH_ZONE_2    51
#define PATCH_ZONE_3    52

#define MIN_BPM         40
#define MAX_BPM         300
#define MIN_DELAY_MS    20
#define MAX_DELAY_MS    1500
#define TAP_TIMEOUT_MS  3000
#define MIN_TAP_INTERVAL_MS  180

// BLE UUIDs
static BLEUUID MIDI_SERVICE_UUID("03b80e5a-ede8-4b33-a751-6ce34ec4c700");
static BLEUUID MIDI_CHAR_UUID("7772e5db-3868-4112-a1a9-f2669d106bf3");

// Couleurs
#define BG_COLOR         0x0000
#define LINE_COLOR       0x4208
#define TEXT_COLOR       0xFFFF
#define ACTIVE_COLOR     0x07E0
#define TAP_COLOR        0xF800
#define STATUS_OK        0x07E0
#define STATUS_WAIT      0xFD20

#define TOUCH_DEBOUNCE_MS   250
#define BATTERY_UPDATE_MS   10000

// =============================================================================
// GP-5 SYSEX PRESETS (22 bytes)
// =============================================================================

const uint8_t SYSEX_P50[] = {0xF0,0x0E,0x09,0x00,0x01,0x00,0x00,0x00,0x06,0x01,0x01,0x04,0x03,0x03,0x02,0x00,0x00,0x00,0x00,0x00,0x00,0xF7};
const uint8_t SYSEX_P51[] = {0xF0,0x0F,0x0F,0x00,0x01,0x00,0x00,0x00,0x06,0x01,0x01,0x04,0x03,0x03,0x03,0x00,0x00,0x00,0x00,0x00,0x00,0xF7};
const uint8_t SYSEX_P52[] = {0xF0,0x09,0x0D,0x00,0x01,0x00,0x00,0x00,0x06,0x01,0x01,0x04,0x03,0x03,0x04,0x00,0x00,0x00,0x00,0x00,0x00,0xF7};

// =============================================================================
// OBJETS GLOBAUX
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

// BLE - pointeurs simples
BLEClient* pClient = nullptr;
BLERemoteCharacteristic* pMidiChar = nullptr;
BLEScan* pBLEScan = nullptr;
BLEAddress* pServerAddress = nullptr;

// État BLE simplifié
volatile bool bleConnected = false;
volatile bool bleDoConnect = false;
volatile bool bleDoDiscover = false;
bool bleReady = false;

// Tap Tempo
unsigned long tapTimes[4] = {0};
int tapCount = 0;
float currentBPM = 120.0;
int currentDelayMs = 500;
unsigned long lastTapTime = 0;

int activeZone = -1;
unsigned long activeZoneTime = 0;
int currentPreset = 50;

// Forward declarations
void updateDisplay();
void drawZone(int zone, bool active);

// =============================================================================
// BLE CALLBACKS - MINIMAL (pas d'opérations lourdes!)
// =============================================================================

class MyScanCallbacks : public BLEAdvertisedDeviceCallbacks {
    void onResult(BLEAdvertisedDevice advertisedDevice) {
        String addr = advertisedDevice.getAddress().toString().c_str();
        addr.toLowerCase();
        
        String target = GP5_MAC_ADDRESS;
        target.toLowerCase();
        
        if (addr == target) {
            Serial.println("GP-5 found!");
            pBLEScan->stop();
            
            // Sauvegarder l'adresse (pas de new dans callback!)
            if (pServerAddress) delete pServerAddress;
            pServerAddress = new BLEAddress(advertisedDevice.getAddress());
            
            bleDoConnect = true;  // Flag pour loop()
        }
    }
};

class MyClientCallbacks : public BLEClientCallbacks {
    void onConnect(BLEClient* pclient) {
        Serial.println("BLE: onConnect");
        bleConnected = true;
        bleDoDiscover = true;  // Flag pour loop()
    }
    
    void onDisconnect(BLEClient* pclient) {
        Serial.println("BLE: onDisconnect");
        bleConnected = false;
        bleReady = false;
        pMidiChar = nullptr;
    }
};

// =============================================================================
// BLE FUNCTIONS - Appelées depuis loop() seulement!
// =============================================================================

void startScan() {
    Serial.println("Scanning...");
    bleReady = false;
    pBLEScan->start(5, false);
}

bool connectToServer() {
    if (!pServerAddress) return false;
    
    Serial.print("Connecting to ");
    Serial.println(pServerAddress->toString().c_str());
    
    // Créer client si nécessaire
    if (!pClient) {
        pClient = BLEDevice::createClient();
        pClient->setClientCallbacks(new MyClientCallbacks());
    }
    
    // Connecter
    if (!pClient->connect(*pServerAddress)) {
        Serial.println("Connect failed");
        return false;
    }
    
    Serial.println("Connected!");
    return true;
}

bool discoverService() {
    if (!pClient || !pClient->isConnected()) {
        Serial.println("Not connected for discovery");
        return false;
    }
    
    Serial.println("Discovering service...");
    
    // Obtenir le service MIDI
    BLERemoteService* pService = pClient->getService(MIDI_SERVICE_UUID);
    if (!pService) {
        Serial.println("MIDI service not found");
        pClient->disconnect();
        return false;
    }
    
    // Obtenir la caractéristique
    pMidiChar = pService->getCharacteristic(MIDI_CHAR_UUID);
    if (!pMidiChar) {
        Serial.println("MIDI char not found");
        pClient->disconnect();
        return false;
    }
    
    Serial.println("=== GP-5 READY ===");
    bleReady = true;
    return true;
}

void initBLE() {
    Serial.println("Init BLE...");
    
    // Initialiser avec un nom court
    BLEDevice::init("GP5");
    
    // Configurer le scan
    pBLEScan = BLEDevice::getScan();
    pBLEScan->setAdvertisedDeviceCallbacks(new MyScanCallbacks());
    pBLEScan->setActiveScan(true);
    pBLEScan->setInterval(100);
    pBLEScan->setWindow(80);
    
    Serial.println("BLE init done");
}

// =============================================================================
// MIDI SEND
// =============================================================================

void sendSysEx(const uint8_t* sysex, int len) {
    if (!bleReady || !pMidiChar) {
        Serial.println("Not ready!");
        return;
    }
    
    // Buffer avec header BLE MIDI
    uint8_t packet[64];
    packet[0] = 0x80;
    packet[1] = 0x80;
    packet[2] = 0x80;
    packet[3] = 0x80;
    memcpy(&packet[4], sysex, len);
    
    Serial.print("TX: ");
    for (int i = 0; i < 4 + len; i++) {
        Serial.printf("%02X ", packet[i]);
    }
    Serial.println();
    
    pMidiChar->writeValue(packet, 4 + len, false);
    delay(50);
}

void sendPreset(int preset) {
    const uint8_t* sysex;
    switch(preset) {
        case 50: sysex = SYSEX_P50; break;
        case 51: sysex = SYSEX_P51; break;
        case 52: sysex = SYSEX_P52; break;
        default: return;
    }
    Serial.printf(">>> Preset %d\n", preset);
    sendSysEx(sysex, 22);
    currentPreset = preset;
}

void sendDelayTime(int delayMs) {
    if (!bleReady) return;
    
    if (delayMs < MIN_DELAY_MS) delayMs = MIN_DELAY_MS;
    if (delayMs > MAX_DELAY_MS) delayMs = MAX_DELAY_MS;
    
    int raw = (int)((delayMs - 20) / 1.95 + 696);
    uint8_t b40 = (raw >> 8) & 0xFF;
    uint8_t b37 = (raw >> 4) & 0x0F;
    uint8_t b38 = raw & 0x0F;
    
    uint8_t sysex[38] = {
        0xF0, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x0E, 0x01, 0x01, 0x04, 0x08, 0x00, 0x07,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, b37, b38, 0x04, b40, 0xF7
    };
    
    // Checksum
    uint8_t chk = 0;
    for (int i = 3; i <= 36; i++) chk ^= sysex[i];
    sysex[1] = (chk >> 4) & 0x0F;
    sysex[2] = chk & 0x0F;
    
    float bpm = 60000.0 / delayMs;
    Serial.printf(">>> Delay %dms (%.0f BPM)\n", delayMs, bpm);
    
    sendSysEx(sysex, 38);
    
    currentDelayMs = delayMs;
    currentBPM = bpm;
}

// =============================================================================
// TAP TEMPO
// =============================================================================

void processTap() {
    unsigned long now = millis();
    
    if (now - lastTapTime < MIN_TAP_INTERVAL_MS) return;
    if (now - lastTapTime > TAP_TIMEOUT_MS) tapCount = 0;
    
    lastTapTime = now;
    tapTimes[tapCount % 4] = now;
    tapCount++;
    
    Serial.printf("TAP #%d\n", tapCount);
    
    if (tapCount >= 2) {
        unsigned long total = 0;
        int n = min(tapCount - 1, 3);
        for (int i = 0; i < n; i++) {
            int a = (tapCount - 1 - i) % 4;
            int b = (tapCount - 2 - i) % 4;
            if (tapTimes[a] > tapTimes[b]) total += tapTimes[a] - tapTimes[b];
        }
        if (n > 0 && total > 0) {
            int avg = total / n;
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
    
    // Status
    gfx->setTextSize(2);
    gfx->setTextColor(bleReady ? STATUS_OK : STATUS_WAIT);
    gfx->setCursor(10, 5);
    gfx->print(bleReady ? "GP-5 OK" : "Scanning...");
    
    // Battery
    if (pmuOK && pmu.isBatteryConnect()) {
        batteryPercent = pmu.getBatteryPercent();
        char s[8];
        sprintf(s, "%d%%", batteryPercent);
        int16_t x1, y1; uint16_t w, h;
        gfx->getTextBounds(s, 0, 0, &x1, &y1, &w, &h);
        gfx->setCursor(LCD_WIDTH - w - 10, 5);
        gfx->print(s);
    }
    
    // BPM
    gfx->setTextColor(ACTIVE_COLOR);
    char info[24];
    sprintf(info, "%.0f BPM | P%d", currentBPM, currentPreset);
    int16_t x1, y1; uint16_t w, h;
    gfx->getTextBounds(info, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((LCD_WIDTH - w) / 2, 28);
    gfx->print(info);
}

void drawZone(int zone, bool active) {
    int hw = LCD_WIDTH / 2;
    int hh = (LCD_HEIGHT - 50) / 2;
    int x = (zone % 2) * hw;
    int y = 50 + (zone / 2) * hh;
    
    uint16_t bg = active ? (zone == 3 ? TAP_COLOR : ACTIVE_COLOR) : BG_COLOR;
    gfx->fillRect(x + 2, y + 2, hw - 4, hh - 4, bg);
    gfx->drawRect(x, y, hw, hh, LINE_COLOR);
    
    gfx->setTextColor(TEXT_COLOR);
    gfx->setTextSize(4);
    
    const char* lbl;
    switch(zone) {
        case 0: lbl = "P50"; break;
        case 1: lbl = "P51"; break;
        case 2: lbl = "P52"; break;
        case 3: lbl = "TAP"; break;
        default: lbl = "?";
    }
    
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
    digitalWrite(TP_RESET, LOW);
    delay(10);
    digitalWrite(TP_RESET, HIGH);
    delay(50);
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
    
    if (zone != 3 && now - lastTouchTime < TOUCH_DEBOUNCE_MS) return;
    lastTouchTime = now;
    
    Serial.printf("Zone %d\n", zone);
    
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
// SETUP
// =============================================================================

void setup() {
    Serial.begin(115200);
    delay(500);
    
    Serial.println("\n=== GP-5 v4 ===");
    
    WiFi.mode(WIFI_OFF);
    btStop();  // Arrêter le BT classique
    
    Wire.begin(IIC_SDA, IIC_SCL);
    
    initDisplay();
    
    pmuOK = pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
    if (pmuOK) pmu.setChargingLedMode(XPOWERS_CHG_LED_CTRL_CHG);
    
    initTouch();
    updateDisplay();
    
    delay(500);  // Laisser l'écran s'initialiser
    
    initBLE();
    startScan();
}

// =============================================================================
// LOOP
// =============================================================================

unsigned long lastScan = 0;

void loop() {
    unsigned long now = millis();
    
    // Gérer la connexion (hors callback!)
    if (bleDoConnect) {
        bleDoConnect = false;
        delay(100);  // Laisser le scan se terminer
        if (connectToServer()) {
            // La découverte sera faite quand bleDoDiscover sera true
        } else {
            delay(1000);
            startScan();
        }
    }
    
    // Gérer la découverte (hors callback!)
    if (bleDoDiscover && bleConnected) {
        bleDoDiscover = false;
        delay(500);  // Laisser la connexion se stabiliser
        if (discoverService()) {
            updateDisplay();
        } else {
            delay(1000);
            startScan();
        }
    }
    
    // Reconnecter si déconnecté
    if (!bleConnected && !bleDoConnect && now - lastScan > 5000) {
        lastScan = now;
        startScan();
        updateDisplay();
    }
    
    // Reset zone highlight
    if (activeZone >= 0 && now - activeZoneTime > 300) {
        int old = activeZone;
        activeZone = -1;
        drawZone(old, false);
    }
    
    // Battery
    if (now - lastBatteryUpdate > BATTERY_UPDATE_MS) {
        lastBatteryUpdate = now;
        drawStatusBar();
    }
    
    // Touch
    handleTouch();
    
    delay(10);
}
