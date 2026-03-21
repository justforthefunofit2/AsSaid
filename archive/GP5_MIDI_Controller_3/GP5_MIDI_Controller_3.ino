/*
 * GP-5 MIDI Controller - ESP32-S3-Touch-AMOLED-2.06 (Waveshare)
 *
 * Écran noir / blanc — 4 zones tactiles + barre de statut bas
 * BLE Central : connexion par MAC prioritaire, fallback BLE MIDI inconnu
 *
 * ZONES:
 *   Haut-gauche  → Patch #50
 *   Haut-droite  → Patch #51
 *   Bas-gauche   → Patch #52
 *   Bas-droite   → Tap Tempo
 *
 * FLOW:
 *   SCANNING → MAC trouvée        → CONFIRM (vert  "GP-5: yfgGP-5")
 *   SCANNING → Autre MIDI trouvé  → CONFIRM (gris  "INCONNU: xxxxx")
 *   SCANNING → Rien après 10s     → rescan auto
 *   CONFIRM  → Touch gauche       → CONNECTING → CONNECTED
 *   CONFIRM  → Touch droite       → SCANNING
 *   CONNECTED → déconnexion       → SCANNING (2s)
 */

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include "HWCDC.h"
#include "Arduino_GFX_Library.h"
#include "pin_config.h"
#include "TouchDrvFT6X36.hpp"
#include <BLEDevice.h>
#include <BLEClient.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>

// ─── MIDI ─────────────────────────────────────────────────────────────────────
#define PATCH_ZONE_1             50
#define PATCH_ZONE_2             51
#define PATCH_ZONE_3             52
#define MIDI_CHANNEL             0
#define MIDI_SERVICE_UUID        "03b80e5a-ede8-4b33-a751-6ce34ec4c700"
#define MIDI_CHARACTERISTIC_UUID "7772e5db-3868-4112-a1a9-f2669d106bf3"

// ─── MAC BLE du GP-5 ──────────────────────────────────────────────────────────
#define GP5_BLE_MAC  "c7:4f:83:98:b5:c6"

// ─── Display ──────────────────────────────────────────────────────────────────
#define SW  LCD_WIDTH
#define SH  LCD_HEIGHT
#define COL_WHITE  0xFFFF
#define COL_BLACK  0x0000
#define COL_GRAY   0x4208
#define TOUCH_DB   200            // Debounce ms

// Barre de statut : 50px en bas
#define BAR_H   50
#define BAR_Y   (SH - BAR_H)

// ─── AXP2101 ──────────────────────────────────────────────────────────────────
#define AXP_ADDR  0x34
#define AXP_BAT   0xA4
#define BAT_MS    30000

// ─── États ────────────────────────────────────────────────────────────────────
typedef enum {
    ST_SCANNING,
    ST_CONFIRM,
    ST_CONNECTING,
    ST_CONNECTED,
    ST_DISCONNECTED
} State;

State state = ST_SCANNING;

// ─── Globals ──────────────────────────────────────────────────────────────────
HWCDC USBSerial;

Arduino_DataBus *bus = new Arduino_ESP32QSPI(
    LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_GFX *gfx = new Arduino_CO5300(
    bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 22, 0, 0, 0);

TouchDrvFT6X36 touch;
int16_t tx, ty;
unsigned long lastTouch  = 0;
unsigned long lastBat    = 0;
uint8_t       lastBatPct = 255;

// BLE — on stocke l'adresse BLE (stable) plutôt que le pointeur vers l'objet
BLEClient*               pClient   = nullptr;
BLERemoteCharacteristic* pMidiChar = nullptr;
BLEAddress               targetAddr("00:00:00:00:00:00");
String                   targetName  = "";
bool                     targetKnown = false;   // true = MAC connue
bool                     macFound    = false;
bool                     scanDone    = false;
// Fallback
BLEAddress               fbAddr("00:00:00:00:00:00");
String                   fbName = "";
bool                     hasFallback = false;

// ─── AXP2101 ──────────────────────────────────────────────────────────────────

uint8_t readBat() {
    Wire.beginTransmission(AXP_ADDR);
    Wire.write(AXP_BAT);
    if (Wire.endTransmission(false) != 0) return 0;
    Wire.requestFrom((uint8_t)AXP_ADDR, (uint8_t)1);
    return Wire.available() ? (Wire.read() & 0x7F) : 0;
}

void drawBat(uint8_t pct) {
    // Zone batterie : 60px centré en haut
    gfx->fillRect(SW / 2 - 30, 3, 60, 18, COL_BLACK);
    char buf[6];
    snprintf(buf, sizeof(buf), "%d%%", pct);
    gfx->setTextColor(COL_WHITE);
    gfx->setTextSize(2);
    int16_t x = SW / 2 - (strlen(buf) * 6);
    gfx->setCursor(x, 5);
    gfx->print(buf);
}

void updateBat(bool force) {
    if (!force && millis() - lastBat < BAT_MS) return;
    lastBat = millis();
    uint8_t p = readBat();
    if (p != lastBatPct || force) { lastBatPct = p; drawBat(p); }
}

// ─── Grille et labels ─────────────────────────────────────────────────────────

void drawUI() {
    gfx->fillScreen(COL_BLACK);
    // Grille
    gfx->drawFastHLine(0, SH / 2, SW, COL_WHITE);
    gfx->drawFastVLine(SW / 2, 0, SH, COL_WHITE);
    // Labels zones
    gfx->setTextColor(COL_WHITE);
    gfx->setTextSize(3);
    gfx->setCursor(SW / 4 - 30,     SH / 4);     gfx->print("P50");
    gfx->setCursor(SW * 3 / 4 - 30, SH / 4);     gfx->print("P51");
    gfx->setCursor(SW / 4 - 30,     SH * 3 / 4); gfx->print("P52");
    gfx->setCursor(SW * 3 / 4 - 30, SH * 3 / 4); gfx->print("TAP");
}

// ─── Barre de statut (bas) ────────────────────────────────────────────────────
// Texte centré, fond noir, ligne de séparation haut

void drawBar(const char* msg) {
    gfx->fillRect(0, BAR_Y, SW, BAR_H, COL_BLACK);
    gfx->drawFastHLine(0, BAR_Y, SW, COL_GRAY);
    gfx->setTextColor(COL_WHITE);
    gfx->setTextSize(1);
    // textSize(1) = 6px/char largeur, 8px hauteur
    int16_t tw = strlen(msg) * 6;
    int16_t x  = (SW - tw) / 2;
    int16_t y  = BAR_Y + (BAR_H - 8) / 2;
    gfx->setCursor(x > 0 ? x : 2, y);
    gfx->print(msg);
    USBSerial.printf("Bar: %s\n", msg);
}

// ─── Barre de confirmation ────────────────────────────────────────────────────
//
//  ┌───────────────────────────────────────────┐
//  │  GP-5: yfgGP-5   ou   INCONNU: xxxxx     │  (ligne 1)
//  ├─────────────────────┬─────────────────────┤
//  │   < CONNECTER       │    IGNORER >        │  (ligne 2)
//  └─────────────────────┴─────────────────────┘

void drawConfirm() {
    gfx->fillRect(0, BAR_Y, SW, BAR_H, COL_GRAY);
    gfx->drawFastHLine(0, BAR_Y, SW, COL_WHITE);

    // Ligne 1 : nom device
    char l1[48];
    if (targetKnown)
        snprintf(l1, sizeof(l1), "GP-5: %s", targetName.c_str());
    else
        snprintf(l1, sizeof(l1), "INCONNU: %s", targetName.c_str());

    gfx->setTextColor(COL_WHITE);
    gfx->setTextSize(1);
    int16_t x1 = (SW - (int16_t)(strlen(l1) * 6)) / 2;
    gfx->setCursor(x1 > 0 ? x1 : 2, BAR_Y + 7);
    gfx->print(l1);

    // Ligne 2 : deux boutons
    int16_t btnY = BAR_Y + 22;
    gfx->drawFastHLine(0, btnY, SW, COL_WHITE);
    gfx->drawFastVLine(SW / 2, btnY, BAR_H - 22, COL_WHITE);

    // Gauche : CONNECTER
    gfx->setTextColor(COL_WHITE);
    gfx->setTextSize(1);
    gfx->setCursor(SW / 4 - 27, btnY + 11);
    gfx->print("< CONNECTER");

    // Droite : IGNORER
    gfx->setCursor(SW * 3 / 4 - 21, btnY + 11);
    gfx->print("IGNORER >");
}

// ─── MIDI ─────────────────────────────────────────────────────────────────────

void midiPC(uint8_t ch, uint8_t prog) {
    if (state != ST_CONNECTED || !pMidiChar) return;
    uint8_t p[4] = { 0x80, 0x80,
        (uint8_t)(0xC0 | (ch & 0x0F)),
        (uint8_t)(prog & 0x7F) };
    pMidiChar->writeValue(p, 4, false);
    USBSerial.printf("PC: %d\n", prog);
}

void midiTap() {
    if (state != ST_CONNECTED || !pMidiChar) return;
    uint8_t p[5] = { 0x80, 0x80,
        (uint8_t)(0xB0 | MIDI_CHANNEL), 64, 127 };
    pMidiChar->writeValue(p, 5, false);
    USBSerial.println("TAP");
}

// ─── BLE Scan ─────────────────────────────────────────────────────────────────

class ScanCB : public BLEAdvertisedDeviceCallbacks {
    void onResult(BLEAdvertisedDevice dev) {
        String mac = dev.getAddress().toString().c_str();
        mac.toLowerCase();
        USBSerial.printf("Found: %s [%s]\n", dev.getName().c_str(), mac.c_str());

        // Priorité 1 : MAC connue → stop immédiat
        if (mac == GP5_BLE_MAC) {
            USBSerial.println("-> MAC GP-5 OK");
            BLEDevice::getScan()->stop();
            targetAddr  = dev.getAddress();
            targetName  = dev.getName().c_str();
            if (targetName.length() == 0) targetName = mac;
            targetKnown = true;
            macFound    = true;
            state       = ST_CONFIRM;
            return;
        }

        // Priorité 2 : autre device BLE MIDI (fallback)
        if (!macFound &&
            dev.haveServiceUUID() &&
            dev.isAdvertisingService(BLEUUID(MIDI_SERVICE_UUID))) {
            USBSerial.println("-> MIDI inconnu (fallback candidat)");
            fbAddr = dev.getAddress();
            fbName = dev.getName().c_str();
            if (fbName.length() == 0) fbName = mac;
            hasFallback = true;
        }
    }
};

void scanDoneCB(BLEScanResults r) {
    scanDone = true;
}

// ─── BLE Connect ──────────────────────────────────────────────────────────────

bool doConnect() {
    state = ST_CONNECTING;
    drawBar("Connexion...");

    pClient = BLEDevice::createClient();

    // Connexion par adresse stockée (stable, indépendante des résultats scan)
    if (!pClient->connect(targetAddr)) {
        USBSerial.println("Connect failed");
        drawBar("Echec connexion...");
        state = ST_DISCONNECTED;
        return false;
    }

    BLERemoteService* svc = pClient->getService(MIDI_SERVICE_UUID);
    if (!svc) {
        USBSerial.println("No MIDI service");
        drawBar("Service MIDI absent");
        pClient->disconnect();
        state = ST_DISCONNECTED;
        return false;
    }

    pMidiChar = svc->getCharacteristic(MIDI_CHARACTERISTIC_UUID);
    if (!pMidiChar) {
        USBSerial.println("No MIDI char");
        drawBar("Char MIDI absente");
        pClient->disconnect();
        state = ST_DISCONNECTED;
        return false;
    }

    state = ST_CONNECTED;
    char msg[40];
    snprintf(msg, sizeof(msg), "* %s *", targetName.c_str());
    drawBar(msg);
    USBSerial.printf("Connected: %s\n", targetName.c_str());
    return true;
}

// ─── Scan Start ───────────────────────────────────────────────────────────────

void startScan() {
    state       = ST_SCANNING;
    macFound    = false;
    scanDone    = false;
    hasFallback = false;
    fbName      = "";
    targetName  = "";
    targetKnown = false;

    drawBar("Scan GP-5...");
    USBSerial.println("Scan BLE...");

    BLEScan* sc = BLEDevice::getScan();
    sc->setAdvertisedDeviceCallbacks(new ScanCB(), true);
    sc->setInterval(1349);
    sc->setWindow(449);
    sc->setActiveScan(true);
    sc->start(10, scanDoneCB, false);
}

// ─── Init ─────────────────────────────────────────────────────────────────────

void initTouch() {
    pinMode(TP_RESET, OUTPUT);
    digitalWrite(TP_RESET, LOW);  delay(10);
    digitalWrite(TP_RESET, HIGH); delay(50);
    Wire.begin(IIC_SDA, IIC_SCL);
    touch.setPins(TP_RESET, TP_INT);
    touch.begin(Wire, FT3168_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
}

// ─── Setup ────────────────────────────────────────────────────────────────────

void setup() {
    USBSerial.begin(115200);
    WiFi.mode(WIFI_OFF);

    gfx->begin();
    drawUI();

    initTouch();
    updateBat(true);

    BLEDevice::init("GP5-Controller");
    startScan();

    USBSerial.println("Ready");
}

// ─── Loop ─────────────────────────────────────────────────────────────────────

void loop() {

    // ── ST_CONFIRM ────────────────────────────────────────────────────────────
    static bool confirmDrawn = false;
    if (state == ST_CONFIRM) {
        if (!confirmDrawn) { drawConfirm(); confirmDrawn = true; }

        if (touch.getPoint(&tx, &ty) && millis() - lastTouch > TOUCH_DB) {
            lastTouch    = millis();
            confirmDrawn = false;
            if (tx < SW / 2) {
                // Gauche → CONNECTER
                USBSerial.println("-> CONNECTER");
                doConnect();
            } else {
                // Droite → IGNORER
                USBSerial.println("-> IGNORER");
                startScan();
            }
        }
        updateBat(false);
        delay(10);
        return;
    }
    confirmDrawn = false;

    // ── Fin de scan ───────────────────────────────────────────────────────────
    if (state == ST_SCANNING && scanDone) {
        scanDone = false;
        if (macFound) {
            // Déjà en ST_CONFIRM via callback
        } else if (hasFallback) {
            USBSerial.printf("Fallback: %s\n", fbName.c_str());
            targetAddr  = fbAddr;
            targetName  = fbName;
            targetKnown = false;
            state       = ST_CONFIRM;
        } else {
            USBSerial.println("Rien trouve, rescan...");
            state = ST_DISCONNECTED;
        }
    }

    // ── Détection déconnexion ─────────────────────────────────────────────────
    if (state == ST_CONNECTED && pClient && !pClient->isConnected()) {
        state     = ST_DISCONNECTED;
        pMidiChar = nullptr;
        USBSerial.println("Disconnected");
        drawBar("Deconnecte...");
    }

    // ── Rescan ────────────────────────────────────────────────────────────────
    if (state == ST_DISCONNECTED) {
        delay(2000);
        startScan();
        return;
    }

    if (state == ST_SCANNING) {
        updateBat(false);
        delay(10);
        return;
    }

    // ── ST_CONNECTED : touch MIDI ─────────────────────────────────────────────
    updateBat(false);

    if (touch.getPoint(&tx, &ty) && millis() - lastTouch > TOUCH_DB) {
        lastTouch = millis();
        if (ty >= BAR_Y) return;  // Ignorer barre de statut

        int zone = (ty < SH / 2)
            ? ((tx < SW / 2) ? 0 : 1)
            : ((tx < SW / 2) ? 2 : 3);

        USBSerial.printf("Zone %d\n", zone);
        if      (zone == 0) midiPC(MIDI_CHANNEL, PATCH_ZONE_1);
        else if (zone == 1) midiPC(MIDI_CHANNEL, PATCH_ZONE_2);
        else if (zone == 2) midiPC(MIDI_CHANNEL, PATCH_ZONE_3);
        else                midiTap();
    }

    delay(10);
}
