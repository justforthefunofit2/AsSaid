/*
 * GP-5 TAP TEMPO Controller - SysEx Mode
 * ESP32-S3-Touch-AMOLED-2.06
 * 
 * UN SEUL GROS BOUTON = TAP TEMPO
 * 
 * Après 2 taps: calcule le BPM et envoie le SysEx Delay Time au GP-5
 * Formule: raw = (delay_ms - 20) / 1.95 + 696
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

// Tap Tempo limites
#define MIN_DELAY_MS     20
#define MAX_DELAY_MS     800
#define MIN_BPM          75    // 800ms
#define MAX_BPM          3000  // 20ms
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
void updateStatusBar();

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

// Tap Tempo - Simplifié pour 2 taps
unsigned long lastTapTime = 0;
bool waitingSecondTap = false;
float currentBPM = 120.0;
int currentDelayMs = 500;
bool tempoSent = false;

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
// SYSEX DELAY TIME - GP-5 Protocol
// =============================================================================

// Template SysEx basé sur capture nRF Connect
// Format: 80-80-80-80-F0-[chk1]-[chk2]-00-01-00-00-00-0E-01-01-04-08-00-07-00-00-00-00-00-00-00-01-00-00-00-00-00-00-00-00-00-00-[B37]-[B38]-04-[B40]-F7
// Bytes 37-38-40 encodent le delay: raw = (B40 << 8) | (B37 << 4) | B38

void sendDelayTimeSysEx(int delayMs) {
    if (bleState != STATE_READY || !pMidiChar) return;
    
    // Clamp delay
    if (delayMs < MIN_DELAY_MS) delayMs = MIN_DELAY_MS;
    if (delayMs > MAX_DELAY_MS) delayMs = MAX_DELAY_MS;
    
    // Calcul raw value: delay_ms = (raw - 696) * 1.95 + 20
    // Donc: raw = (delay_ms - 20) / 1.95 + 696
    int raw = (int)((delayMs - 20) / 1.95 + 696);
    
    // Extraire les bytes
    uint8_t b40 = (raw >> 8) & 0xFF;   // Page/centaines
    uint8_t b37 = (raw >> 4) & 0x0F;   // High nibble
    uint8_t b38 = raw & 0x0F;          // Low nibble
    
    // Message SysEx basé sur capture EXACTE du GP-5
    // Original 20ms: 80-80-80-80-F0-07-0B-00-01-00-00-00-0E-01-01-04-08-00-07-00-00-00-00-00-00-00-01-00-00-00-00-00-00-00-00-00-00-0B-08-04-02-F7
    uint8_t sysex[42] = {
        0x80, 0x80, 0x80, 0x80,  // BLE MIDI header (bytes 0-3)
        0xF0,                     // SysEx Start (byte 4)
        0x00, 0x00,               // Checksum placeholder (bytes 5-6)
        0x00, 0x01, 0x00, 0x00, 0x00,  // bytes 7-11
        0x0E, 0x01, 0x01, 0x04, 0x08, 0x00, 0x07,  // bytes 12-18
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // bytes 19-25
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // bytes 26-34
        0x00, 0x00,               // bytes 35-36
        b37, b38,                 // bytes 37-38: delay value
        0x04,                     // byte 39: fixe
        b40,                      // byte 40: page
        0xF7                      // SysEx End (byte 41)
    };
    
    // Checksum GP-5: XOR de tous les bytes de données (7 à 40 inclus)
    // Puis split en deux nibbles
    uint8_t checksum = 0;
    for (int i = 7; i <= 40; i++) {
        checksum ^= sysex[i];
    }
    sysex[5] = (checksum >> 4) & 0x0F;
    sysex[6] = checksum & 0x0F;
    
    // Debug: afficher le message complet
    Serial.printf("SysEx Delay: %d ms (raw=%d)\n", delayMs, raw);
    Serial.print("TX: ");
    for (int i = 0; i < 42; i++) {
        Serial.printf("%02X ", sysex[i]);
    }
    Serial.println();
    
    // Vérification avec message original 20ms:
    // 07-0B serait le checksum pour B37=0B, B38=08, B40=02
    // Calculons: XOR de tous bytes 7-40 du message original
    
    // Envoi
    pMidiChar->writeValue(sysex, 42, false);
}

// Test: envoyer le message EXACT capturé (20ms) pour vérifier le format
void sendTestSysEx_20ms() {
    if (bleState != STATE_READY || !pMidiChar) return;
    
    // Message EXACT capturé du GP-5 pour 20ms
    uint8_t sysex[42] = {
        0x80, 0x80, 0x80, 0x80,
        0xF0, 0x07, 0x0B, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x0E, 0x01, 0x01, 0x04, 0x08, 0x00, 0x07,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00,
        0x0B, 0x08,  // delay nibbles for 20ms
        0x04,
        0x02,        // page for 20ms
        0xF7
    };
    
    Serial.println("TEST: Sending EXACT captured 20ms SysEx");
    Serial.print("TX: ");
    for (int i = 0; i < 42; i++) {
        Serial.printf("%02X ", sysex[i]);
    }
    Serial.println();
    
    pMidiChar->writeValue(sysex, 42, false);
}

// =============================================================================
// TAP TEMPO LOGIC - 2 taps seulement
// =============================================================================

void processTap() {
    unsigned long now = millis();
    
    // Reset si timeout
    if (waitingSecondTap && (now - lastTapTime) > TAP_TIMEOUT_MS) {
        waitingSecondTap = false;
        Serial.println("Tap reset (timeout)");
    }
    
    if (!waitingSecondTap) {
        // Premier tap
        lastTapTime = now;
        waitingSecondTap = true;
        tempoSent = false;
        Serial.println("Tap 1 - waiting...");
    } else {
        // Deuxième tap - calculer et envoyer
        unsigned long interval = now - lastTapTime;
        
        // interval en ms = delay time
        currentDelayMs = interval;
        
        // Clamp
        if (currentDelayMs < MIN_DELAY_MS) currentDelayMs = MIN_DELAY_MS;
        if (currentDelayMs > MAX_DELAY_MS) currentDelayMs = MAX_DELAY_MS;
        
        // Calculer BPM pour affichage
        currentBPM = 60000.0 / currentDelayMs;
        
        Serial.printf("Tap 2 - Interval: %lu ms, BPM: %.1f\n", interval, currentBPM);
        
        // Envoyer SysEx
        sendDelayTimeSysEx(currentDelayMs);
        tempoSent = true;
        
        // Reset pour prochain cycle
        lastTapTime = now;
        waitingSecondTap = true;  // Permet de continuer à tapper
    }
    
    flashScreen();
    updateDisplay();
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
        batteryPercent = -1;
        isCharging = false;
    }
}

// =============================================================================
// DISPLAY - Affichage centré
// =============================================================================

void initDisplay() {
    if (!gfx->begin()) {
        Serial.println("Display fail");
        return;
    }
    gfx->fillScreen(BG_COLOR);
    Serial.println("Display OK");
}

void updateStatusBar() {
    // Barre de status en haut (fond noir)
    gfx->fillRect(0, 0, LCD_WIDTH, 50, BG_COLOR);
    
    readBattery();
    
    // === Ligne 1: Status BLE centré ===
    gfx->setTextSize(2);
    const char* statusText;
    uint16_t statusColor;
    
    if (bleState == STATE_READY) {
        statusText = "GP-5 Connected";
        statusColor = STATUS_OK;
    } else if (bleState == STATE_SCANNING || bleState == STATE_DISCONNECTED) {
        statusText = "Scanning...";
        statusColor = STATUS_WAIT;
    } else {
        statusText = "Connecting...";
        statusColor = STATUS_WAIT;
    }
    
    gfx->setTextColor(statusColor);
    int16_t x1, y1;
    uint16_t w, h;
    gfx->getTextBounds(statusText, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((LCD_WIDTH - w) / 2, 5);
    gfx->print(statusText);
    
    // === Ligne 2: Batterie centrée ===
    char battStr[32];
    uint16_t battColor;
    
    if (batteryPercent >= 0) {
        if (batteryPercent > 50) {
            battColor = STATUS_OK;
        } else if (batteryPercent > 20) {
            battColor = STATUS_WAIT;
        } else {
            battColor = BATTERY_LOW;
        }
        
        if (isCharging) {
            sprintf(battStr, "Battery: %d%% +", batteryPercent);
        } else {
            sprintf(battStr, "Battery: %d%%", batteryPercent);
        }
    } else {
        battColor = STATUS_WAIT;
        strcpy(battStr, "USB Power");
    }
    
    gfx->setTextColor(battColor);
    gfx->getTextBounds(battStr, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((LCD_WIDTH - w) / 2, 28);
    gfx->print(battStr);
}

void updateDisplay() {
    gfx->fillScreen(TAP_COLOR);
    
    // Status bar centrée en haut
    updateStatusBar();
    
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
    gfx->getTextBounds("BPM", 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((LCD_WIDTH - w) / 2, LCD_HEIGHT / 2 + 50);
    gfx->print("BPM");
    
    // Delay en ms (sous BPM)
    gfx->setTextSize(2);
    char delayStr[20];
    sprintf(delayStr, "(%d ms)", currentDelayMs);
    gfx->getTextBounds(delayStr, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((LCD_WIDTH - w) / 2, LCD_HEIGHT / 2 + 85);
    gfx->print(delayStr);
    
    // Instruction en bas
    gfx->setTextSize(2);
    gfx->setTextColor(TEXT_COLOR);
    
    const char* instruction;
    if (!waitingSecondTap) {
        instruction = "TAP TO START";
    } else if (!tempoSent) {
        instruction = "TAP AGAIN";
    } else {
        instruction = "TEMPO SENT!";
    }
    
    gfx->getTextBounds(instruction, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((LCD_WIDTH - w) / 2, LCD_HEIGHT - 50);
    gfx->print(instruction);
    
    // Indicateur envoyé
    if (tempoSent) {
        gfx->fillCircle(LCD_WIDTH / 2, LCD_HEIGHT - 25, 8, STATUS_OK);
    }
}

void flashScreen() {
    // Flash rouge rapide pour feedback visuel
    gfx->fillRect(0, 50, LCD_WIDTH, LCD_HEIGHT - 50, TAP_FLASH_COLOR);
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
        
        // Zone status bar (haut) = Test SysEx 20ms exact
        if (touch_y <= 50) {
            sendTestSysEx_20ms();
            flashScreen();
            return;
        }
        
        // N'importe où sur l'écran (sauf status bar) = TAP
        if (touch_y > 50) {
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
    
    Serial.println("\n=== GP-5 TAP TEMPO - SysEx Mode ===");
    Serial.printf("Target: %s\n", GP5_MAC_ADDRESS);
    Serial.println("Mode: SysEx Delay Time");
    Serial.println("2 taps = send tempo");
    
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
        updateStatusBar();
    }
    
    // Timeout check - reset waiting state
    if (waitingSecondTap && (now - lastTapTime > TAP_TIMEOUT_MS)) {
        waitingSecondTap = false;
        tempoSent = false;
        updateDisplay();
    }
    
    // Touch handling
    handleTouch();
    
    delay(10);
}
