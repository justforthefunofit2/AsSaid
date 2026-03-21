/*
 * GP-5 TAP TEMPO Controller
 * ESP32-S3-Touch-AMOLED-2.06
 * 
 * UN SEUL GROS BOUTON = TAP TEMPO
 * 
 * Approche: Envoie MIDI Beat Clock (F8) au tempo détecté
 * Le GP-5 synchronise son delay sur ce clock externe
 */

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>

// === DISPLAY ===
#include "Arduino_GFX_Library.h"
#include "pin_config.h"

// === TOUCH ===
#include "TouchDrvFT6X36.hpp"

// === POWER MANAGEMENT ===
#include "XPowersLib.h"

// === BLE CLIENT ===
#include <BLEDevice.h>
#include <BLEClient.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>

// =============================================================================
// CONFIGURATION
// =============================================================================

#define GP5_MAC_ADDRESS "c7:4f:83:98:b5:c6"

// Mode: true = MIDI Clock, false = tap simulation via CC
#define MIDI_CLOCK_MODE true

// Tap Tempo limites
#define MIN_BPM          40
#define MAX_BPM          240
#define TAP_TIMEOUT_MS   2000  // Reset après 2s sans tap

static BLEUUID MIDI_SERVICE_UUID("03b80e5a-ede8-4b33-a751-6ce34ec4c700");
static BLEUUID MIDI_CHAR_UUID("7772e5db-3868-4112-a1a9-f2669d106bf3");

// Couleurs
#define BG_COLOR         0x0000  // Noir
#define TAP_COLOR        0x001F  // Bleu
#define TAP_FLASH_COLOR  0xF800  // Rouge flash
#define TEXT_COLOR       0xFFFF  // Blanc
#define BPM_COLOR        0x07E0  // Vert
#define STATUS_OK        0x07E0  // Vert
#define STATUS_WAIT      0xFD20  // Orange
#define BATTERY_LOW      0xF800  // Rouge

#define TOUCH_DEBOUNCE_MS  100
#define BATTERY_UPDATE_MS  5000

// =============================================================================
// FORWARD DECLARATIONS
// =============================================================================

void updateDisplay();
void flashScreen();
void updateBatteryDisplay();

// =============================================================================
// OBJETS GLOBAUX
// =============================================================================

// Display
Arduino_DataBus *bus = new Arduino_ESP32QSPI(
    LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_GFX *gfx = new Arduino_CO5300(bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 22, 0, 0, 0);

// Touch
TouchDrvFT6X36 touch;
int16_t touch_x, touch_y;
unsigned long lastTouchTime = 0;

// Power
XPowersPMU pmu;
bool pmuOK = false;
int batteryPercent = 0;
bool isCharging = false;
unsigned long lastBatteryUpdate = 0;

// BLE
BLEClient* pClient = nullptr;
BLERemoteCharacteristic* pMidiChar = nullptr;
BLEScan* pBLEScan = nullptr;

enum BLEState { STATE_SCANNING, STATE_FOUND, STATE_CONNECTING, 
                STATE_CONNECTED, STATE_READY, STATE_DISCONNECTED };
BLEState bleState = STATE_SCANNING;
BLEAdvertisedDevice* targetDevice = nullptr;
unsigned long stateChangeTime = 0;

// Tap Tempo
unsigned long tapTimes[4] = {0, 0, 0, 0};
int tapIndex = 0;
int tapCount = 0;
float currentBPM = 100.0;
bool clockRunning = false;
unsigned long lastClockTick = 0;
unsigned long clockInterval = 0;  // microseconds entre F8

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
            Serial.println("GP-5 found!");
            pBLEScan->stop();
            targetDevice = new BLEAdvertisedDevice(dev);
            bleState = STATE_FOUND;
            stateChangeTime = millis();
        }
    }
};

class ClientCallback : public BLEClientCallbacks {
    void onConnect(BLEClient* c) {
        Serial.println("Connected");
        bleState = STATE_CONNECTED;
        stateChangeTime = millis();
    }
    void onDisconnect(BLEClient* c) {
        Serial.println("Disconnected");
        bleState = STATE_DISCONNECTED;
        pMidiChar = nullptr;
        stateChangeTime = millis();
        clockRunning = false;
        updateDisplay();
    }
};

// =============================================================================
// BLE FUNCTIONS
// =============================================================================

void startScan() {
    Serial.println("Scanning...");
    bleState = STATE_SCANNING;
    updateDisplay();
    pBLEScan->start(5, false);
}

bool doConnect() {
    if (!targetDevice) return false;
    
    if (pClient) delete pClient;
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
        pClient->disconnect();
        return false;
    }
    
    pMidiChar = svc->getCharacteristic(MIDI_CHAR_UUID);
    if (!pMidiChar) {
        pClient->disconnect();
        return false;
    }
    
    Serial.println("READY!");
    bleState = STATE_READY;
    updateDisplay();
    return true;
}

void initBLE() {
    BLEDevice::init("GP5-Tap");
    pBLEScan = BLEDevice::getScan();
    pBLEScan->setAdvertisedDeviceCallbacks(new ScanCallback());
    pBLEScan->setActiveScan(true);
    pBLEScan->setInterval(100);
    pBLEScan->setWindow(99);
}

// =============================================================================
// MIDI FUNCTIONS
// =============================================================================

void sendMIDIRealtime(uint8_t msg) {
    if (bleState != STATE_READY || !pMidiChar) return;
    
    // BLE MIDI Real-time: timestamp + message
    uint8_t packet[3] = { 0x80, 0x80, msg };
    pMidiChar->writeValue(packet, 3, false);
}

void sendMIDIClock() {
    sendMIDIRealtime(0xF8);  // Timing Clock
}

void sendMIDIStart() {
    sendMIDIRealtime(0xFA);  // Start
    Serial.println("MIDI Start");
}

void sendMIDIStop() {
    sendMIDIRealtime(0xFC);  // Stop
    Serial.println("MIDI Stop");
}

// =============================================================================
// TAP TEMPO LOGIC
// =============================================================================

void processTap() {
    unsigned long now = millis();
    
    // Reset si timeout
    if (tapCount > 0 && (now - tapTimes[(tapIndex - 1 + 4) % 4]) > TAP_TIMEOUT_MS) {
        tapCount = 0;
        tapIndex = 0;
        Serial.println("Tap reset (timeout)");
    }
    
    // Enregistrer ce tap
    tapTimes[tapIndex] = now;
    tapIndex = (tapIndex + 1) % 4;
    tapCount++;
    if (tapCount > 4) tapCount = 4;
    
    // Calculer BPM si au moins 2 taps
    if (tapCount >= 2) {
        unsigned long totalInterval = 0;
        int intervals = min(tapCount - 1, 3);
        
        for (int i = 0; i < intervals; i++) {
            int idx = (tapIndex - 2 - i + 4) % 4;
            int prevIdx = (idx + 1) % 4;
            totalInterval += tapTimes[prevIdx] - tapTimes[idx];
        }
        
        float avgInterval = (float)totalInterval / intervals;
        float bpm = 60000.0 / avgInterval;
        
        // Clamp BPM
        if (bpm < MIN_BPM) bpm = MIN_BPM;
        if (bpm > MAX_BPM) bpm = MAX_BPM;
        
        currentBPM = bpm;
        
        // Calculer interval pour MIDI Clock (24 ppqn)
        float beatMs = 60000.0 / currentBPM;
        clockInterval = (unsigned long)(beatMs * 1000.0 / 24.0);  // en microseconds
        
        Serial.printf("BPM: %.1f (interval: %lu us)\n", currentBPM, clockInterval);
        
        #if MIDI_CLOCK_MODE
        if (!clockRunning) {
            clockRunning = true;
            sendMIDIStart();
            lastClockTick = micros();
        }
        #endif
    }
    
    flashScreen();
    updateDisplay();
}

void handleMIDIClock() {
    #if MIDI_CLOCK_MODE
    if (!clockRunning || clockInterval == 0) return;
    if (bleState != STATE_READY) return;
    
    unsigned long now = micros();
    if (now - lastClockTick >= clockInterval) {
        lastClockTick = now;
        sendMIDIClock();
    }
    #endif
}

// =============================================================================
// POWER / BATTERY
// =============================================================================

void initPMU() {
    if (pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL)) {
        pmuOK = true;
        pmu.setChargingLedMode(XPOWERS_CHG_LED_ON);
        Serial.println("PMU OK");
    } else {
        Serial.println("PMU not found");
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
        batteryPercent = -1;  // USB power only
        isCharging = false;
    }
}

// =============================================================================
// DISPLAY
// =============================================================================

void initDisplay() {
    if (!gfx->begin()) {
        Serial.println("Display fail");
        return;
    }
    gfx->fillScreen(BG_COLOR);
    Serial.println("Display OK");
}

void updateBatteryDisplay() {
    // Zone batterie en haut à droite
    int battX = LCD_WIDTH - 70;
    int battY = 5;
    
    gfx->fillRect(battX - 5, battY - 2, 75, 24, BG_COLOR);
    
    gfx->setTextSize(2);
    gfx->setCursor(battX, battY);
    
    if (batteryPercent >= 0) {
        // Couleur selon niveau
        if (batteryPercent > 50) {
            gfx->setTextColor(STATUS_OK);
        } else if (batteryPercent > 20) {
            gfx->setTextColor(STATUS_WAIT);
        } else {
            gfx->setTextColor(BATTERY_LOW);
        }
        
        if (isCharging) {
            gfx->printf("%d%%+", batteryPercent);
        } else {
            gfx->printf("%d%%", batteryPercent);
        }
    } else {
        gfx->setTextColor(STATUS_WAIT);
        gfx->print("USB");
    }
}

void updateDisplay() {
    gfx->fillScreen(TAP_COLOR);
    
    // Status bar en haut (fond noir)
    gfx->fillRect(0, 0, LCD_WIDTH, 30, BG_COLOR);
    
    // Status BLE à gauche
    gfx->setTextSize(2);
    gfx->setCursor(10, 8);
    
    if (bleState == STATE_READY) {
        gfx->setTextColor(STATUS_OK);
        gfx->print("GP-5 OK");
    } else if (bleState == STATE_SCANNING || bleState == STATE_DISCONNECTED) {
        gfx->setTextColor(STATUS_WAIT);
        gfx->print("Scanning...");
    } else {
        gfx->setTextColor(STATUS_WAIT);
        gfx->print("Connecting...");
    }
    
    // Batterie à droite
    readBattery();
    updateBatteryDisplay();
    
    // Indicateur clock (petit cercle)
    #if MIDI_CLOCK_MODE
    if (clockRunning) {
        gfx->fillCircle(LCD_WIDTH - 85, 15, 6, STATUS_OK);
    }
    #endif
    
    // BPM centré - gros chiffres
    gfx->setTextSize(8);
    gfx->setTextColor(TEXT_COLOR);
    
    char bpmStr[10];
    sprintf(bpmStr, "%.0f", currentBPM);
    
    int16_t x1, y1;
    uint16_t w, h;
    gfx->getTextBounds(bpmStr, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((LCD_WIDTH - w) / 2, LCD_HEIGHT / 2 - 40);
    gfx->print(bpmStr);
    
    // Label "BPM"
    gfx->setTextSize(3);
    gfx->setCursor(LCD_WIDTH / 2 - 30, LCD_HEIGHT / 2 + 50);
    gfx->print("BPM");
    
    // Instruction en bas
    gfx->setTextSize(2);
    gfx->setTextColor(TEXT_COLOR);
    gfx->setCursor(LCD_WIDTH / 2 - 100, LCD_HEIGHT - 60);
    gfx->print("TAP ANYWHERE");
    
    // Nombre de taps (feedback)
    if (tapCount > 0 && tapCount < 4) {
        gfx->setTextSize(2);
        gfx->setCursor(LCD_WIDTH / 2 - 40, LCD_HEIGHT - 35);
        gfx->printf("Taps: %d/4", tapCount);
    }
}

void flashScreen() {
    // Flash rouge rapide pour feedback visuel
    gfx->fillRect(0, 30, LCD_WIDTH, LCD_HEIGHT - 30, TAP_FLASH_COLOR);
    delay(30);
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
        Serial.println("Touch fail");
        return;
    }
    Serial.println("Touch OK");
}

void handleTouch() {
    if (touch.getPoint(&touch_x, &touch_y)) {
        unsigned long now = millis();
        
        if (now - lastTouchTime < TOUCH_DEBOUNCE_MS) return;
        lastTouchTime = now;
        
        // N'importe où sur l'écran (sauf status bar) = TAP
        if (touch_y > 30) {
            processTap();
        }
    }
}

// =============================================================================
// SETUP & LOOP
// =============================================================================

void setup() {
    Serial.begin(115200);
    delay(1000);
    
    Serial.println("\n=== GP-5 TAP TEMPO ===");
    Serial.printf("Target: %s\n", GP5_MAC_ADDRESS);
    #if MIDI_CLOCK_MODE
    Serial.println("Mode: MIDI Beat Clock (F8)");
    Serial.println("GP-5: Set Tempo Source to MIDI");
    #endif
    
    WiFi.mode(WIFI_OFF);
    Wire.begin(IIC_SDA, IIC_SCL);
    
    initDisplay();
    initPMU();
    updateDisplay();
    
    initTouch();
    initBLE();
    startScan();
}

unsigned long lastScan = 0;
#define SCAN_INTERVAL 10000
#define STATE_DELAY 500

void loop() {
    unsigned long now = millis();
    
    // State machine BLE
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
    
    // Update battery periodically
    if (now - lastBatteryUpdate > BATTERY_UPDATE_MS) {
        lastBatteryUpdate = now;
        readBattery();
        // Only update battery zone, not full screen
        gfx->fillRect(0, 0, LCD_WIDTH, 30, BG_COLOR);
        
        // Redraw status
        gfx->setTextSize(2);
        gfx->setCursor(10, 8);
        if (bleState == STATE_READY) {
            gfx->setTextColor(STATUS_OK);
            gfx->print("GP-5 OK");
        } else {
            gfx->setTextColor(STATUS_WAIT);
            gfx->print("Scanning...");
        }
        
        #if MIDI_CLOCK_MODE
        if (clockRunning) {
            gfx->fillCircle(LCD_WIDTH - 85, 15, 6, STATUS_OK);
        }
        #endif
        
        updateBatteryDisplay();
    }
    
    // Touch handling
    handleTouch();
    
    // Send MIDI clock pulses
    handleMIDIClock();
    
    delayMicroseconds(100);  // Tight loop for clock accuracy
}
