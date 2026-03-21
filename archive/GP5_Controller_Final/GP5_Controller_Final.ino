/*
 * GP-5 MIDI Controller FINAL - ESP32-S3-Touch-AMOLED-2.06
 * 
 * FONCTIONNALITÉS:
 * - Zone 1 (haut-gauche):  Patch #50
 * - Zone 2 (haut-droite):  Patch #51  
 * - Zone 3 (bas-gauche):   Patch #52
 * - Zone 4 (bas-droite):   TAP TEMPO (via MIDI Clock)
 * 
 * MÉTHODE TAP TEMPO:
 * Le GP-5 ne supporte PAS CC#64 pour tap tempo.
 * On utilise MIDI Clock (message F8) que le GP-5 peut synchroniser
 * quand "Tempo Source" est réglé sur "MIDI" dans les paramètres.
 * 
 * IMPORTANT: Dans les settings du GP-5:
 * - Aller dans Settings > MIDI > Tempo Source
 * - Choisir "MIDI" (pas "Internal")
 * 
 * Attribution: Inspired by Chocotone project (solispensa/Chocotone)
 *              and TonexOneController (Builty/TonexOneController)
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
// CONFIGURATION - MODIFIER ICI
// =============================================================================

// Adresse MAC de ton GP-5 (trouvée avec nRF Connect)
#define GP5_MAC_ADDRESS "c7:4f:83:98:b5:c6"

// Patches à envoyer (0-99)
#define PATCH_ZONE_1    50
#define PATCH_ZONE_2    51
#define PATCH_ZONE_3    52

// Canal MIDI (0 = channel 1)
#define MIDI_CHANNEL    0

// Limites tap tempo
#define MIN_BPM         40
#define MAX_BPM         240
#define TAP_TIMEOUT_MS  3000   // Reset après 3s sans tap
#define MIN_TAP_INTERVAL_MS  150  // Anti-rebond

// =============================================================================
// BLE MIDI UUIDs
// =============================================================================
static BLEUUID MIDI_SERVICE_UUID("03b80e5a-ede8-4b33-a751-6ce34ec4c700");
static BLEUUID MIDI_CHAR_UUID("7772e5db-3868-4112-a1a9-f2669d106bf3");

// =============================================================================
// COULEURS ÉCRAN
// =============================================================================
#define BG_COLOR         0x0000  // Noir
#define LINE_COLOR       0x4208  // Gris foncé
#define TEXT_COLOR       0xFFFF  // Blanc
#define ACTIVE_COLOR     0x07E0  // Vert
#define TAP_COLOR        0xF800  // Rouge
#define STATUS_OK        0x07E0  // Vert
#define STATUS_WAIT      0xFD20  // Orange
#define BATTERY_LOW      0xF800  // Rouge

// =============================================================================
// CONSTANTES
// =============================================================================
#define TOUCH_DEBOUNCE_MS   150
#define BATTERY_UPDATE_MS   10000
#define CLOCK_INTERVAL_US   20833  // 120 BPM par défaut (500000us / 24)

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

// Tap Tempo
unsigned long tapTimes[4] = {0, 0, 0, 0};
int tapCount = 0;
float currentBPM = 120.0;
bool tapModeActive = false;
unsigned long lastTapTime = 0;

// MIDI Clock
unsigned long lastClockTime = 0;
unsigned long clockIntervalUs = CLOCK_INTERVAL_US;
bool clockRunning = false;
int clockCounter = 0;

// Zone active (pour highlight)
int activeZone = -1;
unsigned long activeZoneTime = 0;

// =============================================================================
// FORWARD DECLARATIONS
// =============================================================================
void updateDisplay();
void updateStatusBar();
void drawZone(int zone, bool active);
void sendMidiClock();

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
        Serial.println("BLE Connected");
        bleState = STATE_CONNECTED;
        stateChangeTime = millis();
    }
    void onDisconnect(BLEClient* c) {
        Serial.println("BLE Disconnected");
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
    
    Serial.println("Connecting...");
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
        Serial.println("MIDI characteristic not found");
        pClient->disconnect();
        return false;
    }
    
    Serial.println("=== GP-5 READY! ===");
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
// MIDI FUNCTIONS
// =============================================================================

// Envoie un Program Change standard (fonctionne avec GP-5!)
void sendProgramChange(uint8_t program) {
    if (bleState != STATE_READY || !pMidiChar) {
        Serial.println("Not connected - cannot send");
        return;
    }
    
    // Format BLE MIDI: timestamp header + status + data
    uint8_t packet[5] = {
        0x80,                              // Timestamp high
        0x80,                              // Timestamp low  
        (uint8_t)(0xC0 | MIDI_CHANNEL),    // Program Change status
        (uint8_t)(program & 0x7F),         // Program number (0-127)
        0x00                               // Padding
    };
    
    pMidiChar->writeValue(packet, 4, false);
    Serial.printf(">>> Program Change: %d\n", program);
}

// Envoie un message MIDI Clock (F8)
// Le GP-5 peut synchroniser son tempo sur ces messages
// quand Tempo Source = MIDI
void sendMidiClock() {
    if (bleState != STATE_READY || !pMidiChar) return;
    
    // Format BLE MIDI pour Real-Time message
    uint8_t packet[3] = {
        0x80,  // Timestamp high
        0x80,  // Timestamp low
        0xF8   // MIDI Clock (Timing Clock)
    };
    
    pMidiChar->writeValue(packet, 3, false);
}

// Envoie Start (FA) pour démarrer le clock
void sendMidiStart() {
    if (bleState != STATE_READY || !pMidiChar) return;
    
    uint8_t packet[3] = { 0x80, 0x80, 0xFA };
    pMidiChar->writeValue(packet, 3, false);
    Serial.println(">>> MIDI Start");
}

// Envoie Stop (FC) pour arrêter le clock
void sendMidiStop() {
    if (bleState != STATE_READY || !pMidiChar) return;
    
    uint8_t packet[3] = { 0x80, 0x80, 0xFC };
    pMidiChar->writeValue(packet, 3, false);
    Serial.println(">>> MIDI Stop");
}

// Calcule l'intervalle entre les clocks pour un BPM donné
// MIDI Clock: 24 pulses par noire (24 PPQN)
void setBPM(float bpm) {
    if (bpm < MIN_BPM) bpm = MIN_BPM;
    if (bpm > MAX_BPM) bpm = MAX_BPM;
    
    currentBPM = bpm;
    
    // Intervalle en microsecondes entre chaque pulse
    // 1 minute = 60,000,000 us
    // 24 pulses par beat
    // interval = 60,000,000 / (BPM * 24)
    clockIntervalUs = (unsigned long)(60000000.0 / (bpm * 24.0));
    
    Serial.printf("BPM set to %.1f (clock interval: %lu us)\n", bpm, clockIntervalUs);
}

// =============================================================================
// GP-5 SYSEX PRESETS (depuis ton PDF)
// =============================================================================

// Table de lookup SysEx pour presets 50-52 (depuis GP5_SysEx.pdf)
const uint8_t PRESET_SYSEX_50[] = {
    0xF0, 0x0E, 0x09, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x06, 0x01, 0x01, 0x04, 0x03, 0x03, 0x02, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xF7
};

const uint8_t PRESET_SYSEX_51[] = {
    0xF0, 0x0F, 0x0F, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x06, 0x01, 0x01, 0x04, 0x03, 0x03, 0x03, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xF7
};

const uint8_t PRESET_SYSEX_52[] = {
    0xF0, 0x09, 0x0D, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x06, 0x01, 0x01, 0x04, 0x03, 0x03, 0x04, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xF7
};

// Envoie un preset via SysEx (méthode alternative)
void sendPresetSysEx(int preset) {
    if (bleState != STATE_READY || !pMidiChar) return;
    
    const uint8_t* sysex;
    int len;
    
    switch(preset) {
        case 50: sysex = PRESET_SYSEX_50; len = sizeof(PRESET_SYSEX_50); break;
        case 51: sysex = PRESET_SYSEX_51; len = sizeof(PRESET_SYSEX_51); break;
        case 52: sysex = PRESET_SYSEX_52; len = sizeof(PRESET_SYSEX_52); break;
        default: return;
    }
    
    // Format BLE MIDI pour SysEx
    uint8_t packet[4 + 22];  // Header + max sysex
    packet[0] = 0x80;
    packet[1] = 0x80;
    packet[2] = 0x80;
    packet[3] = 0x80;
    memcpy(&packet[4], sysex, len);
    
    pMidiChar->writeValue(packet, 4 + len, false);
    Serial.printf(">>> SysEx Preset: %d\n", preset);
}

// =============================================================================
// TAP TEMPO
// =============================================================================

void processTap() {
    unsigned long now = millis();
    
    // Anti-rebond
    if (now - lastTapTime < MIN_TAP_INTERVAL_MS) return;
    
    // Reset si timeout
    if (now - lastTapTime > TAP_TIMEOUT_MS) {
        tapCount = 0;
        clockRunning = false;
    }
    
    lastTapTime = now;
    
    // Stocker le temps
    tapTimes[tapCount % 4] = now;
    tapCount++;
    
    // Calculer BPM après au moins 2 taps
    if (tapCount >= 2) {
        unsigned long totalInterval = 0;
        int intervals = min(tapCount - 1, 3);
        
        for (int i = 0; i < intervals; i++) {
            int idx = (tapCount - 1 - i) % 4;
            int prevIdx = (tapCount - 2 - i) % 4;
            totalInterval += tapTimes[idx] - tapTimes[prevIdx];
        }
        
        float avgInterval = (float)totalInterval / intervals;
        float bpm = 60000.0 / avgInterval;
        
        // Clamp BPM
        if (bpm >= MIN_BPM && bpm <= MAX_BPM) {
            setBPM(bpm);
            
            // Démarrer le clock MIDI
            if (!clockRunning) {
                sendMidiStart();
                clockRunning = true;
                clockCounter = 0;
            }
            
            updateDisplay();
        }
    }
    
    // Feedback visuel
    tapModeActive = true;
    activeZone = 3;
    activeZoneTime = now;
    drawZone(3, true);
    
    Serial.printf("TAP #%d - BPM: %.1f\n", tapCount, currentBPM);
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
        isCharging = false;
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
    // Barre de status en haut
    gfx->fillRect(0, 0, LCD_WIDTH, 40, BG_COLOR);
    
    readBattery();
    
    // Status BLE
    gfx->setTextSize(2);
    const char* statusText;
    uint16_t statusColor;
    
    switch(bleState) {
        case STATE_READY:
            statusText = "GP-5 OK";
            statusColor = STATUS_OK;
            break;
        case STATE_SCANNING:
        case STATE_DISCONNECTED:
            statusText = "Scanning...";
            statusColor = STATUS_WAIT;
            break;
        default:
            statusText = "Connecting...";
            statusColor = STATUS_WAIT;
    }
    
    gfx->setTextColor(statusColor);
    gfx->setCursor(10, 10);
    gfx->print(statusText);
    
    // Batterie
    char battStr[16];
    if (batteryPercent >= 0) {
        uint16_t battColor = (batteryPercent > 50) ? STATUS_OK : 
                             (batteryPercent > 20) ? STATUS_WAIT : BATTERY_LOW;
        gfx->setTextColor(battColor);
        sprintf(battStr, "%d%%%s", batteryPercent, isCharging ? "+" : "");
    } else {
        gfx->setTextColor(STATUS_OK);
        strcpy(battStr, "USB");
    }
    
    int16_t x1, y1;
    uint16_t w, h;
    gfx->getTextBounds(battStr, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor(LCD_WIDTH - w - 10, 10);
    gfx->print(battStr);
    
    // BPM si clock actif
    if (clockRunning) {
        gfx->setTextColor(ACTIVE_COLOR);
        char bpmStr[16];
        sprintf(bpmStr, "%.0f BPM", currentBPM);
        gfx->getTextBounds(bpmStr, 0, 0, &x1, &y1, &w, &h);
        gfx->setCursor((LCD_WIDTH - w) / 2, 10);
        gfx->print(bpmStr);
    }
}

void drawZone(int zone, bool active) {
    int halfW = LCD_WIDTH / 2;
    int halfH = (LCD_HEIGHT - 40) / 2;
    int startY = 40;
    
    int x = (zone % 2) * halfW;
    int y = startY + (zone / 2) * halfH;
    
    // Couleur de fond
    uint16_t bgColor = active ? (zone == 3 ? TAP_COLOR : ACTIVE_COLOR) : BG_COLOR;
    gfx->fillRect(x + 2, y + 2, halfW - 4, halfH - 4, bgColor);
    
    // Bordure
    gfx->drawRect(x, y, halfW, halfH, LINE_COLOR);
    
    // Texte
    gfx->setTextColor(TEXT_COLOR);
    gfx->setTextSize(3);
    
    const char* label;
    switch(zone) {
        case 0: label = "P50"; break;
        case 1: label = "P51"; break;
        case 2: label = "P52"; break;
        case 3: label = tapModeActive ? "TAP!" : "TAP"; break;
        default: label = "?"; break;
    }
    
    int16_t x1, y1;
    uint16_t w, h;
    gfx->getTextBounds(label, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor(x + (halfW - w) / 2, y + (halfH - h) / 2);
    gfx->print(label);
    
    // Pour la zone TAP, afficher le compteur
    if (zone == 3 && tapCount > 0) {
        gfx->setTextSize(2);
        char tapStr[16];
        sprintf(tapStr, "x%d", tapCount);
        gfx->getTextBounds(tapStr, 0, 0, &x1, &y1, &w, &h);
        gfx->setCursor(x + (halfW - w) / 2, y + halfH - h - 10);
        gfx->print(tapStr);
    }
}

void updateDisplay() {
    gfx->fillScreen(BG_COLOR);
    updateStatusBar();
    
    // Dessiner les 4 zones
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
    if (now - lastTouchTime < TOUCH_DEBOUNCE_MS) return;
    lastTouchTime = now;
    
    // Ignorer la barre de status
    if (touch_y <= 40) return;
    
    // Déterminer la zone touchée
    int halfW = LCD_WIDTH / 2;
    int halfH = (LCD_HEIGHT - 40) / 2;
    int relY = touch_y - 40;
    
    int col = (touch_x < halfW) ? 0 : 1;
    int row = (relY < halfH) ? 0 : 1;
    int zone = row * 2 + col;
    
    Serial.printf("Touch zone: %d (x=%d, y=%d)\n", zone, touch_x, touch_y);
    
    // Traiter l'action
    switch(zone) {
        case 0:
            sendProgramChange(PATCH_ZONE_1);
            break;
        case 1:
            sendProgramChange(PATCH_ZONE_2);
            break;
        case 2:
            sendProgramChange(PATCH_ZONE_3);
            break;
        case 3:
            processTap();
            break;
    }
    
    // Feedback visuel
    if (zone != 3) {  // Zone 3 gérée par processTap()
        activeZone = zone;
        activeZoneTime = now;
        drawZone(zone, true);
    }
}

// =============================================================================
// SETUP
// =============================================================================

void setup() {
    Serial.begin(115200);
    delay(1000);
    
    Serial.println("\n");
    Serial.println("=========================================");
    Serial.println("  GP-5 MIDI Controller - Final Version");
    Serial.println("=========================================");
    Serial.printf("Target: %s\n", GP5_MAC_ADDRESS);
    Serial.println("Patches: P50, P51, P52 + TAP TEMPO");
    Serial.println();
    Serial.println("IMPORTANT: Dans les settings du GP-5:");
    Serial.println("  Settings > MIDI > Tempo Source = MIDI");
    Serial.println("=========================================\n");
    
    WiFi.mode(WIFI_OFF);
    Wire.begin(IIC_SDA, IIC_SCL);
    
    initDisplay();
    initPMU();
    initTouch();
    
    updateDisplay();
    
    initBLE();
    startScan();
    
    setBPM(120.0);  // BPM par défaut
}

// =============================================================================
// LOOP
// =============================================================================

unsigned long lastScan = 0;
#define SCAN_INTERVAL 10000
#define STATE_DELAY 500

void loop() {
    unsigned long now = millis();
    unsigned long nowUs = micros();
    
    // =========== BLE State Machine ===========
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
    
    // =========== MIDI Clock ===========
    // Envoie les pulses de clock pour synchroniser le tempo du GP-5
    static unsigned long lastClockUs = 0;
    if (clockRunning && bleState == STATE_READY) {
        if (nowUs - lastClockUs >= clockIntervalUs) {
            lastClockUs = nowUs;
            sendMidiClock();
            clockCounter++;
            
            // Log tous les 24 pulses (1 beat)
            if (clockCounter % 24 == 0) {
                Serial.printf("♪ Beat %d (%.1f BPM)\n", clockCounter / 24, currentBPM);
            }
        }
    }
    
    // =========== Reset Zone Active ===========
    if (activeZone >= 0 && now - activeZoneTime > 200) {
        int oldZone = activeZone;
        activeZone = -1;
        if (oldZone != 3 || !tapModeActive) {
            drawZone(oldZone, false);
        }
    }
    
    // =========== Tap Tempo Timeout ===========
    if (tapModeActive && now - lastTapTime > TAP_TIMEOUT_MS) {
        tapModeActive = false;
        tapCount = 0;
        // Ne pas arrêter le clock - il continue à tourner
        drawZone(3, false);
    }
    
    // =========== Battery Update ===========
    if (now - lastBatteryUpdate > BATTERY_UPDATE_MS) {
        lastBatteryUpdate = now;
        updateStatusBar();
    }
    
    // =========== Touch ===========
    handleTouch();
    
    delay(1);  // Petit délai pour stabilité
}
