/*
 * GP-5 MIDI Controller - ESP32-S3-Touch-AMOLED-2.06
 * 
 * MODE CLIENT BLE - Se connecte automatiquement à la GP-5
 * 
 * GUI: Écran noir divisé en 4 zones égales
 * - Haut-gauche:  Patch #50
 * - Haut-droite:  Patch #51  
 * - Bas-gauche:   Patch #52
 * - Bas-droite:   Tap Tempo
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
// CONFIGURATION
// =============================================================================

// Adresse MAC de la GP-5
#define GP5_MAC_ADDRESS "c7:4f:83:98:b5:c6"

// MIDI Program Change numbers
#define PATCH_ZONE_1    50
#define PATCH_ZONE_2    51
#define PATCH_ZONE_3    52
#define MIDI_CHANNEL    1

// BLE MIDI UUIDs (standard)
static BLEUUID MIDI_SERVICE_UUID("03b80e5a-ede8-4b33-a751-6ce34ec4c700");
static BLEUUID MIDI_CHAR_UUID("7772e5db-3868-4112-a1a9-f2669d106bf3");

// Écran
#define SCREEN_WIDTH   LCD_WIDTH
#define SCREEN_HEIGHT  LCD_HEIGHT
#define LINE_COLOR     0xFFFF
#define BG_COLOR       0x0000
#define HIGHLIGHT_COLOR 0x4208
#define STATUS_COLOR   0x07E0  // Vert pour connecté
#define ERROR_COLOR    0xF800  // Rouge pour déconnecté
#define BATTERY_COLOR  0xFFE0  // Jaune pour batterie

// Debounce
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
#define BATTERY_UPDATE_INTERVAL 120000  // Update toutes les 2 sminutes

// BLE Client
BLEClient* pClient = nullptr;
BLERemoteCharacteristic* pMidiCharacteristic = nullptr;
BLEScan* pBLEScan = nullptr;

bool deviceConnected = false;
bool doConnect = false;
bool doScan = true;
BLEAdvertisedDevice* targetDevice = nullptr;

// =============================================================================
// BLE SCAN CALLBACK
// =============================================================================

class MyAdvertisedDeviceCallbacks : public BLEAdvertisedDeviceCallbacks {
    void onResult(BLEAdvertisedDevice advertisedDevice) {
        String deviceAddress = advertisedDevice.getAddress().toString().c_str();
        deviceAddress.toLowerCase();
        
        USBSerial.printf("Device trouvé: %s", deviceAddress.c_str());
        if (advertisedDevice.haveName()) {
            USBSerial.printf(" [%s]", advertisedDevice.getName().c_str());
        }
        USBSerial.println();
        
        // Comparer avec l'adresse MAC de la GP-5
        String targetMAC = GP5_MAC_ADDRESS;
        targetMAC.toLowerCase();
        
        if (deviceAddress == targetMAC) {
            USBSerial.println("*** GP-5 TROUVÉE! ***");
            pBLEScan->stop();
            targetDevice = new BLEAdvertisedDevice(advertisedDevice);
            doConnect = true;
            doScan = false;
        }
    }
};

// =============================================================================
// BLE CLIENT CALLBACK
// =============================================================================

class MyClientCallback : public BLEClientCallbacks {
    void onConnect(BLEClient* pclient) {
        USBSerial.println("BLE: Connecté à GP-5!");
        deviceConnected = true;
        updateStatusDisplay();
    }

    void onDisconnect(BLEClient* pclient) {
        USBSerial.println("BLE: Déconnecté de GP-5");
        deviceConnected = false;
        pMidiCharacteristic = nullptr;
        doScan = true;
        updateStatusDisplay();
    }
};

// =============================================================================
// FONCTIONS POWER MANAGEMENT
// =============================================================================

void initPMU() {
    if (pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL)) {
        pmuInitialized = true;
        USBSerial.println("AXP2101 PMU OK");
        
        // Configuration basique
        pmu.setChargingLedMode(XPOWERS_CHG_LED_ON);
    } else {
        pmuInitialized = false;
        USBSerial.println("AXP2101 PMU non trouvé");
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

bool connectToGP5() {
    if (targetDevice == nullptr) return false;
    
    USBSerial.println("Connexion à GP-5...");
    
    pClient = BLEDevice::createClient();
    pClient->setClientCallbacks(new MyClientCallback());
    
    if (!pClient->connect(targetDevice)) {
        USBSerial.println("Échec connexion!");
        return false;
    }
    
    USBSerial.println("Connecté! Recherche service MIDI...");
    
    BLERemoteService* pRemoteService = pClient->getService(MIDI_SERVICE_UUID);
    if (pRemoteService == nullptr) {
        USBSerial.println("Service MIDI non trouvé!");
        pClient->disconnect();
        return false;
    }
    
    USBSerial.println("Service MIDI trouvé!");
    
    pMidiCharacteristic = pRemoteService->getCharacteristic(MIDI_CHAR_UUID);
    if (pMidiCharacteristic == nullptr) {
        USBSerial.println("Caractéristique MIDI non trouvée!");
        pClient->disconnect();
        return false;
    }
    
    USBSerial.println("Prêt!");
    deviceConnected = true;
    return true;
}

void startBLEScan() {
    USBSerial.println("Scan BLE pour GP-5...");
    updateStatusDisplay();
    pBLEScan->start(5, false);
}

void initBLE() {
    USBSerial.println("Initialisation BLE Client...");
    
    BLEDevice::init("GP5-Controller");
    
    pBLEScan = BLEDevice::getScan();
    pBLEScan->setAdvertisedDeviceCallbacks(new MyAdvertisedDeviceCallbacks());
    pBLEScan->setActiveScan(true);
    pBLEScan->setInterval(100);
    pBLEScan->setWindow(99);
    
    USBSerial.println("BLE Client prêt");
}

// =============================================================================
// FONCTIONS MIDI
// =============================================================================

void sendMIDIProgramChange(uint8_t channel, uint8_t program) {
    if (!deviceConnected || pMidiCharacteristic == nullptr) {
        USBSerial.println("Non connecté - MIDI non envoyé");
        return;
    }
    
    uint8_t packet[4];
    packet[0] = 0x80;
    packet[1] = 0x80;
    packet[2] = 0xC0 | (channel & 0x0F);
    packet[3] = program & 0x7F;
    
    pMidiCharacteristic->writeValue(packet, 4, false);
    
    USBSerial.printf("MIDI PC: %d\n", program);
}

void sendMIDIControlChange(uint8_t channel, uint8_t control, uint8_t value) {
    if (!deviceConnected || pMidiCharacteristic == nullptr) {
        USBSerial.println("Non connecté - MIDI non envoyé");
        return;
    }
    
    uint8_t packet[5];
    packet[0] = 0x80;
    packet[1] = 0x80;
    packet[2] = 0xB0 | (channel & 0x0F);
    packet[3] = control & 0x7F;
    packet[4] = value & 0x7F;
    
    pMidiCharacteristic->writeValue(packet, 5, false);
    
    USBSerial.printf("MIDI CC: %d = %d\n", control, value);
}

void sendTapTempo() {
    sendMIDIControlChange(MIDI_CHANNEL, 64, 127);
    USBSerial.println("Tap Tempo");
}

// =============================================================================
// FONCTIONS DISPLAY
// =============================================================================

void initDisplay() {
    if (!gfx->begin()) {
        USBSerial.println("Display init failed!");
        return;
    }
    gfx->fillScreen(BG_COLOR);
    USBSerial.println("Display OK");
}

void drawGrid() {
    // Décalé de 25px pour la barre de status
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
    
    // Zone 0: Haut-gauche
    gfx->setCursor(qW - 30, 25 + zoneHeight);
    gfx->print("P50");
    
    // Zone 1: Haut-droite
    gfx->setCursor(qW * 3 - 30, 25 + zoneHeight);
    gfx->print("P51");
    
    // Zone 2: Bas-gauche
    gfx->setCursor(qW - 30, 25 + zoneHeight * 3);
    gfx->print("P52");
    
    // Zone 3: Bas-droite
    gfx->setCursor(qW * 3 - 30, 25 + zoneHeight * 3);
    gfx->print("TAP");
}

void updateBatteryDisplay() {
    batteryPercent = getBatteryPercent();
    bool charging = isCharging();
    
    // Zone batterie au centre-haut
    gfx->fillRect(SCREEN_WIDTH/2 - 40, 2, 80, 18, BG_COLOR);
    
    gfx->setTextSize(2);
    gfx->setCursor(SCREEN_WIDTH/2 - 35, 4);
    
    if (batteryPercent >= 0) {
        // Couleur selon niveau
        if (batteryPercent > 50) {
            gfx->setTextColor(STATUS_COLOR);  // Vert
        } else if (batteryPercent > 20) {
            gfx->setTextColor(BATTERY_COLOR); // Jaune
        } else {
            gfx->setTextColor(ERROR_COLOR);   // Rouge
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
    // Effacer la barre de status (gauche)
    gfx->fillRect(0, 2, SCREEN_WIDTH/2 - 45, 18, BG_COLOR);
    
    gfx->setTextSize(1);
    gfx->setCursor(5, 7);
    
    if (deviceConnected) {
        gfx->setTextColor(STATUS_COLOR);
        gfx->print("GP-5 CONNECTED");
    } else {
        gfx->setTextColor(ERROR_COLOR);
        gfx->print("SCANNING...");
    }
    
    // Mettre à jour batterie aussi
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
    
    Wire.begin(IIC_SDA, IIC_SCL);
    touch.setPins(TP_RESET, TP_INT);
    
    if (!touch.begin(Wire, 0x38, IIC_SDA, IIC_SCL)) {
        USBSerial.println("Touch init failed!");
        return;
    }
    USBSerial.println("Touch OK");
}

int getTouchedZone(int16_t x, int16_t y) {
    // Ignorer la barre de status (y < 25)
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
        if (zone < 0) return;  // Touch dans la barre de status
        
        USBSerial.printf("Zone: %d\n", zone);
        
        highlightZone(zone);
        
        switch(zone) {
            case 0:
                sendMIDIProgramChange(MIDI_CHANNEL, PATCH_ZONE_1);
                break;
            case 1:
                sendMIDIProgramChange(MIDI_CHANNEL, PATCH_ZONE_2);
                break;
            case 2:
                sendMIDIProgramChange(MIDI_CHANNEL, PATCH_ZONE_3);
                break;
            case 3:
                sendTapTempo();
                break;
        }
    }
}

// =============================================================================
// SETUP & LOOP
// =============================================================================

void setup() {
    USBSerial.begin(115200);
    delay(1000);
    
    USBSerial.println("\n========================================");
    USBSerial.println("  GP-5 MIDI Controller - CLIENT MODE");
    USBSerial.printf("  Target: %s\n", GP5_MAC_ADDRESS);
    USBSerial.println("========================================\n");
    
    WiFi.mode(WIFI_OFF);
    
    // I2C pour PMU et Touch
    Wire.begin(IIC_SDA, IIC_SCL);
    
    initDisplay();
    initPMU();
    
    // Dessiner l'interface
    drawGrid();
    drawZoneLabels();
    updateStatusDisplay();
    
    initTouch();
    initBLE();
    
    // Premier scan
    startBLEScan();
    
    USBSerial.println("Ready - Scanning for GP-5...");
}

unsigned long lastScanTime = 0;
#define SCAN_INTERVAL 10000

void loop() {
    unsigned long now = millis();
    
    // Tentative de connexion si device trouvé
    if (doConnect) {
        if (connectToGP5()) {
            USBSerial.println("Connexion réussie!");
            updateStatusDisplay();
        } else {
            USBSerial.println("Connexion échouée, re-scan...");
            doScan = true;
        }
        doConnect = false;
    }
    
    // Re-scanner si non connecté
    if (!deviceConnected && doScan) {
        if (now - lastScanTime > SCAN_INTERVAL) {
            lastScanTime = now;
            startBLEScan();
        }
    }
    
    // Update batterie périodique
    if (now - lastBatteryUpdate > BATTERY_UPDATE_INTERVAL) {
        lastBatteryUpdate = now;
        updateBatteryDisplay();
    }
    
    // Gestion du touch
    handleTouch();
    
    delay(10);
}
