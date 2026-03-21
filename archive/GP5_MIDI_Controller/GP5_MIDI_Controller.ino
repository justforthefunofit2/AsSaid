/*
 * GP-5 MIDI Controller - ESP32-S3-Touch-AMOLED-2.06
 * 
 * GUI: Écran noir divisé en 4 zones égales
 * - Haut-gauche:  Patch #50
 * - Haut-droite:  Patch #51  
 * - Bas-gauche:   Patch #52
 * - Bas-droite:   Tap Tempo
 * 
 * Communication: BLE MIDI vers Valeton GP-5
 * WiFi désactivé pour économie batterie
 */

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>

// === DISPLAY (CO5300 via QSPI) ===
#include "Arduino_DriveBus_Library.h"
#include "pin_config.h"
#include "Arduino_GFX_Library.h"

// === TOUCH (FT3168 via I2C) ===
#include "TouchDrvFT3168.h"

// === BLE MIDI ===
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>

// =============================================================================
// CONFIGURATION
// =============================================================================

// MIDI Program Change numbers pour les 3 patches
#define PATCH_ZONE_1    50   // Haut-gauche
#define PATCH_ZONE_2    51   // Haut-droite
#define PATCH_ZONE_3    52   // Bas-gauche

// MIDI Channel (0 = channel 1)
#define MIDI_CHANNEL    0

// BLE MIDI UUIDs (standard)
#define MIDI_SERVICE_UUID        "03b80e5a-ede8-4b33-a751-6ce34ec4c700"
#define MIDI_CHARACTERISTIC_UUID "7772e5db-3868-4112-a1a9-f2669d106bf3"

// Écran
#define SCREEN_WIDTH   410
#define SCREEN_HEIGHT  502
#define LINE_COLOR     0xFFFF  // Blanc
#define BG_COLOR       0x0000  // Noir
#define HIGHLIGHT_COLOR 0x4208 // Gris foncé pour feedback visuel

// Debounce
#define TOUCH_DEBOUNCE_MS  200
#define TAP_TEMPO_MIN_MS   200
#define TAP_TEMPO_MAX_MS   2000

// =============================================================================
// OBJETS GLOBAUX
// =============================================================================

// Display
Arduino_DataBus *bus = nullptr;
Arduino_GFX *gfx = nullptr;

// Touch
TouchDrvFT3168 touch;
int16_t touch_x, touch_y;
unsigned long lastTouchTime = 0;

// BLE MIDI
BLEServer *pServer = nullptr;
BLECharacteristic *pCharacteristic = nullptr;
bool deviceConnected = false;
bool oldDeviceConnected = false;

// Tap Tempo
unsigned long lastTapTime = 0;
unsigned long tapInterval = 500; // Default 120 BPM

// Zone tracking
int lastZone = -1;

// =============================================================================
// BLE CALLBACKS
// =============================================================================

class ServerCallbacks : public BLEServerCallbacks {
    void onConnect(BLEServer* pServer) {
        deviceConnected = true;
        Serial.println("BLE MIDI: Connecté");
    }
    
    void onDisconnect(BLEServer* pServer) {
        deviceConnected = false;
        Serial.println("BLE MIDI: Déconnecté");
    }
};

// =============================================================================
// FONCTIONS MIDI
// =============================================================================

void sendMIDIProgramChange(uint8_t channel, uint8_t program) {
    if (!deviceConnected) {
        Serial.println("Non connecté - MIDI non envoyé");
        return;
    }
    
    // BLE MIDI packet format: timestamp + status + data
    uint8_t packet[5];
    packet[0] = 0x80; // Timestamp high
    packet[1] = 0x80; // Timestamp low
    packet[2] = 0xC0 | (channel & 0x0F); // Program Change status
    packet[3] = program & 0x7F; // Program number
    
    pCharacteristic->setValue(packet, 4);
    pCharacteristic->notify();
    
    Serial.printf("MIDI PC: Channel %d, Program %d\n", channel + 1, program);
}

void sendMIDIControlChange(uint8_t channel, uint8_t control, uint8_t value) {
    if (!deviceConnected) {
        Serial.println("Non connecté - MIDI non envoyé");
        return;
    }
    
    // BLE MIDI packet: timestamp + CC status + control + value
    uint8_t packet[5];
    packet[0] = 0x80;
    packet[1] = 0x80;
    packet[2] = 0xB0 | (channel & 0x0F); // Control Change status
    packet[3] = control & 0x7F;
    packet[4] = value & 0x7F;
    
    pCharacteristic->setValue(packet, 5);
    pCharacteristic->notify();
    
    Serial.printf("MIDI CC: Channel %d, CC#%d = %d\n", channel + 1, control, value);
}

void sendTapTempo() {
    // Envoie CC#64 (souvent utilisé pour tap tempo) ou CC#80
    // Ajuste selon la config de ta GP-5
    sendMIDIControlChange(MIDI_CHANNEL, 64, 127);
    Serial.println("Tap Tempo envoyé");
}

// =============================================================================
// FONCTIONS DISPLAY
// =============================================================================

void initDisplay() {
    // Initialisation du bus QSPI pour CO5300
    bus = new Arduino_ESP32QSPI(
        LCD_CS,    // CS
        LCD_SCLK,  // SCK
        LCD_SDIO0, // D0
        LCD_SDIO1, // D1
        LCD_SDIO2, // D2
        LCD_SDIO3  // D3
    );
    
    // Initialisation du display CO5300
    gfx = new Arduino_CO5300(bus, LCD_RST, 0 /* rotation */, false /* IPS */,
                              SCREEN_WIDTH, SCREEN_HEIGHT,
                              0, 6, 0, 6);  // Offsets
    
    gfx->begin();
    gfx->fillScreen(BG_COLOR);
    gfx->Display_Brightness(128); // Luminosité moyenne pour économie batterie
    
    Serial.println("Display initialisé");
}

void drawGrid() {
    // Ligne horizontale centrale
    int centerY = SCREEN_HEIGHT / 2;
    gfx->drawFastHLine(0, centerY, SCREEN_WIDTH, LINE_COLOR);
    gfx->drawFastHLine(0, centerY - 1, SCREEN_WIDTH, LINE_COLOR); // Double épaisseur
    
    // Ligne verticale centrale
    int centerX = SCREEN_WIDTH / 2;
    gfx->drawFastVLine(centerX, 0, SCREEN_HEIGHT, LINE_COLOR);
    gfx->drawFastVLine(centerX - 1, 0, SCREEN_HEIGHT, LINE_COLOR); // Double épaisseur
    
    Serial.println("Grille dessinée");
}

void drawZoneLabels() {
    gfx->setTextColor(LINE_COLOR);
    gfx->setTextSize(2);
    
    int qW = SCREEN_WIDTH / 4;
    int qH = SCREEN_HEIGHT / 4;
    
    // Zone 0: Haut-gauche - Patch 50
    gfx->setCursor(qW - 30, qH);
    gfx->print("P50");
    
    // Zone 1: Haut-droite - Patch 51
    gfx->setCursor(qW * 3 - 30, qH);
    gfx->print("P51");
    
    // Zone 2: Bas-gauche - Patch 52
    gfx->setCursor(qW - 30, qH * 3);
    gfx->print("P52");
    
    // Zone 3: Bas-droite - Tap Tempo
    gfx->setCursor(qW * 3 - 30, qH * 3);
    gfx->print("TAP");
}

void highlightZone(int zone) {
    int halfW = SCREEN_WIDTH / 2;
    int halfH = SCREEN_HEIGHT / 2;
    int x = 0, y = 0;
    
    switch(zone) {
        case 0: x = 2; y = 2; break;
        case 1: x = halfW + 2; y = 2; break;
        case 2: x = 2; y = halfH + 2; break;
        case 3: x = halfW + 2; y = halfH + 2; break;
    }
    
    // Flash feedback
    gfx->fillRect(x, y, halfW - 4, halfH - 4, HIGHLIGHT_COLOR);
    delay(50);
    gfx->fillRect(x, y, halfW - 4, halfH - 4, BG_COLOR);
    
    // Redessiner les labels après le flash
    drawZoneLabels();
}

// =============================================================================
// FONCTIONS TOUCH
// =============================================================================

void initTouch() {
    // I2C pour le touch controller FT3168
    Wire.begin(IIC_SDA, IIC_SCL);
    
    // Initialisation FT3168
    if (!touch.begin(Wire, FT3168_SLAVE_ADDRESS, IIC_SDA, IIC_SCL)) {
        Serial.println("Touch init FAILED!");
        return;
    }
    
    Serial.println("Touch FT3168 initialisé");
}

int getTouchedZone(int16_t x, int16_t y) {
    // Détermine quelle zone est touchée (0-3)
    int halfW = SCREEN_WIDTH / 2;
    int halfH = SCREEN_HEIGHT / 2;
    
    if (y < halfH) {
        // Moitié supérieure
        return (x < halfW) ? 0 : 1;
    } else {
        // Moitié inférieure
        return (x < halfW) ? 2 : 3;
    }
}

void handleTouch() {
    uint8_t touchCount = touch.getPoint(&touch_x, &touch_y);
    
    if (touchCount > 0) {
        unsigned long now = millis();
        
        // Debounce
        if (now - lastTouchTime < TOUCH_DEBOUNCE_MS) {
            return;
        }
        lastTouchTime = now;
        
        int zone = getTouchedZone(touch_x, touch_y);
        
        Serial.printf("Touch: x=%d, y=%d, zone=%d\n", touch_x, touch_y, zone);
        
        // Feedback visuel
        highlightZone(zone);
        
        // Action selon la zone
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
                // Tap Tempo
                sendTapTempo();
                
                // Calculer et afficher le tempo
                if (lastTapTime > 0) {
                    unsigned long interval = now - lastTapTime;
                    if (interval >= TAP_TEMPO_MIN_MS && interval <= TAP_TEMPO_MAX_MS) {
                        tapInterval = interval;
                        int bpm = 60000 / tapInterval;
                        Serial.printf("Tempo: %d BPM\n", bpm);
                    }
                }
                lastTapTime = now;
                break;
        }
        
        lastZone = zone;
    }
}

// =============================================================================
// FONCTIONS BLE
// =============================================================================

void initBLE() {
    Serial.println("Initialisation BLE MIDI...");
    
    BLEDevice::init("GP5-MIDI-Controller");
    
    pServer = BLEDevice::createServer();
    pServer->setCallbacks(new ServerCallbacks());
    
    BLEService *pService = pServer->createService(MIDI_SERVICE_UUID);
    
    pCharacteristic = pService->createCharacteristic(
        MIDI_CHARACTERISTIC_UUID,
        BLECharacteristic::PROPERTY_READ   |
        BLECharacteristic::PROPERTY_WRITE  |
        BLECharacteristic::PROPERTY_NOTIFY |
        BLECharacteristic::PROPERTY_WRITE_NR
    );
    
    pCharacteristic->addDescriptor(new BLE2902());
    
    pService->start();
    
    BLEAdvertising *pAdvertising = BLEDevice::getAdvertising();
    pAdvertising->addServiceUUID(MIDI_SERVICE_UUID);
    pAdvertising->setScanResponse(true);
    pAdvertising->setMinPreferred(0x06);
    pAdvertising->setMinPreferred(0x12);
    BLEDevice::startAdvertising();
    
    Serial.println("BLE MIDI prêt - En attente de connexion...");
}

void handleBLEConnection() {
    // Gestion reconnexion
    if (!deviceConnected && oldDeviceConnected) {
        delay(500);
        pServer->startAdvertising();
        Serial.println("Advertising redémarré");
        oldDeviceConnected = deviceConnected;
    }
    
    if (deviceConnected && !oldDeviceConnected) {
        oldDeviceConnected = deviceConnected;
    }
}

// =============================================================================
// SETUP & LOOP
// =============================================================================

void setup() {
    Serial.begin(115200);
    delay(1000);
    
    Serial.println("\n========================================");
    Serial.println("  GP-5 MIDI Controller - Starting...");
    Serial.println("========================================\n");
    
    // Désactiver WiFi pour économie batterie
    WiFi.mode(WIFI_OFF);
    Serial.println("WiFi désactivé");
    
    // Init Display
    initDisplay();
    drawGrid();
    drawZoneLabels();
    
    // Init Touch
    initTouch();
    
    // Init BLE MIDI
    initBLE();
    
    Serial.println("\n========================================");
    Serial.println("  Initialisation complète!");
    Serial.println("  Zones: P50 | P51");
    Serial.println("         P52 | TAP");
    Serial.println("========================================\n");
}

void loop() {
    // Gestion connexion BLE
    handleBLEConnection();
    
    // Lecture touch
    handleTouch();
    
    // Petit délai pour éviter surcharge CPU
    delay(10);
}
