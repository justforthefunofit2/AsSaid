/*
 * GP-5 MIDI Controller - ESP32-S3-Touch-AMOLED-2.06
 */

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include "HWCDC.h"
#include "Arduino_GFX_Library.h"
#include "pin_config.h"
#include "TouchDrvFT6X36.hpp"
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>

#define PATCH_ZONE_1    50
#define PATCH_ZONE_2    51
#define PATCH_ZONE_3    52
#define MIDI_CHANNEL    0
#define MIDI_SERVICE_UUID        "03b80e5a-ede8-4b33-a751-6ce34ec4c700"
#define MIDI_CHARACTERISTIC_UUID "7772e5db-3868-4112-a1a9-f2669d106bf3"
#define SCREEN_WIDTH   LCD_WIDTH
#define SCREEN_HEIGHT  LCD_HEIGHT
#define LINE_COLOR     0xFFFF
#define BG_COLOR       0x0000
#define HIGHLIGHT_COLOR 0x4208
#define TOUCH_DEBOUNCE_MS  200

HWCDC USBSerial;

Arduino_DataBus *bus = new Arduino_ESP32QSPI(
    LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);

Arduino_GFX *gfx = new Arduino_CO5300(bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 22, 0, 0, 0);

TouchDrvFT6X36 touch;
int16_t touch_x, touch_y;
unsigned long lastTouchTime = 0;

BLEServer *pServer = nullptr;
BLECharacteristic *pCharacteristic = nullptr;
bool deviceConnected = false;
bool oldDeviceConnected = false;

class ServerCallbacks : public BLEServerCallbacks {
    void onConnect(BLEServer* pServer) { deviceConnected = true; }
    void onDisconnect(BLEServer* pServer) { deviceConnected = false; }
};

void sendMIDIProgramChange(uint8_t channel, uint8_t program) {
    if (!deviceConnected) return;
    uint8_t packet[4] = {0x80, 0x80, (uint8_t)(0xC0 | (channel & 0x0F)), (uint8_t)(program & 0x7F)};
    pCharacteristic->setValue(packet, 4);
    pCharacteristic->notify();
    USBSerial.printf("MIDI PC: %d\n", program);
}

void sendTapTempo() {
    if (!deviceConnected) return;
    uint8_t packet[5] = {0x80, 0x80, (uint8_t)(0xB0 | MIDI_CHANNEL), 64, 127};
    pCharacteristic->setValue(packet, 5);
    pCharacteristic->notify();
    USBSerial.println("Tap Tempo");
}

void drawGrid() {
    gfx->drawFastHLine(0, SCREEN_HEIGHT/2, SCREEN_WIDTH, LINE_COLOR);
    gfx->drawFastVLine(SCREEN_WIDTH/2, 0, SCREEN_HEIGHT, LINE_COLOR);
}

void drawZoneLabels() {
    gfx->setTextColor(LINE_COLOR);
    gfx->setTextSize(3);
    gfx->setCursor(SCREEN_WIDTH/4-30, SCREEN_HEIGHT/4); gfx->print("P50");
    gfx->setCursor(SCREEN_WIDTH*3/4-30, SCREEN_HEIGHT/4); gfx->print("P51");
    gfx->setCursor(SCREEN_WIDTH/4-30, SCREEN_HEIGHT*3/4); gfx->print("P52");
    gfx->setCursor(SCREEN_WIDTH*3/4-30, SCREEN_HEIGHT*3/4); gfx->print("TAP");
}

void initTouch() {
    pinMode(TP_RESET, OUTPUT);
    digitalWrite(TP_RESET, LOW); delay(10);
    digitalWrite(TP_RESET, HIGH); delay(50);
    Wire.begin(IIC_SDA, IIC_SCL);
    touch.setPins(TP_RESET, TP_INT);
    touch.begin(Wire, 0x38, IIC_SDA, IIC_SCL);
}

void initBLE() {
    BLEDevice::init("GP5-MIDI-Controller");
    pServer = BLEDevice::createServer();
    pServer->setCallbacks(new ServerCallbacks());
    BLEService *pService = pServer->createService(MIDI_SERVICE_UUID);
    pCharacteristic = pService->createCharacteristic(MIDI_CHARACTERISTIC_UUID,
        BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE |
        BLECharacteristic::PROPERTY_NOTIFY | BLECharacteristic::PROPERTY_WRITE_NR);
    pCharacteristic->addDescriptor(new BLE2902());
    pService->start();
    BLEDevice::getAdvertising()->addServiceUUID(MIDI_SERVICE_UUID);
    BLEDevice::getAdvertising()->start();
}

void setup() {
    USBSerial.begin(115200);
    WiFi.mode(WIFI_OFF);
    gfx->begin();
    gfx->fillScreen(BG_COLOR);
    drawGrid();
    drawZoneLabels();
    initTouch();
    initBLE();
    USBSerial.println("Ready!");
}

void loop() {
    if (!deviceConnected && oldDeviceConnected) {
        delay(500);
        pServer->startAdvertising();
        oldDeviceConnected = false;
    }
    if (deviceConnected && !oldDeviceConnected) oldDeviceConnected = true;
    
    if (touch.getPoint(&touch_x, &touch_y)) {
        if (millis() - lastTouchTime > TOUCH_DEBOUNCE_MS) {
            lastTouchTime = millis();
            int zone = (touch_y < SCREEN_HEIGHT/2) ? 
                       ((touch_x < SCREEN_WIDTH/2) ? 0 : 1) : 
                       ((touch_x < SCREEN_WIDTH/2) ? 2 : 3);
            USBSerial.printf("Zone: %d\n", zone);
            if (zone == 0) sendMIDIProgramChange(MIDI_CHANNEL, PATCH_ZONE_1);
            else if (zone == 1) sendMIDIProgramChange(MIDI_CHANNEL, PATCH_ZONE_2);
            else if (zone == 2) sendMIDIProgramChange(MIDI_CHANNEL, PATCH_ZONE_3);
            else sendTapTempo();
        }
    }
    delay(10);
}