/*
 * GP-5 MIDI Controller - ESP32-S3-Touch-AMOLED-2.06
 *
 * GUI: Écran noir divisé en 4 zones égales
 * - Haut-gauche:  Patch #50
 * - Haut-droite:  Patch #51
 * - Bas-gauche:   Patch #52
 * - Bas-droite:   Tap Tempo
 * - Centre haut:  Indicateur batterie XXX%
 * - Bas:          Statut / Confirmation connexion
 *
 * BLE FLOW:
 *   SCANNING
 *     → MAC connue trouvée       → CONFIRM (banner vert  "GP-5: yfgGP-5")
 *     → Autre device BLE MIDI    → CONFIRM (banner orange "INCONNU: xxx")
 *     → Rien après 10s           → rescan auto
 *   CONFIRM
 *     → Touch GAUCHE             → CONNECTING → CONNECTED
 *     → Touch DROITE             → SCANNING (ignore ce device)
 *   CONNECTED
 *     → Déconnexion              → DISCONNECTED → SCANNING (2s)
 *
 * PRIORITÉ: Si MAC connue ET device inconnu détectés simultanément,
 *           la MAC connue prend toujours le dessus.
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

// ─── Patches & MIDI ───────────────────────────────────────────────────────────
#define PATCH_ZONE_1             50
#define PATCH_ZONE_2             51
#define PATCH_ZONE_3             52
#define MIDI_CHANNEL             0
#define MIDI_SERVICE_UUID        "03b80e5a-ede8-4b33-a751-6ce34ec4c700"
#define MIDI_CHARACTERISTIC_UUID "7772e5db-3868-4112-a1a9-f2669d106bf3"

// ─── MAC BLE du GP-5 (source: MIDI Tools "yfgGP-5 / C7:4F:83:98:B5:C6") ─────
#define GP5_BLE_MAC  "c7:4f:83:98:b5:c6"

// ─── Display ──────────────────────────────────────────────────────────────────
#define SCREEN_WIDTH        LCD_WIDTH
#define SCREEN_HEIGHT       LCD_HEIGHT
#define LINE_COLOR          0xFFFF
#define BG_COLOR            0x0000
#define COLOR_YELLOW        0xFFE0
#define COLOR_GREEN         0x07E0
#define COLOR_RED           0xF800
#define COLOR_ORANGE        0xFC00
#define COLOR_GRAY          0x4208
#define TOUCH_DEBOUNCE_MS   200

// Bandeau bas 60px : statut permanent + écran de confirmation
#define STATUS_ZONE_H       60
#define STATUS_ZONE_Y       (SCREEN_HEIGHT - STATUS_ZONE_H)

// ─── AXP2101 PMIC ─────────────────────────────────────────────────────────────
#define AXP2101_ADDR         0x34
#define AXP2101_REG_BATLEVEL 0xA4
#define BAT_UPDATE_MS        30000

// ─── Machine à états ──────────────────────────────────────────────────────────
typedef enum {
    STATE_SCANNING,
    STATE_CONFIRM,
    STATE_CONNECTING,
    STATE_CONNECTED,
    STATE_DISCONNECTED
} AppState;

AppState appState = STATE_SCANNING;

// ─── Objets globaux ───────────────────────────────────────────────────────────
HWCDC USBSerial;

Arduino_DataBus *bus = new Arduino_ESP32QSPI(
    LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_GFX *gfx = new Arduino_CO5300(
    bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 22, 0, 0, 0);

TouchDrvFT6X36 touch;
int16_t       touch_x, touch_y;
unsigned long lastTouchTime   = 0;
unsigned long lastBatteryTime = 0;
uint8_t       lastBatteryPct  = 255;

// BLE
BLEClient*               pClient        = nullptr;
BLERemoteCharacteristic* pMidiChar      = nullptr;

// Device cible (celui qui sera soumis à confirmation)
BLEAdvertisedDevice*     targetDevice   = nullptr;
String                   targetDevName  = "";
bool                     targetIsKnown  = false;  // true = MAC connue, false = inconnu

// Fallback (device MIDI inconnu détecté pendant le scan)
BLEAdvertisedDevice*     fallbackDevice = nullptr;
String                   fallbackName   = "";

bool macFound    = false;   // MAC prioritaire détectée durant ce scan
bool scanDone    = false;   // Scan terminé (callback onScanDone)

// ─── AXP2101 : lecture batterie ───────────────────────────────────────────────

uint8_t readBatteryPercent() {
    Wire.beginTransmission(AXP2101_ADDR);
    Wire.write(AXP2101_REG_BATLEVEL);
    if (Wire.endTransmission(false) != 0) return 0;
    Wire.requestFrom((uint8_t)AXP2101_ADDR, (uint8_t)1);
    return Wire.available() ? (Wire.read() & 0x7F) : 0;
}

void drawBatteryIndicator(uint8_t pct) {
    gfx->fillRect((SCREEN_WIDTH / 2) - 40, 4, 80, 22, BG_COLOR);
    char buf[6];
    snprintf(buf, sizeof(buf), "%d%%", pct);
    int16_t txtX = (SCREEN_WIDTH / 2) - (strlen(buf) * 6);
    gfx->setTextColor(LINE_COLOR);
    gfx->setTextSize(2);
    gfx->setCursor(txtX, 7);
    gfx->print(buf);
}

void updateBattery(bool force) {
    if (!force && (millis() - lastBatteryTime < BAT_UPDATE_MS)) return;
    lastBatteryTime = millis();
    uint8_t pct = readBatteryPercent();
    if (pct != lastBatteryPct || force) {
        lastBatteryPct = pct;
        drawBatteryIndicator(pct);
        USBSerial.printf("Battery: %d%%\n", pct);
    }
}

// ─── Dessin écran principal ───────────────────────────────────────────────────

void drawGrid() {
    gfx->drawFastHLine(0, SCREEN_HEIGHT / 2, SCREEN_WIDTH, LINE_COLOR);
    gfx->drawFastVLine(SCREEN_WIDTH / 2, 0, SCREEN_HEIGHT, LINE_COLOR);
}

void drawZoneLabels() {
    gfx->setTextColor(LINE_COLOR);
    gfx->setTextSize(3);
    gfx->setCursor(SCREEN_WIDTH / 4 - 30,     SCREEN_HEIGHT / 4);     gfx->print("P50");
    gfx->setCursor(SCREEN_WIDTH * 3 / 4 - 30, SCREEN_HEIGHT / 4);     gfx->print("P51");
    gfx->setCursor(SCREEN_WIDTH / 4 - 30,     SCREEN_HEIGHT * 3 / 4); gfx->print("P52");
    gfx->setCursor(SCREEN_WIDTH * 3 / 4 - 30, SCREEN_HEIGHT * 3 / 4); gfx->print("TAP");
}

// ─── Bandeau bas : statut simple ─────────────────────────────────────────────

void drawStatusBar(const char* msg, uint16_t color) {
    gfx->fillRect(0, STATUS_ZONE_Y, SCREEN_WIDTH, STATUS_ZONE_H, BG_COLOR);
    gfx->drawFastHLine(0, STATUS_ZONE_Y, SCREEN_WIDTH, COLOR_GRAY);
    gfx->setTextSize(1);
    gfx->setTextColor(color);
    int16_t x = (SCREEN_WIDTH / 2) - (strlen(msg) * 3);
    gfx->setCursor(x > 0 ? x : 4, STATUS_ZONE_Y + (STATUS_ZONE_H / 2) - 4);
    gfx->print(msg);
}

// ─── Bandeau bas : écran de confirmation ─────────────────────────────────────
//
//  ┌────────────────────────────────────────────────────┐
//  │  [vert]  GP-5: yfgGP-5                             │  MAC connue
//  │  [orange] INCONNU: xxxxx                           │  Device inconnu
//  ├─────────────────────────┬──────────────────────────┤
//  │    ^ CONNECTER          │    v IGNORER             │
//  └─────────────────────────┴──────────────────────────┘

void drawConfirmBanner() {
    // Fond gris foncé
    gfx->fillRect(0, STATUS_ZONE_Y, SCREEN_WIDTH, STATUS_ZONE_H, COLOR_GRAY);
    gfx->drawFastHLine(0, STATUS_ZONE_Y, SCREEN_WIDTH, LINE_COLOR);

    // Ligne 1 : nom + indicateur connu/inconnu
    char line1[48];
    uint16_t nameColor;
    if (targetIsKnown) {
        snprintf(line1, sizeof(line1), "GP-5: %s", targetDevName.c_str());
        nameColor = COLOR_GREEN;
    } else {
        snprintf(line1, sizeof(line1), "INCONNU: %s", targetDevName.c_str());
        nameColor = COLOR_ORANGE;
    }
    gfx->setTextSize(1);
    gfx->setTextColor(nameColor);
    int16_t x1 = (SCREEN_WIDTH / 2) - (strlen(line1) * 3);
    gfx->setCursor(x1 > 0 ? x1 : 4, STATUS_ZONE_Y + 8);
    gfx->print(line1);

    // Séparateurs boutons
    int16_t btnY = STATUS_ZONE_Y + 26;
    gfx->drawFastHLine(0, btnY, SCREEN_WIDTH, LINE_COLOR);
    gfx->drawFastVLine(SCREEN_WIDTH / 2, btnY, STATUS_ZONE_H - 26, LINE_COLOR);

    // Bouton CONNECTER (gauche)
    gfx->setTextColor(COLOR_GREEN);
    gfx->setCursor(SCREEN_WIDTH / 4 - 30, btnY + 12);
    gfx->print("^ CONNECTER");

    // Bouton IGNORER (droite)
    gfx->setTextColor(COLOR_RED);
    gfx->setCursor(SCREEN_WIDTH * 3 / 4 - 21, btnY + 12);
    gfx->print("v IGNORER");
}

// ─── BLE MIDI Send ────────────────────────────────────────────────────────────

void sendMIDIProgramChange(uint8_t channel, uint8_t program) {
    if (appState != STATE_CONNECTED || !pMidiChar) return;
    uint8_t packet[4] = {
        0x80, 0x80,
        (uint8_t)(0xC0 | (channel & 0x0F)),
        (uint8_t)(program & 0x7F)
    };
    pMidiChar->writeValue(packet, 4, false);
    USBSerial.printf("MIDI PC: %d\n", program);
}

void sendTapTempo() {
    if (appState != STATE_CONNECTED || !pMidiChar) return;
    uint8_t packet[5] = {
        0x80, 0x80,
        (uint8_t)(0xB0 | MIDI_CHANNEL), 64, 127
    };
    pMidiChar->writeValue(packet, 5, false);
    USBSerial.println("Tap Tempo");
}

// ─── BLE Scan Callbacks ───────────────────────────────────────────────────────

class AdvertisedDeviceCallbacks : public BLEAdvertisedDeviceCallbacks {
    void onResult(BLEAdvertisedDevice advertisedDevice) {
        String mac = advertisedDevice.getAddress().toString().c_str();
        mac.toLowerCase();
        USBSerial.printf("BLE: %s [%s]\n",
            advertisedDevice.getName().c_str(), mac.c_str());

        // ── Priorité 1 : MAC connue → stop scan immédiatement ────────────────
        if (mac == GP5_BLE_MAC) {
            USBSerial.println("-> MAC GP-5 confirmee (prioritaire)");
            BLEDevice::getScan()->stop();
            // Libérer fallback si déjà trouvé
            if (fallbackDevice) { delete fallbackDevice; fallbackDevice = nullptr; }
            targetDevice  = new BLEAdvertisedDevice(advertisedDevice);
            targetDevName = advertisedDevice.getName().c_str();
            if (targetDevName.length() == 0) targetDevName = mac;
            targetIsKnown = true;
            macFound      = true;
            appState      = STATE_CONFIRM;
            return;
        }

        // ── Priorité 2 : Autre device BLE MIDI (fallback) ────────────────────
        // Garder en mémoire mais continuer le scan (MAC peut encore apparaître)
        if (!macFound &&
            advertisedDevice.haveServiceUUID() &&
            advertisedDevice.isAdvertisingService(BLEUUID(MIDI_SERVICE_UUID))) {
            USBSerial.println("-> Device MIDI inconnu detecte (fallback candidat)");
            if (fallbackDevice) delete fallbackDevice;
            fallbackDevice = new BLEAdvertisedDevice(advertisedDevice);
            fallbackName   = advertisedDevice.getName().c_str();
            if (fallbackName.length() == 0) fallbackName = mac;
        }
    }
};

// Callback appelé quand le scan de 10s est terminé
void onScanDone(BLEScanResults results) {
    scanDone = true;  // Traité dans loop() pour éviter les appels BLE depuis ISR
}

// ─── BLE Connect ──────────────────────────────────────────────────────────────

bool connectToDevice() {
    appState = STATE_CONNECTING;
    drawStatusBar("Connexion...", COLOR_YELLOW);
    USBSerial.printf("Connexion a: %s\n", targetDevName.c_str());

    pClient = BLEDevice::createClient();
    if (!pClient->connect(targetDevice)) {
        USBSerial.println("Echec connexion");
        drawStatusBar("Echec connexion!", COLOR_RED);
        appState = STATE_DISCONNECTED;
        return false;
    }

    BLERemoteService* pService = pClient->getService(MIDI_SERVICE_UUID);
    if (!pService) {
        USBSerial.println("Service MIDI introuvable");
        drawStatusBar("Service MIDI absent!", COLOR_RED);
        pClient->disconnect();
        appState = STATE_DISCONNECTED;
        return false;
    }

    pMidiChar = pService->getCharacteristic(MIDI_CHARACTERISTIC_UUID);
    if (!pMidiChar) {
        USBSerial.println("Caracteristique MIDI introuvable");
        drawStatusBar("Car. MIDI absente!", COLOR_RED);
        pClient->disconnect();
        appState = STATE_DISCONNECTED;
        return false;
    }

    appState = STATE_CONNECTED;

    // Nom du device connecté centré en bas (vert = connu, orange = inconnu)
    char connMsg[40];
    snprintf(connMsg, sizeof(connMsg), "* %s *", targetDevName.c_str());
    drawStatusBar(connMsg, targetIsKnown ? COLOR_GREEN : COLOR_ORANGE);

    USBSerial.printf("Connecte: %s — MIDI pret\n", targetDevName.c_str());
    return true;
}

// ─── BLE Scan Start ───────────────────────────────────────────────────────────

void startScan() {
    appState      = STATE_SCANNING;
    macFound      = false;
    scanDone      = false;
    targetDevice  = nullptr;
    targetDevName = "";
    targetIsKnown = false;
    if (fallbackDevice) { delete fallbackDevice; fallbackDevice = nullptr; }
    fallbackName  = "";

    drawStatusBar("Scan GP-5...", COLOR_YELLOW);
    USBSerial.println("Demarrage scan BLE...");

    BLEScan* pScan = BLEDevice::getScan();
    pScan->setAdvertisedDeviceCallbacks(new AdvertisedDeviceCallbacks());
    pScan->setInterval(1349);
    pScan->setWindow(449);
    pScan->setActiveScan(true);
    pScan->start(10, onScanDone, false);
}

// ─── Init ─────────────────────────────────────────────────────────────────────

void initTouch() {
    pinMode(TP_RESET, OUTPUT);
    digitalWrite(TP_RESET, LOW);  delay(10);
    digitalWrite(TP_RESET, HIGH); delay(50);
    Wire.begin(IIC_SDA, IIC_SCL);   // Partagé AXP2101 + Touch
    touch.setPins(TP_RESET, TP_INT);
    touch.begin(Wire, 0x38, IIC_SDA, IIC_SCL);
}

// ─── Setup ────────────────────────────────────────────────────────────────────

void setup() {
    USBSerial.begin(115200);
    WiFi.mode(WIFI_OFF);

    gfx->begin();
    gfx->fillScreen(BG_COLOR);
    drawGrid();
    drawZoneLabels();

    initTouch();
    updateBattery(true);

    BLEDevice::init("GP5-Controller");
    startScan();

    USBSerial.println("Ready!");
}

// ─── Loop ─────────────────────────────────────────────────────────────────────

void loop() {

    // ── STATE_CONFIRM : afficher bannière et attendre touche ──────────────────
    static bool confirmDrawn = false;
    if (appState == STATE_CONFIRM) {
        if (!confirmDrawn) {
            drawConfirmBanner();
            confirmDrawn = true;
        }
        if (touch.getPoint(&touch_x, &touch_y)) {
            if (millis() - lastTouchTime > TOUCH_DEBOUNCE_MS) {
                lastTouchTime = millis();
                confirmDrawn  = false;
                if (touch_x < SCREEN_WIDTH / 2) {
                    // ── Gauche → CONNECTER ────────────────────────────────────
                    USBSerial.println("Touch: CONNECTER");
                    connectToDevice();
                } else {
                    // ── Droite → IGNORER, rescan ──────────────────────────────
                    USBSerial.println("Touch: IGNORER -> rescan");
                    startScan();
                }
            }
        }
        updateBattery(false);
        delay(10);
        return;
    }
    confirmDrawn = false;

    // ── STATE_SCANNING : traitement fin de scan (onScanDone) ─────────────────
    if (appState == STATE_SCANNING && scanDone) {
        scanDone = false;
        if (macFound) {
            // Déjà traité dans le callback onResult → STATE_CONFIRM
        } else if (fallbackDevice != nullptr) {
            // Device MIDI inconnu trouvé → proposer à l'utilisateur
            USBSerial.printf("Scan termine: fallback propose -> %s\n", fallbackName.c_str());
            targetDevice  = fallbackDevice;
            targetDevName = fallbackName;
            targetIsKnown = false;
            fallbackDevice = nullptr;
            appState = STATE_CONFIRM;
        } else {
            // Rien trouvé → rescan après 2s
            USBSerial.println("Scan termine: rien trouve, rescan...");
            appState = STATE_DISCONNECTED;
        }
    }

    // ── Détection déconnexion ─────────────────────────────────────────────────
    if (appState == STATE_CONNECTED && pClient && !pClient->isConnected()) {
        appState  = STATE_DISCONNECTED;
        pMidiChar = nullptr;
        USBSerial.println("GP-5 deconnecte");
        drawStatusBar("Deconnecte...", COLOR_RED);
    }

    // ── Rescan après déconnexion, échec ou rien trouvé ────────────────────────
    if (appState == STATE_DISCONNECTED) {
        delay(2000);
        startScan();
        return;
    }

    // ── STATE_SCANNING en attente → juste refresh batterie ───────────────────
    if (appState == STATE_SCANNING) {
        updateBattery(false);
        delay(10);
        return;
    }

    // ── STATE_CONNECTED : MIDI via touch ──────────────────────────────────────
    updateBattery(false);

    if (touch.getPoint(&touch_x, &touch_y)) {
        if (millis() - lastTouchTime > TOUCH_DEBOUNCE_MS) {
            lastTouchTime = millis();

            // Ignorer les touches dans la barre de statut basse
            if (touch_y >= STATUS_ZONE_Y) return;

            int zone = (touch_y < SCREEN_HEIGHT / 2)
                ? ((touch_x < SCREEN_WIDTH / 2) ? 0 : 1)
                : ((touch_x < SCREEN_WIDTH / 2) ? 2 : 3);

            USBSerial.printf("Zone: %d\n", zone);
            if      (zone == 0) sendMIDIProgramChange(MIDI_CHANNEL, PATCH_ZONE_1);
            else if (zone == 1) sendMIDIProgramChange(MIDI_CHANNEL, PATCH_ZONE_2);
            else if (zone == 2) sendMIDIProgramChange(MIDI_CHANNEL, PATCH_ZONE_3);
            else                sendTapTempo();
        }
    }

    delay(10);
}
