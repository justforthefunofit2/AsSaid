/*
 * GP-5 BLE MIDI Controller
 * ESP32-S3-Touch-AMOLED-2.06
 *
 * Architecture: ESP32 = BLE CLIENT — connects to GP-5 (which is the server)
 * Protocol: proprietary SysEx only — GP-5 ignores standard PC/CC/Clock
 *
 * Key fix vs previous attempts: notifications MUST be subscribed after
 * connecting, even when only writing. The GP-5 uses the subscription as
 * a signal that a valid MIDI connection is established. Without it all
 * writes are silently ignored.
 *
 * Tap tempo: 2 taps → interval in ms → sent as SysEx delay time
 * SysEx formula reverse-engineered from nRF Connect capture:
 *   raw = (delay_ms - 20) / 1.95 + 696
 *   b40 = raw >> 8, b37 = (raw >> 4) & 0x0F, b38 = raw & 0x0F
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
// CONFIG
// =============================================================================

#define GP5_MAC_ADDRESS     "c7:4f:83:98:b5:c6"

#define MIN_DELAY_MS        20
#define MAX_DELAY_MS        800
#define TAP_TIMEOUT_MS      2500
#define TOUCH_DEBOUNCE_MS   80

static BLEUUID MIDI_SERVICE_UUID("03b80e5a-ede8-4b33-a751-6ce34ec4c700");
static BLEUUID MIDI_CHAR_UUID("7772e5db-3868-4112-a1a9-f2669d106bf3");

// Colours (RGB565)
#define BG_COLOR        0x0000  // black
#define TAP_IDLE_COLOR  0x1082  // dark grey
#define TAP_FLASH_COLOR 0xF800  // red
#define TEXT_COLOR      0xFFFF  // white
#define STATUS_OK       0x07E0  // green
#define STATUS_WAIT     0xFD20  // orange
#define STATUS_ERR      0xF800  // red

// =============================================================================
// GLOBALS
// =============================================================================

// --- Display ---
Arduino_DataBus *bus = new Arduino_ESP32QSPI(
    LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_GFX *gfx = new Arduino_CO5300(bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 22, 0, 0, 0);

// --- Touch ---
TouchDrvFT6X36 touch;
int16_t touch_x, touch_y;
unsigned long lastTouchTime = 0;

// --- Power ---
XPowersPMU pmu;
bool pmuOK = false;
int batteryPercent = -1;
bool isCharging = false;
unsigned long lastBatteryUpdate = 0;
#define BATTERY_UPDATE_MS 10000

// --- BLE ---
BLEClient*               pClient      = nullptr;
BLERemoteCharacteristic* pMidiChar    = nullptr;
BLEScan*                 pBLEScan     = nullptr;
BLEAdvertisedDevice*     targetDevice = nullptr;

enum BLEState {
    BLE_SCANNING,
    BLE_FOUND,
    BLE_CONNECTING,
    BLE_CONNECTED,
    BLE_READY,
    BLE_DISCONNECTED
};
BLEState bleState = BLE_SCANNING;
unsigned long stateChangeTime = 0;

// --- Tap tempo ---
unsigned long tap1Time       = 0;
bool          waitingTap2    = false;
float         currentBPM     = 120.0f;
int           currentDelayMs = 500;
bool          tempoSent      = false;

// =============================================================================
// FORWARD DECLARATIONS
// =============================================================================

void updateDisplay();
void updateStatusBar();

// =============================================================================
// BLE NOTIFY CALLBACK
// Called when GP-5 sends MIDI data to us. Subscribing is mandatory —
// the GP-5 uses it as a signal that a valid MIDI connection is established.
// =============================================================================

static void notifyCallback(
    BLERemoteCharacteristic* pChar,
    uint8_t* pData, size_t length, bool isNotify)
{
    Serial.printf("GP-5 notify: %d bytes:", (int)length);
    for (size_t i = 0; i < length; i++) Serial.printf(" %02X", pData[i]);
    Serial.println();
}

// =============================================================================
// BLE CALLBACKS
// =============================================================================

class ScanCallback : public BLEAdvertisedDeviceCallbacks {
    void onResult(BLEAdvertisedDevice dev) {
        String addr = dev.getAddress().toString().c_str();
        addr.toLowerCase();
        if (addr == String(GP5_MAC_ADDRESS)) {
            Serial.println("GP-5 found!");
            pBLEScan->stop();
            targetDevice = new BLEAdvertisedDevice(dev);
            bleState = BLE_FOUND;
            stateChangeTime = millis();
        }
    }
};

class ClientCallback : public BLEClientCallbacks {
    void onConnect(BLEClient* c) {
        Serial.println("BLE connected");
        bleState = BLE_CONNECTED;
        stateChangeTime = millis();
    }
    void onDisconnect(BLEClient* c) {
        Serial.println("BLE disconnected");
        bleState = BLE_DISCONNECTED;
        pMidiChar = nullptr;
        stateChangeTime = millis();
        updateDisplay();
    }
};

// =============================================================================
// BLE STATE MACHINE ACTIONS
// =============================================================================

void startScan() {
    Serial.println("Scanning for GP-5...");
    bleState = BLE_SCANNING;
    stateChangeTime = millis();
    updateDisplay();
    pBLEScan->clearResults();
    pBLEScan->start(5, false);
}

bool doConnect() {
    if (!targetDevice) return false;
    if (pClient) { delete pClient; pClient = nullptr; }

    pClient = BLEDevice::createClient();
    pClient->setClientCallbacks(new ClientCallback());

    Serial.println("Connecting...");
    bleState = BLE_CONNECTING;
    updateDisplay();

    if (!pClient->connect(targetDevice)) {
        Serial.println("Connection failed");
        return false;
    }
    return true;
}

bool doDiscoverAndSubscribe() {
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

    // *** THE CRITICAL FIX ***
    // Subscribe to notifications before sending anything.
    // The GP-5 uses this subscription as the handshake that enables writes.
    if (pMidiChar->canNotify()) {
        pMidiChar->registerForNotify(notifyCallback);
        Serial.println("Subscribed to notifications — GP-5 should now accept writes");
    } else {
        Serial.println("WARNING: characteristic cannot notify");
    }

    delay(200);  // give GP-5 time to process the subscription

    Serial.println("=== GP-5 READY ===");
    bleState = BLE_READY;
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
// SYSEX SEND
// BLE MIDI framing: [header 0x80] [timestamp 0x80] [F0 ... F7]
// =============================================================================

void sendSysEx(const uint8_t* sysexBody, int bodyLen) {
    if (bleState != BLE_READY || !pMidiChar) {
        Serial.println("Not ready — SysEx not sent");
        return;
    }

    // 2-byte BLE MIDI header + sysex body (F0 ... F7)
    int pktLen = 2 + bodyLen;
    uint8_t* pkt = new uint8_t[pktLen];
    pkt[0] = 0x80;  // BLE MIDI header
    pkt[1] = 0x80;  // BLE MIDI timestamp
    memcpy(&pkt[2], sysexBody, bodyLen);

    Serial.print("TX: ");
    for (int i = 0; i < pktLen; i++) Serial.printf("%02X ", pkt[i]);
    Serial.println();

    pMidiChar->writeValue(pkt, pktLen, false);
    delete[] pkt;

    delay(30);
}

// =============================================================================
// GP-5 DELAY TIME SYSEX
//
// Captured reference (20 ms):
//   F0 07 0B 00 01 00 00 00 0E 01 01 04 08 00 07
//   00 00 00 00 00 00 00 01 00 00 00 00 00 00 00 00
//   00 00 0B 08 04 02 F7
//
// Encoding:
//   raw  = (delay_ms - 20) / 1.95 + 696
//   b37  = (raw >> 4) & 0x0F
//   b38  =  raw       & 0x0F
//   b40  =  raw >> 8
//
// Checksum = XOR of body bytes [3]..[36], split into nibbles at [1] and [2].
// =============================================================================

void sendDelayTimeSysEx(int delayMs) {
    delayMs = constrain(delayMs, MIN_DELAY_MS, MAX_DELAY_MS);

    int raw    = (int)((delayMs - 20) / 1.95f + 696.5f);
    uint8_t b40 = (raw >> 8) & 0xFF;
    uint8_t b37 = (raw >> 4) & 0x0F;
    uint8_t b38 =  raw       & 0x0F;

    uint8_t body[38] = {
        0xF0,                                               // [0]  SysEx start
        0x00, 0x00,                                         // [1-2] checksum
        0x00, 0x01, 0x00, 0x00, 0x00,                      // [3-7]
        0x0E, 0x01, 0x01, 0x04, 0x08, 0x00, 0x07,          // [8-14]
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,          // [15-21]
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // [22-30]
        0x00, 0x00,                                         // [31-32]
        b37, b38,                                           // [33-34]
        0x04,                                               // [35]
        b40,                                                // [36]
        0xF7                                                // [37]  SysEx end
    };

    uint8_t chk = 0;
    for (int i = 3; i <= 36; i++) chk ^= body[i];
    body[1] = (chk >> 4) & 0x0F;
    body[2] =  chk       & 0x0F;

    float bpm = 60000.0f / delayMs;
    Serial.printf("Delay: %d ms = %.1f BPM (raw=%d b40=%02X b37=%X b38=%X chk=%02X%02X)\n",
                  delayMs, bpm, raw, b40, b37, b38, body[1], body[2]);

    sendSysEx(body, 38);
}

// =============================================================================
// TAP TEMPO
// Tap 1 sets reference. Tap 2 measures interval, sends SysEx, and becomes
// the new tap 1 so further taps keep refining without restarting.
// =============================================================================

void processTap() {
    unsigned long now = millis();

    if (waitingTap2 && (now - tap1Time) > TAP_TIMEOUT_MS) {
        waitingTap2 = false;
        tempoSent   = false;
        Serial.println("Tap timeout — restarted");
    }

    if (!waitingTap2) {
        tap1Time    = now;
        waitingTap2 = true;
        tempoSent   = false;
        Serial.println("Tap 1");
    } else {
        unsigned long interval = now - tap1Time;
        Serial.printf("Tap 2 — %lu ms\n", interval);

        currentDelayMs = constrain((int)interval, MIN_DELAY_MS, MAX_DELAY_MS);
        currentBPM     = 60000.0f / currentDelayMs;

        sendDelayTimeSysEx(currentDelayMs);
        tempoSent = true;
        tap1Time  = now;  // next tap refines further
    }

    gfx->fillRect(0, 50, LCD_WIDTH, LCD_HEIGHT - 50, TAP_FLASH_COLOR);
    delay(25);
    updateDisplay();
}

// =============================================================================
// POWER
// =============================================================================

void initPMU() {
    pmuOK = pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
    if (pmuOK) pmu.setChargingLedMode(XPOWERS_CHG_LED_CTRL_CHG);
    Serial.printf("PMU: %s\n", pmuOK ? "OK" : "not found");
}

void readBattery() {
    if (!pmuOK) { batteryPercent = -1; return; }
    batteryPercent = pmu.isBatteryConnect() ? pmu.getBatteryPercent() : -1;
    isCharging     = pmu.isCharging();
}

// =============================================================================
// DISPLAY
// =============================================================================

void updateStatusBar() {
    gfx->fillRect(0, 0, LCD_WIDTH, 50, BG_COLOR);
    readBattery();

    const char* statusTxt;
    uint16_t    statusCol;
    switch (bleState) {
        case BLE_READY:       statusTxt = "GP-5 OK";       statusCol = STATUS_OK;   break;
        case BLE_CONNECTING:
        case BLE_CONNECTED:   statusTxt = "Connecting..."; statusCol = STATUS_WAIT; break;
        case BLE_FOUND:       statusTxt = "Found!";        statusCol = STATUS_WAIT; break;
        default:              statusTxt = "Scanning...";   statusCol = STATUS_ERR;  break;
    }
    gfx->setTextSize(2);
    gfx->setTextColor(statusCol);
    gfx->setCursor(10, 16);
    gfx->print(statusTxt);

    if (batteryPercent >= 0) {
        uint16_t bc = (batteryPercent > 50) ? STATUS_OK :
                      (batteryPercent > 20) ? STATUS_WAIT : STATUS_ERR;
        char batt[12];
        sprintf(batt, isCharging ? "%d%%+" : "%d%%", batteryPercent);
        int16_t x1, y1; uint16_t w, h;
        gfx->getTextBounds(batt, 0, 0, &x1, &y1, &w, &h);
        gfx->setTextColor(bc);
        gfx->setCursor(LCD_WIDTH - w - 10, 16);
        gfx->print(batt);
    }
}

void updateDisplay() {
    gfx->fillRect(0, 50, LCD_WIDTH, LCD_HEIGHT - 50, TAP_IDLE_COLOR);
    updateStatusBar();

    // Big BPM
    gfx->setTextSize(8);
    gfx->setTextColor(TEXT_COLOR);
    char bpmStr[8];
    sprintf(bpmStr, "%.0f", currentBPM);
    int16_t x1, y1; uint16_t w, h;
    gfx->getTextBounds(bpmStr, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((LCD_WIDTH - w) / 2, LCD_HEIGHT / 2 - 50);
    gfx->print(bpmStr);

    // BPM label
    gfx->setTextSize(3);
    gfx->getTextBounds("BPM", 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((LCD_WIDTH - w) / 2, LCD_HEIGHT / 2 + 40);
    gfx->print("BPM");

    // ms
    gfx->setTextSize(2);
    char msStr[16];
    sprintf(msStr, "(%d ms)", currentDelayMs);
    gfx->getTextBounds(msStr, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((LCD_WIDTH - w) / 2, LCD_HEIGHT / 2 + 80);
    gfx->print(msStr);

    // Instruction
    const char* instr;
    uint16_t instrCol = TEXT_COLOR;
    if (bleState != BLE_READY) {
        instr    = "Waiting for GP-5...";
        instrCol = STATUS_WAIT;
    } else if (!waitingTap2) {
        instr = "TAP TO START";
    } else if (!tempoSent) {
        instr    = "TAP AGAIN";
        instrCol = STATUS_WAIT;
    } else {
        instr    = "TEMPO SENT!";
        instrCol = STATUS_OK;
    }
    gfx->setTextSize(2);
    gfx->setTextColor(instrCol);
    gfx->getTextBounds(instr, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor((LCD_WIDTH - w) / 2, LCD_HEIGHT - 45);
    gfx->print(instr);
}

// =============================================================================
// TOUCH
// =============================================================================

void initTouch() {
    pinMode(TP_RESET, OUTPUT);
    digitalWrite(TP_RESET, LOW);  delay(10);
    digitalWrite(TP_RESET, HIGH); delay(50);
    touch.setPins(TP_RESET, TP_INT);
    touch.begin(Wire, 0x38, IIC_SDA, IIC_SCL);
}

void handleTouch() {
    if (!touch.getPoint(&touch_x, &touch_y)) return;
    unsigned long now = millis();
    if (now - lastTouchTime < TOUCH_DEBOUNCE_MS) return;
    lastTouchTime = now;
    if (touch_y <= 50) return;  // ignore status bar
    processTap();
}

// =============================================================================
// SETUP & LOOP
// =============================================================================

void setup() {
    Serial.begin(115200);
    delay(500);
    Serial.println("\n=== GP-5 Controller ===");
    Serial.printf("Target MAC: %s\n", GP5_MAC_ADDRESS);

    WiFi.mode(WIFI_OFF);
    Wire.begin(IIC_SDA, IIC_SCL);

    if (!gfx->begin()) Serial.println("Display init failed");
    gfx->fillScreen(BG_COLOR);

    initPMU();
    initTouch();
    updateDisplay();

    initBLE();
    startScan();
}

unsigned long lastScan = 0;
#define SCAN_RETRY_MS   10000
#define STATE_SETTLE_MS   300

void loop() {
    unsigned long now = millis();

    switch (bleState) {
        case BLE_FOUND:
            if (now - stateChangeTime > STATE_SETTLE_MS)
                if (!doConnect()) { bleState = BLE_DISCONNECTED; stateChangeTime = now; }
            break;

        case BLE_CONNECTED:
            if (now - stateChangeTime > STATE_SETTLE_MS)
                doDiscoverAndSubscribe();
            break;

        case BLE_DISCONNECTED:
            if (now - stateChangeTime > 2000) startScan();
            break;

        case BLE_SCANNING:
            if (now - lastScan > SCAN_RETRY_MS) { lastScan = now; startScan(); }
            break;

        default: break;
    }

    if (waitingTap2 && (now - tap1Time > TAP_TIMEOUT_MS)) {
        waitingTap2 = false;
        tempoSent   = false;
        updateDisplay();
    }

    if (now - lastBatteryUpdate > BATTERY_UPDATE_MS) {
        lastBatteryUpdate = now;
        updateStatusBar();
    }

    handleTouch();
    delay(8);
}
