/*
 * GP-5 MIDI Controller - SYSEX ONLY VERSION
 * ESP32-S3-Touch-AMOLED-2.06
 * 
 * LE GP-5 VIA BLUETOOTH N'ACCEPTE QUE:
 * - SysEx propriétaires pour les presets
 * - SysEx propriétaires pour les paramètres (delay time, etc.)
 * 
 * IL IGNORE COMPLÈTEMENT:
 * - Program Change standard
 * - MIDI Clock (F8)
 * - Control Change (CC#64, etc.)
 * 
 * SysEx Presets: depuis GP5_SysEx.pdf
 * SysEx Delay Time: reverse-engineered depuis capture nRF Connect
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

// =============================================================================
// BLE MIDI
// =============================================================================
static BLEUUID MIDI_SERVICE_UUID("03b80e5a-ede8-4b33-a751-6ce34ec4c700");
static BLEUUID MIDI_CHAR_UUID("7772e5db-3868-4112-a1a9-f2669d106bf3");

// =============================================================================
// COULEURS
// =============================================================================
#define BG_COLOR         0x0000
#define LINE_COLOR       0x4208
#define TEXT_COLOR       0xFFFF
#define ACTIVE_COLOR     0x07E0
#define TAP_COLOR        0xF800
#define STATUS_OK        0x07E0
#define STATUS_WAIT      0xFD20
#define BATTERY_LOW      0xF800

#define TOUCH_DEBOUNCE_MS   250
#define BATTERY_UPDATE_MS   10000

// =============================================================================
// GP-5 SYSEX PRESETS - COPIÉ EXACTEMENT DU PDF
// Format: F0 [chk_hi] [chk_lo] 00 01 00 00 00 06 01 01 04 03 [bank_hi] [bank_lo] 00 00 00 00 00 00 F7
// =============================================================================

// Preset 50: F0 0E 09 00 01 00 00 00 06 01 01 04 03 03 02 00 00 00 00 00 00 F7
const uint8_t SYSEX_PRESET_50[] = {
    0xF0, 0x0E, 0x09, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x06, 0x01, 0x01, 0x04, 0x03, 0x03, 0x02, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xF7
};

// Preset 51: F0 0F 0F 00 01 00 00 00 06 01 01 04 03 03 03 00 00 00 00 00 00 F7
const uint8_t SYSEX_PRESET_51[] = {
    0xF0, 0x0F, 0x0F, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x06, 0x01, 0x01, 0x04, 0x03, 0x03, 0x03, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xF7
};

// Preset 52: F0 09 0D 00 01 00 00 00 06 01 01 04 03 03 04 00 00 00 00 00 00 F7
const uint8_t SYSEX_PRESET_52[] = {
    0xF0, 0x09, 0x0D, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x06, 0x01, 0x01, 0x04, 0x03, 0x03, 0x04, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xF7
};

#define SYSEX_PRESET_LEN 22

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
int batteryPercent = 0;
bool isCharging = false;
unsigned long lastBatteryUpdate = 0;

BLEClient* pClient = nullptr;
BLERemoteCharacteristic* pMidiChar = nullptr;
BLEScan* pBLEScan = nullptr;

enum BLEState { 
    STATE_SCANNING, STATE_FOUND, STATE_CONNECTING, 
    STATE_CONNECTED, STATE_READY, STATE_DISCONNECTED 
};
BLEState bleState = STATE_SCANNING;
BLEAdvertisedDevice* targetDevice = nullptr;
unsigned long stateChangeTime = 0;

// Tap Tempo
unsigned long tapTimes[4] = {0, 0, 0, 0};
int tapCount = 0;
float currentBPM = 120.0;
int currentDelayMs = 500;
unsigned long lastTapTime = 0;

int activeZone = -1;
unsigned long activeZoneTime = 0;
int currentPreset = 50;

// Forward declarations
void updateDisplay();
void updateStatusBar();
void drawZone(int zone, bool active);

// =============================================================================
// BLE CALLBACKS
// =============================================================================

class ScanCallback : public BLEAdvertisedDeviceCallbacks {
    void onResult(BLEAdvertisedDevice dev) {
        String addr = dev.getAddress().toString().c_str();
        addr.toLowerCase();
        String target = GP5_MAC_ADDRESS;
        target.toLowerCase();
        
        if (addr == target) {
            Serial.println(">>> GP-5 FOUND!");
            pBLEScan->stop();
            targetDevice = new BLEAdvertisedDevice(dev);
            bleState = STATE_FOUND;
            stateChangeTime = millis();
        }
    }
};

class ClientCallback : public BLEClientCallbacks {
    void onConnect(BLEClient* c) {
        Serial.println(">>> BLE Connected");
        bleState = STATE_CONNECTED;
        stateChangeTime = millis();
    }
    void onDisconnect(BLEClient* c) {
        Serial.println(">>> BLE Disconnected");
        bleState = STATE_DISCONNECTED;
        pMidiChar = nullptr;
        stateChangeTime = millis();
        updateDisplay();
    }
};

// =============================================================================
// BLE FUNCTIONS
// =============================================================================

void startScan() {
    Serial.println("Scanning for GP-5...");
    bleState = STATE_SCANNING;
    updateDisplay();
    pBLEScan->start(5, false);
}

bool doConnect() {
    if (!targetDevice) return false;
    
    if (pClient) {
        pClient->disconnect();
        delete pClient;
    }
    pClient = BLEDevice::createClient();
    pClient->setClientCallbacks(new ClientCallback());
    
    if (!pClient->connect(targetDevice)) {
        Serial.println("Connect failed");
        return false;
    }
    return true;
}

bool doDiscovery() {
    if (!pClient || !pClient->isConnected()) return false;
    
    BLERemoteService* svc = pClient->getService(MIDI_SERVICE_UUID);
    if (!svc) {
        Serial.println("MIDI service not found");
        pClient->disconnect();
        return false;
    }
    
    pMidiChar = svc->getCharacteristic(MIDI_CHAR_UUID);
    if (!pMidiChar) {
        Serial.println("MIDI char not found");
        pClient->disconnect();
        return false;
    }
    
    Serial.println("========================================");
    Serial.println("    GP-5 READY - SysEx Protocol");
    Serial.println("========================================");
    bleState = STATE_READY;
    updateDisplay();
    return true;
}

void initBLE() {
    BLEDevice::init("GP5-Controller");
    pBLEScan = BLEDevice::getScan();
    pBLEScan->setAdvertisedDeviceCallbacks(new ScanCallback());
    pBLEScan->setActiveScan(true);
    pBLEScan->setInterval(100);
    pBLEScan->setWindow(99);
}

// =============================================================================
// BLE MIDI SYSEX SEND - FORMAT CORRECT
// 
// BLE MIDI SysEx format:
// - Header: timestamp bytes (0x80 = no timestamp info)
// - SysEx: F0 ... F7
// 
// Pour un SysEx complet en un paquet:
// [0x80] [0x80] [F0 data... F7]
// =============================================================================

void sendBLEMidiSysEx(const uint8_t* sysex, int len) {
    if (bleState != STATE_READY || !pMidiChar) {
        Serial.println("ERROR: Not connected to GP-5!");
        return;
    }
    
    // Buffer: 2 bytes header + sysex
    uint8_t packet[64];
    
    // BLE MIDI header (timestamps)
    packet[0] = 0x80;  // Header byte (bit 7 set)
    packet[1] = 0x80;  // Timestamp byte
    
    // Copier le SysEx (F0...F7)
    memcpy(&packet[2], sysex, len);
    
    int totalLen = 2 + len;
    
    // Debug output
    Serial.print("TX [");
    Serial.print(totalLen);
    Serial.print("]: ");
    for (int i = 0; i < totalLen; i++) {
        Serial.printf("%02X ", packet[i]);
    }
    Serial.println();
    
    // Envoyer avec writeValue
    // true = wait for response (plus fiable)
    pMidiChar->writeValue(packet, totalLen, true);
    
    delay(50);  // Petit délai pour laisser le GP-5 traiter
}

// =============================================================================
// GP-5 PRESET CHANGE VIA SYSEX
// =============================================================================

void sendPresetSysEx(int preset) {
    const uint8_t* sysex;
    
    switch(preset) {
        case 50: sysex = SYSEX_PRESET_50; break;
        case 51: sysex = SYSEX_PRESET_51; break;
        case 52: sysex = SYSEX_PRESET_52; break;
        default:
            Serial.printf("Preset %d not configured\n", preset);
            return;
    }
    
    Serial.printf("\n>>> SENDING PRESET %d VIA SYSEX <<<\n", preset);
    sendBLEMidiSysEx(sysex, SYSEX_PRESET_LEN);
    currentPreset = preset;
    
    Serial.printf("Preset %d sent!\n\n", preset);
}

// =============================================================================
// GP-5 DELAY TIME VIA SYSEX
// 
// Reverse-engineered depuis capture nRF Connect:
// Format: F0 [chk1] [chk2] 00 01 00 00 00 0E 01 01 04 08 00 07 
//         00 00 00 00 00 00 00 01 00 00 00 00 00 00 00 00 
//         00 00 [B37] [B38] 04 [B40] F7
// 
// Encodage delay: raw = (B40 << 8) | (B37 << 4) | B38
// Formule: raw = (delay_ms - 20) / 1.95 + 696
// =============================================================================

void sendDelayTimeSysEx(int delayMs) {
    if (bleState != STATE_READY || !pMidiChar) {
        Serial.println("ERROR: Not connected!");
        return;
    }
    
    // Clamp
    if (delayMs < MIN_DELAY_MS) delayMs = MIN_DELAY_MS;
    if (delayMs > MAX_DELAY_MS) delayMs = MAX_DELAY_MS;
    
    // Calcul raw value
    int raw = (int)((delayMs - 20) / 1.95 + 696);
    
    // Extraire bytes
    uint8_t b40 = (raw >> 8) & 0xFF;
    uint8_t b37 = (raw >> 4) & 0x0F;
    uint8_t b38 = raw & 0x0F;
    
    // Template SysEx basé sur capture (38 bytes sans header BLE)
    uint8_t sysex[38] = {
        0xF0,                                          // 0: SysEx start
        0x00, 0x00,                                    // 1-2: Checksum (calculé)
        0x00, 0x01, 0x00, 0x00, 0x00,                  // 3-7
        0x0E, 0x01, 0x01, 0x04, 0x08, 0x00, 0x07,      // 8-14
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,      // 15-21
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // 22-30
        0x00, 0x00,                                    // 31-32
        b37, b38,                                      // 33-34: delay nibbles
        0x04,                                          // 35: fixe
        b40,                                           // 36: delay page
        0xF7                                           // 37: SysEx end
    };
    
    // Calculer checksum: XOR bytes 3-36
    uint8_t checksum = 0;
    for (int i = 3; i <= 36; i++) {
        checksum ^= sysex[i];
    }
    sysex[1] = (checksum >> 4) & 0x0F;
    sysex[2] = checksum & 0x0F;
    
    float bpm = 60000.0 / delayMs;
    
    Serial.printf("\n>>> SENDING DELAY TIME: %d ms (%.1f BPM) <<<\n", delayMs, bpm);
    Serial.printf("    raw=%d B37=0x%X B38=0x%X B40=0x%X chk=0x%X%X\n", 
                  raw, b37, b38, b40, sysex[1], sysex[2]);
    
    sendBLEMidiSysEx(sysex, 38);
    
    currentDelayMs = delayMs;
    currentBPM = bpm;
    
    Serial.printf("Delay %d ms sent!\n\n", delayMs);
}

// =============================================================================
// TAP TEMPO
// =============================================================================

void processTap() {
    unsigned long now = millis();
    
    // Anti-rebond strict
    if (now - lastTapTime < MIN_TAP_INTERVAL_MS) {
        Serial.println("Tap ignored (debounce)");
        return;
    }
    
    // Reset si timeout
    if (now - lastTapTime > TAP_TIMEOUT_MS) {
        tapCount = 0;
        Serial.println("Tap reset (timeout)");
    }
    
    lastTapTime = now;
    tapTimes[tapCount % 4] = now;
    tapCount++;
    
    Serial.printf("TAP #%d @ %lu ms\n", tapCount, now);
    
    // Calculer et envoyer après 2+ taps
    if (tapCount >= 2) {
        unsigned long totalInterval = 0;
        int intervals = min(tapCount - 1, 3);
        
        for (int i = 0; i < intervals; i++) {
            int idx = (tapCount - 1 - i) % 4;
            int prevIdx = (tapCount - 2 - i) % 4;
            if (tapTimes[idx] > tapTimes[prevIdx]) {
                totalInterval += tapTimes[idx] - tapTimes[prevIdx];
            }
        }
        
        if (intervals > 0 && totalInterval > 0) {
            int avgInterval = totalInterval / intervals;
            
            Serial.printf("Average interval: %d ms\n", avgInterval);
            
            // Vérifier limites
            int minInterval = 60000 / MAX_BPM;  // ~200ms pour 300 BPM
            int maxInterval = 60000 / MIN_BPM;  // 1500ms pour 40 BPM
            
            if (avgInterval >= minInterval && avgInterval <= maxInterval) {
                // Envoie le delay time au GP-5!
                sendDelayTimeSysEx(avgInterval);
                updateDisplay();
            } else {
                Serial.printf("Interval %d ms out of range [%d-%d]\n", 
                              avgInterval, minInterval, maxInterval);
            }
        }
    }
    
    // Flash visuel
    activeZone = 3;
    activeZoneTime = now;
    drawZone(3, true);
}

// =============================================================================
// POWER MANAGEMENT
// =============================================================================

void initPMU() {
    pmuOK = pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
    if (pmuOK) {
        pmu.setChargingLedMode(XPOWERS_CHG_LED_CTRL_CHG);
        Serial.println("PMU OK");
    }
}

void readBattery() {
    if (!pmuOK) {
        batteryPercent = -1;
        return;
    }
    if (pmu.isBatteryConnect()) {
        batteryPercent = pmu.getBatteryPercent();
        isCharging = pmu.isCharging();
    } else {
        batteryPercent = -1;
    }
}

// =============================================================================
// DISPLAY
// =============================================================================

void initDisplay() {
    if (!gfx->begin()) {
        Serial.println("Display init failed!");
        return;
    }
    gfx->fillScreen(BG_COLOR);
    Serial.println("Display OK");
}

void updateStatusBar() {
    gfx->fillRect(0, 0, LCD_WIDTH, 50, BG_COLOR);
    readBattery();
    
    // Ligne 1: Status + Batterie
    gfx->setTextSize(2);
    
    const char* statusText;
    uint16_t statusColor;
    
    if (bleState == STATE_READY) {
        statusText = "GP-5 READY";
        statusColor = STATUS_OK;
    } else if (bleState == STATE_SCANNING || bleState == STATE_DISCONNECTED) {
        statusText = "Scanning...";
        statusColor = STATUS_WAIT;
    } else {
        statusText = "Connecting...";
        statusColor = STATUS_WAIT;
    }
    
    gfx->setTextColor(statusColor);
    gfx->setCursor(10, 5);
    gfx->print(statusText);
    
    // Batterie
    char battStr[16];
    if (batteryPercent >= 0) {
        uint16_t battColor = (batteryPercent > 50) ? STATUS_OK : 
                             (batteryPercent > 20) ? STATUS_WAIT : BATTERY_LOW;
        gfx->setTextColor(battColor);
        sprintf(battStr, "%d%%", batteryPercent);
    } else {
        gfx->setTextColor(STATUS_OK);
        strcpy(battStr, "USB");
    }
    int16_t x1, y1; uint16_t w, h;
    gfx->getTextBounds(battStr, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor(LCD_WIDTH - w - 10, 5);
    gfx->print(battStr);
    
    // Ligne 2: BPM/Delay et Preset
    gfx->setTextColor(ACTIVE_COLOR);
    char infoStr[32];
    sprintf(infoStr, "%.0f BPM (%dms) P%d", currentBPM, currentDelayMs, currentPreset);
    gfx->getTextBounds(infoStr, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((LCD_WIDTH - w) / 2, 28);
    gfx->print(infoStr);
}

void drawZone(int zone, bool active) {
    int halfW = LCD_WIDTH / 2;
    int halfH = (LCD_HEIGHT - 50) / 2;
    int startY = 50;
    
    int x = (zone % 2) * halfW;
    int y = startY + (zone / 2) * halfH;
    
    uint16_t bgColor = active ? (zone == 3 ? TAP_COLOR : ACTIVE_COLOR) : BG_COLOR;
    gfx->fillRect(x + 2, y + 2, halfW - 4, halfH - 4, bgColor);
    gfx->drawRect(x, y, halfW, halfH, LINE_COLOR);
    
    gfx->setTextColor(TEXT_COLOR);
    gfx->setTextSize(4);
    
    char label[8];
    switch(zone) {
        case 0: sprintf(label, "P%d", PATCH_ZONE_1); break;
        case 1: sprintf(label, "P%d", PATCH_ZONE_2); break;
        case 2: sprintf(label, "P%d", PATCH_ZONE_3); break;
        case 3: strcpy(label, "TAP"); break;
    }
    
    int16_t x1, y1; uint16_t w, h;
    gfx->getTextBounds(label, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor(x + (halfW - w) / 2, y + (halfH - h) / 2 - 10);
    gfx->print(label);
    
    // Sous-texte pour TAP
    if (zone == 3 && tapCount > 0) {
        gfx->setTextSize(2);
        char subText[16];
        sprintf(subText, "x%d", tapCount);
        gfx->getTextBounds(subText, 0, 0, &x1, &y1, &w, &h);
        gfx->setCursor(x + (halfW - w) / 2, y + halfH - h - 20);
        gfx->print(subText);
    }
}

void updateDisplay() {
    gfx->fillScreen(BG_COLOR);
    updateStatusBar();
    for (int i = 0; i < 4; i++) {
        drawZone(i, i == activeZone);
    }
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
    if (!touch.begin(Wire, 0x38, IIC_SDA, IIC_SCL)) {
        Serial.println("Touch init failed!");
        return;
    }
    Serial.println("Touch OK");
}

void handleTouch() {
    if (!touch.getPoint(&touch_x, &touch_y)) return;
    
    unsigned long now = millis();
    
    // Debounce global sauf pour TAP
    // Pour TAP, on utilise le debounce interne de processTap()
    
    // Ignorer status bar
    if (touch_y <= 50) return;
    
    int halfW = LCD_WIDTH / 2;
    int halfH = (LCD_HEIGHT - 50) / 2;
    int relY = touch_y - 50;
    
    int col = (touch_x < halfW) ? 0 : 1;
    int row = (relY < halfH) ? 0 : 1;
    int zone = row * 2 + col;
    
    // Pour les zones preset, debounce normal
    if (zone != 3) {
        if (now - lastTouchTime < TOUCH_DEBOUNCE_MS) return;
        lastTouchTime = now;
    }
    
    Serial.printf("Touch zone %d (x=%d, y=%d)\n", zone, touch_x, touch_y);
    
    switch(zone) {
        case 0: 
            sendPresetSysEx(PATCH_ZONE_1); 
            activeZone = 0;
            activeZoneTime = now;
            drawZone(0, true);
            break;
        case 1: 
            sendPresetSysEx(PATCH_ZONE_2); 
            activeZone = 1;
            activeZoneTime = now;
            drawZone(1, true);
            break;
        case 2: 
            sendPresetSysEx(PATCH_ZONE_3); 
            activeZone = 2;
            activeZoneTime = now;
            drawZone(2, true);
            break;
        case 3: 
            processTap();
            break;
    }
    
    updateStatusBar();
}

// =============================================================================
// SETUP
// =============================================================================

void setup() {
    Serial.begin(115200);
    delay(1000);
    
    Serial.println("\n");
    Serial.println("============================================");
    Serial.println("  GP-5 Controller - SYSEX ONLY VERSION");
    Serial.println("============================================");
    Serial.printf("Target MAC: %s\n", GP5_MAC_ADDRESS);
    Serial.printf("Presets: P%d, P%d, P%d (via SysEx)\n", 
                  PATCH_ZONE_1, PATCH_ZONE_2, PATCH_ZONE_3);
    Serial.println("Tap Tempo: SysEx Delay Time");
    Serial.println();
    Serial.println("NOTE: Ce code utilise les SysEx propriétaires");
    Serial.println("      du GP-5, PAS les Program Change MIDI!");
    Serial.println("============================================\n");
    
    WiFi.mode(WIFI_OFF);
    Wire.begin(IIC_SDA, IIC_SCL);
    
    initDisplay();
    initPMU();
    initTouch();
    updateDisplay();
    
    initBLE();
    startScan();
    
    currentDelayMs = 500;
    currentBPM = 120.0;
}

// =============================================================================
// LOOP
// =============================================================================

unsigned long lastScan = 0;
#define SCAN_INTERVAL 10000
#define STATE_DELAY 500

void loop() {
    unsigned long now = millis();
    
    // BLE State Machine
    switch (bleState) {
        case STATE_FOUND:
            if (now - stateChangeTime > STATE_DELAY) {
                bleState = STATE_CONNECTING;
                stateChangeTime = now;
                updateDisplay();
                if (!doConnect()) {
                    bleState = STATE_DISCONNECTED;
                    stateChangeTime = now;
                }
            }
            break;
            
        case STATE_CONNECTED:
            if (now - stateChangeTime > STATE_DELAY) {
                doDiscovery();
            }
            break;
            
        case STATE_DISCONNECTED:
            if (now - stateChangeTime > 2000) {
                startScan();
            }
            break;
            
        case STATE_SCANNING:
            if (now - lastScan > SCAN_INTERVAL) {
                lastScan = now;
                startScan();
            }
            break;
            
        default:
            break;
    }
    
    // Reset zone highlight
    if (activeZone >= 0 && now - activeZoneTime > 300) {
        int oldZone = activeZone;
        activeZone = -1;
        drawZone(oldZone, false);
    }
    
    // Battery update
    if (now - lastBatteryUpdate > BATTERY_UPDATE_MS) {
        lastBatteryUpdate = now;
        updateStatusBar();
    }
    
    // Touch
    handleTouch();
    
    delay(5);
}
