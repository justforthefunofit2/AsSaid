/*
 * GP-5 MIDI Controller - ESP32-S3-Touch-AMOLED-2.06
 * 
 * MODE CLIENT BLE - Se connecte automatiquement à la GP-5
 * 
 * MIDI CC officiels GP-5 (Manuel page 40):
 * - CC#24 = Patch -
 * - CC#25 = Patch +
 * - CC#56 = Delay On/Off (0-63=Off, 64-127=On)
 * 
 * NOTE: Tap Tempo n'a pas de CC MIDI sur GP-5!
 *       Remplacé par DLY Toggle (On/Off)
 */

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include "HWCDC.h"

// === DISPLAY ===
#include "Arduino_GFX_Library.h"
#include "pin_config.h"

// === TOUCH ===
#include "TouchDrvFT6X36.hpp"

// === POWER MANAGEMENT (AXP2101) ===
#include "XPowersLib.h"

// === BLE CLIENT ===
#include <BLEDevice.h>
#include <BLEClient.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>

// =============================================================================
// CONFIGURATION GP-5
// =============================================================================

#define GP5_MAC_ADDRESS "c7:4f:83:98:b5:c6"

// CC officiels GP-5 (Manuel page 40)
#define CC_PATCH_MINUS  24   // Patch précédent
#define CC_PATCH_PLUS   25   // Patch suivant
#define CC_BANK_MINUS   22   // Bank précédent
#define CC_BANK_PLUS    23   // Bank suivant
#define CC_DLY_TOGGLE   56   // Delay On/Off

#define MIDI_CHANNEL    0    // Channel 1

static BLEUUID MIDI_SERVICE_UUID("03b80e5a-ede8-4b33-a751-6ce34ec4c700");
static BLEUUID MIDI_CHAR_UUID("7772e5db-3868-4112-a1a9-f2669d106bf3");

#define SCREEN_WIDTH   LCD_WIDTH
#define SCREEN_HEIGHT  LCD_HEIGHT
#define LINE_COLOR     0xFFFF
#define BG_COLOR       0x0000
#define HIGHLIGHT_COLOR 0x4208
#define STATUS_COLOR   0x07E0
#define ERROR_COLOR    0xF800
#define BATTERY_COLOR  0xFFE0

#define TOUCH_DEBOUNCE_MS  200

// =============================================================================
// FORWARD DECLARATIONS
// =============================================================================

void updateStatusDisplay();
void updateBatteryDisplay();

// =============================================================================
// OBJETS GLOBAUX
// =============================================================================

HWCDC USBSerial;

// Display
Arduino_DataBus *bus = new Arduino_ESP32QSPI(
    LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_GFX *gfx = new Arduino_CO5300(bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 22, 0, 0, 0);

// Touch
TouchDrvFT6X36 touch;
int16_t touch_x, touch_y;
unsigned long lastTouchTime = 0;

// Power Management
XPowersPMU pmu;
bool pmuInitialized = false;
int batteryPercent = 0;
unsigned long lastBatteryUpdate = 0;
#define BATTERY_UPDATE_INTERVAL 120000

// BLE Client
BLEClient* pClient = nullptr;
BLERemoteCharacteristic* pMidiCharacteristic = nullptr;
BLEScan* pBLEScan = nullptr;

// États de connexion
enum BLEState {
    STATE_SCANNING,
    STATE_FOUND,
    STATE_CONNECTING,
    STATE_CONNECTED,
    STATE_READY,
    STATE_DISCONNECTED
};

BLEState bleState = STATE_SCANNING;
BLEAdvertisedDevice* targetDevice = nullptr;
unsigned long stateChangeTime = 0;

// Delay toggle state
bool delayEnabled = true;

// =============================================================================
// BLE SCAN CALLBACK
// =============================================================================

class MyAdvertisedDeviceCallbacks : public BLEAdvertisedDeviceCallbacks {
    void onResult(BLEAdvertisedDevice advertisedDevice) {
        String deviceAddress = advertisedDevice.getAddress().toString().c_str();
        deviceAddress.toLowerCase();
        
        USBSerial.printf("Found: %s\n", deviceAddress.c_str());
        
        String targetMAC = GP5_MAC_ADDRESS;
        targetMAC.toLowerCase();
        
        if (deviceAddress == targetMAC) {
            USBSerial.println("*** GP-5 FOUND! ***");
            pBLEScan->stop();
            targetDevice = new BLEAdvertisedDevice(advertisedDevice);
            bleState = STATE_FOUND;
            stateChangeTime = millis();
        }
    }
};

// =============================================================================
// BLE CLIENT CALLBACK
// =============================================================================

class MyClientCallback : public BLEClientCallbacks {
    void onConnect(BLEClient* pclient) {
        USBSerial.println("BLE: Connected!");
        bleState = STATE_CONNECTED;
        stateChangeTime = millis();
    }

    void onDisconnect(BLEClient* pclient) {
        USBSerial.println("BLE: Disconnected");
        bleState = STATE_DISCONNECTED;
        pMidiCharacteristic = nullptr;
        stateChangeTime = millis();
        updateStatusDisplay();
    }
};

// =============================================================================
// FONCTIONS POWER MANAGEMENT
// =============================================================================

void initPMU() {
    if (pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL)) {
        pmuInitialized = true;
        USBSerial.println("PMU OK");
        pmu.setChargingLedMode(XPOWERS_CHG_LED_ON);
    } else {
        pmuInitialized = false;
        USBSerial.println("PMU not found");
    }
}

int getBatteryPercent() {
    if (!pmuInitialized) return -1;
    if (pmu.isBatteryConnect()) {
        return pmu.getBatteryPercent();
    }
    return -1;
}

bool isCharging() {
    if (!pmuInitialized) return false;
    return pmu.isCharging();
}

// =============================================================================
// FONCTIONS BLE
// =============================================================================

void startBLEScan() {
    USBSerial.println("Scanning...");
    bleState = STATE_SCANNING;
    updateStatusDisplay();
    pBLEScan->start(5, false);
}

bool doConnectStep() {
    if (targetDevice == nullptr) return false;
    
    USBSerial.println("Connecting...");
    
    if (pClient != nullptr) {
        delete pClient;
    }
    
    pClient = BLEDevice::createClient();
    pClient->setClientCallbacks(new MyClientCallback());
    
    if (!pClient->connect(targetDevice)) {
        USBSerial.println("Connect failed!");
        return false;
    }
    
    return true;
}

bool doServiceDiscovery() {
    if (pClient == nullptr || !pClient->isConnected()) {
        return false;
    }
    
    USBSerial.println("Finding MIDI service...");
    
    BLERemoteService* pRemoteService = pClient->getService(MIDI_SERVICE_UUID);
    if (pRemoteService == nullptr) {
        USBSerial.println("MIDI service not found!");
        pClient->disconnect();
        return false;
    }
    
    USBSerial.println("Finding MIDI characteristic...");
    
    pMidiCharacteristic = pRemoteService->getCharacteristic(MIDI_CHAR_UUID);
    if (pMidiCharacteristic == nullptr) {
        USBSerial.println("MIDI char not found!");
        pClient->disconnect();
        return false;
    }
    
    USBSerial.println("READY!");
    bleState = STATE_READY;
    updateStatusDisplay();
    return true;
}

void initBLE() {
    USBSerial.println("Init BLE...");
    
    BLEDevice::init("GP5-Ctrl");
    
    pBLEScan = BLEDevice::getScan();
    pBLEScan->setAdvertisedDeviceCallbacks(new MyAdvertisedDeviceCallbacks());
    pBLEScan->setActiveScan(true);
    pBLEScan->setInterval(100);
    pBLEScan->setWindow(99);
    
    USBSerial.println("BLE OK");
}

// =============================================================================
// FONCTIONS MIDI - CC pour GP-5
// =============================================================================

void sendMIDIControlChange(uint8_t channel, uint8_t control, uint8_t value) {
    if (bleState != STATE_READY || pMidiCharacteristic == nullptr) {
        USBSerial.println("Not ready");
        return;
    }
    
    uint8_t packet[5] = {
        0x80,                            // Timestamp high
        0x80,                            // Timestamp low
        (uint8_t)(0xB0 | (channel & 0x0F)), // CC status
        (uint8_t)(control & 0x7F),       // CC number
        (uint8_t)(value & 0x7F)          // Value
    };
    
    pMidiCharacteristic->writeValue(packet, 5, false);
    USBSerial.printf("MIDI CC#%d = %d\n", control, value);
}

void sendPatchMinus() {
    sendMIDIControlChange(MIDI_CHANNEL, CC_PATCH_MINUS, 127);
    USBSerial.println("Patch -");
}

void sendPatchPlus() {
    sendMIDIControlChange(MIDI_CHANNEL, CC_PATCH_PLUS, 127);
    USBSerial.println("Patch +");
}

void sendBankMinus() {
    sendMIDIControlChange(MIDI_CHANNEL, CC_BANK_MINUS, 127);
    USBSerial.println("Bank -");
}

void sendBankPlus() {
    sendMIDIControlChange(MIDI_CHANNEL, CC_BANK_PLUS, 127);
    USBSerial.println("Bank +");
}

void toggleDelay() {
    delayEnabled = !delayEnabled;
    uint8_t value = delayEnabled ? 127 : 0;
    sendMIDIControlChange(MIDI_CHANNEL, CC_DLY_TOGGLE, value);
    USBSerial.printf("Delay %s\n", delayEnabled ? "ON" : "OFF");
}

// =============================================================================
// FONCTIONS DISPLAY
// =============================================================================

void initDisplay() {
    if (!gfx->begin()) {
        USBSerial.println("Display fail!");
        return;
    }
    gfx->fillScreen(BG_COLOR);
    USBSerial.println("Display OK");
}

void drawGrid() {
    int centerY = 25 + (SCREEN_HEIGHT - 25) / 2;
    gfx->drawFastHLine(0, centerY, SCREEN_WIDTH, LINE_COLOR);
    gfx->drawFastHLine(0, centerY - 1, SCREEN_WIDTH, LINE_COLOR);
    
    int centerX = SCREEN_WIDTH / 2;
    gfx->drawFastVLine(centerX, 25, SCREEN_HEIGHT - 25, LINE_COLOR);
    gfx->drawFastVLine(centerX - 1, 25, SCREEN_HEIGHT - 25, LINE_COLOR);
}

void drawZoneLabels() {
    gfx->setTextColor(LINE_COLOR);
    gfx->setTextSize(3);
    
    int qW = SCREEN_WIDTH / 4;
    int zoneHeight = (SCREEN_HEIGHT - 25) / 4;
    
    // Zone 0: Haut-gauche - Patch -
    gfx->setCursor(qW - 30, 25 + zoneHeight);
    gfx->print("P -");
    
    // Zone 1: Haut-droite - Patch +
    gfx->setCursor(qW * 3 - 30, 25 + zoneHeight);
    gfx->print("P +");
    
    // Zone 2: Bas-gauche - Bank -
    gfx->setCursor(qW - 30, 25 + zoneHeight * 3);
    gfx->print("B -");
    
    // Zone 3: Bas-droite - Delay Toggle
    gfx->setCursor(qW * 3 - 30, 25 + zoneHeight * 3);
    gfx->print("DLY");
}

void updateBatteryDisplay() {
    batteryPercent = getBatteryPercent();
    bool charging = isCharging();
    
    gfx->fillRect(SCREEN_WIDTH/2 - 40, 2, 80, 18, BG_COLOR);
    
    gfx->setTextSize(2);
    gfx->setCursor(SCREEN_WIDTH/2 - 35, 4);
    
    if (batteryPercent >= 0) {
        if (batteryPercent > 50) {
            gfx->setTextColor(STATUS_COLOR);
        } else if (batteryPercent > 20) {
            gfx->setTextColor(BATTERY_COLOR);
        } else {
            gfx->setTextColor(ERROR_COLOR);
        }
        
        if (charging) {
            gfx->printf("%d%%+", batteryPercent);
        } else {
            gfx->printf("%d%%", batteryPercent);
        }
    } else {
        gfx->setTextColor(BATTERY_COLOR);
        gfx->print("USB");
    }
}

void updateStatusDisplay() {
    gfx->fillRect(0, 2, SCREEN_WIDTH/2 - 45, 18, BG_COLOR);
    
    gfx->setTextSize(1);
    gfx->setCursor(5, 7);
    
    switch (bleState) {
        case STATE_READY:
            gfx->setTextColor(STATUS_COLOR);
            gfx->print("GP-5 READY");
            break;
        case STATE_CONNECTED:
            gfx->setTextColor(BATTERY_COLOR);
            gfx->print("CONNECTING...");
            break;
        case STATE_FOUND:
        case STATE_CONNECTING:
            gfx->setTextColor(BATTERY_COLOR);
            gfx->print("FOUND GP-5");
            break;
        default:
            gfx->setTextColor(ERROR_COLOR);
            gfx->print("SCANNING...");
            break;
    }
    
    updateBatteryDisplay();
}

void highlightZone(int zone) {
    int halfW = SCREEN_WIDTH / 2;
    int halfH = (SCREEN_HEIGHT - 25) / 2;
    int x = 0, y = 0;
    
    switch(zone) {
        case 0: x = 2; y = 27; break;
        case 1: x = halfW + 2; y = 27; break;
        case 2: x = 2; y = 25 + halfH + 2; break;
        case 3: x = halfW + 2; y = 25 + halfH + 2; break;
    }
    
    gfx->fillRect(x, y, halfW - 4, halfH - 4, HIGHLIGHT_COLOR);
    delay(50);
    gfx->fillRect(x, y, halfW - 4, halfH - 4, BG_COLOR);
    drawZoneLabels();
}

// =============================================================================
// FONCTIONS TOUCH
// =============================================================================

void initTouch() {
    pinMode(TP_RESET, OUTPUT);
    digitalWrite(TP_RESET, LOW);
    delay(10);
    digitalWrite(TP_RESET, HIGH);
    delay(50);
    
    touch.setPins(TP_RESET, TP_INT);
    
    if (!touch.begin(Wire, 0x38, IIC_SDA, IIC_SCL)) {
        USBSerial.println("Touch fail!");
        return;
    }
    USBSerial.println("Touch OK");
}

int getTouchedZone(int16_t x, int16_t y) {
    if (y < 25) return -1;
    
    int halfW = SCREEN_WIDTH / 2;
    int halfH = 25 + (SCREEN_HEIGHT - 25) / 2;
    
    if (y < halfH) {
        return (x < halfW) ? 0 : 1;
    } else {
        return (x < halfW) ? 2 : 3;
    }
}

void handleTouch() {
    if (touch.getPoint(&touch_x, &touch_y)) {
        unsigned long now = millis();
        
        if (now - lastTouchTime < TOUCH_DEBOUNCE_MS) {
            return;
        }
        lastTouchTime = now;
        
        int zone = getTouchedZone(touch_x, touch_y);
        if (zone < 0) return;
        
        USBSerial.printf("Zone: %d\n", zone);
        highlightZone(zone);
        
        switch(zone) {
            case 0: sendPatchMinus(); break;  // P -
            case 1: sendPatchPlus(); break;   // P +
            case 2: sendBankMinus(); break;   // B -
            case 3: toggleDelay(); break;     // DLY Toggle
        }
    }
}

// =============================================================================
// SETUP & LOOP
// =============================================================================

void setup() {
    USBSerial.begin(115200);
    delay(1000);
    
    USBSerial.println("\n=== GP-5 MIDI Controller ===");
    USBSerial.printf("Target: %s\n", GP5_MAC_ADDRESS);
    USBSerial.println("CC#24=Patch-, CC#25=Patch+");
    USBSerial.println("CC#22=Bank-, CC#23=Bank+");
    USBSerial.println("CC#56=Delay Toggle\n");
    
    WiFi.mode(WIFI_OFF);
    Wire.begin(IIC_SDA, IIC_SCL);
    
    initDisplay();
    initPMU();
    drawGrid();
    drawZoneLabels();
    updateStatusDisplay();
    
    initTouch();
    initBLE();
    
    startBLEScan();
}

unsigned long lastScanTime = 0;
#define SCAN_INTERVAL 10000
#define STATE_DELAY 500

void loop() {
    unsigned long now = millis();
    
    switch (bleState) {
        case STATE_FOUND:
            if (now - stateChangeTime > STATE_DELAY) {
                bleState = STATE_CONNECTING;
                stateChangeTime = now;
                updateStatusDisplay();
                
                if (!doConnectStep()) {
                    bleState = STATE_DISCONNECTED;
                    stateChangeTime = now;
                }
            }
            break;
            
        case STATE_CONNECTED:
            if (now - stateChangeTime > STATE_DELAY) {
                doServiceDiscovery();
            }
            break;
            
        case STATE_DISCONNECTED:
            if (now - stateChangeTime > 2000) {
                startBLEScan();
            }
            break;
            
        case STATE_SCANNING:
            if (now - lastScanTime > SCAN_INTERVAL) {
                lastScanTime = now;
                startBLEScan();
            }
            break;
            
        case STATE_READY:
            break;
            
        default:
            break;
    }
    
    if (now - lastBatteryUpdate > BATTERY_UPDATE_INTERVAL) {
        lastBatteryUpdate = now;
        updateBatteryDisplay();
    }
    
    handleTouch();
    
    delay(10);
}
