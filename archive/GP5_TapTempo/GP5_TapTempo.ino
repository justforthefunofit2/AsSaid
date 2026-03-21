/*
 * GP-5 TAP TEMPO Controller
 * ESP32-S3-Touch-AMOLED-2.06
 * 
 * UN SEUL GROS BOUTON = TAP TEMPO
 * 
 * Approche: Envoie MIDI Beat Clock (F8) au tempo détecté
 * Le GP-5 synchronise son delay sur ce clock externe
 * 
 * Alternative si clock ne fonctionne pas:
 * Désactiver MIDI_CLOCK_MODE et utiliser la simulation de taps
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

// Si MIDI_CLOCK_MODE = false, utiliser ce CC pour simuler les taps
#define CC_TAP_SIMULATE  93   // CC arbitraire, ajuste si nécessaire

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

#define TOUCH_DEBOUNCE_MS  100

// =============================================================================
// FORWARD DECLARATIONS
// =============================================================================

void updateDisplay();
void flashScreen();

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

// Power
XPowersPMU pmu;
bool pmuOK = false;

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
float currentBPM = 120.0;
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
            USBSerial.println("GP-5 found!");
            pBLEScan->stop();
            targetDevice = new BLEAdvertisedDevice(dev);
            bleState = STATE_FOUND;
            stateChangeTime = millis();
        }
    }
};

class ClientCallback : public BLEClientCallbacks {
    void onConnect(BLEClient* c) {
        USBSerial.println("Connected");
        bleState = STATE_CONNECTED;
        stateChangeTime = millis();
    }
    void onDisconnect(BLEClient* c) {
        USBSerial.println("Disconnected");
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
    USBSerial.println("Scanning...");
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
        USBSerial.println("Connect failed");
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
    
    USBSerial.println("READY!");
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
    USBSerial.println("MIDI Start");
}

void sendMIDIStop() {
    sendMIDIRealtime(0xFC);  // Stop
    USBSerial.println("MIDI Stop");
}

void sendMIDICC(uint8_t cc, uint8_t val) {
    if (bleState != STATE_READY || !pMidiChar) return;
    
    uint8_t packet[5] = { 0x80, 0x80, 0xB0, cc, val };
    pMidiChar->writeValue(packet, 5, false);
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
        USBSerial.println("Tap reset (timeout)");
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
        // 1 beat = 60000/BPM ms
        // 24 clocks per beat
        float beatMs = 60000.0 / currentBPM;
        clockInterval = (unsigned long)(beatMs * 1000.0 / 24.0);  // en microseconds
        
        USBSerial.printf("BPM: %.1f (interval: %lu us)\n", currentBPM, clockInterval);
        
        #if MIDI_CLOCK_MODE
        if (!clockRunning) {
            clockRunning = true;
            sendMIDIStart();
            lastClockTick = micros();
        }
        #else
        // Mode simulation: envoyer un "tap" CC
        sendMIDICC(CC_TAP_SIMULATE, 127);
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
// DISPLAY
// =============================================================================

void initDisplay() {
    if (!gfx->begin()) {
        USBSerial.println("Display fail");
        return;
    }
    gfx->fillScreen(BG_COLOR);
    USBSerial.println("Display OK");
}

void updateDisplay() {
    gfx->fillScreen(TAP_COLOR);
    
    // Status bar en haut
    gfx->fillRect(0, 0, LCD_WIDTH, 30, BG_COLOR);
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
    
    // BPM centré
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
    
    // Indicateur clock
    #if MIDI_CLOCK_MODE
    if (clockRunning) {
        gfx->fillCircle(LCD_WIDTH - 20, 15, 8, STATUS_OK);
    }
    #endif
}

void flashScreen() {
    gfx->fillScreen(TAP_FLASH_COLOR);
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
        USBSerial.println("Touch fail");
        return;
    }
    USBSerial.println("Touch OK");
}

void handleTouch() {
    if (touch.getPoint(&touch_x, &touch_y)) {
        unsigned long now = millis();
        
        if (now - lastTouchTime < TOUCH_DEBOUNCE_MS) return;
        lastTouchTime = now;
        
        // N'importe où sur l'écran = TAP
        if (touch_y > 30) {  // Éviter la barre de status
            processTap();
        }
    }
}

// =============================================================================
// POWER
// =============================================================================

void initPMU() {
    if (pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL)) {
        pmuOK = true;
        pmu.setChargingLedMode(XPOWERS_CHG_LED_ON);
    }
}

// =============================================================================
// SETUP & LOOP
// =============================================================================

void setup() {
    USBSerial.begin(115200);
    delay(1000);
    
    USBSerial.println("\n=== GP-5 TAP TEMPO ===");
    USBSerial.printf("Target: %s\n", GP5_MAC_ADDRESS);
    #if MIDI_CLOCK_MODE
    USBSerial.println("Mode: MIDI Beat Clock");
    #else
    USBSerial.println("Mode: CC Tap Simulation");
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
    
    // Touch handling
    handleTouch();
    
    // Send MIDI clock pulses
    handleMIDIClock();
    
    delayMicroseconds(100);  // Tight loop for clock accuracy
}
