/*
 * GP-5 BLE-MIDI Controller — Waveshare ESP32-S3-Touch-AMOLED-2.06
 * ─────────────────────────────────────────────────────────────────
 * PINS CONFIRMÉS PAR SCAN I2C:
 *   SDA=15, SCL=14  (attention : inversé vs documentation!)
 *   AXP2101=0x34, FT3168=0x38, QMI8658=0x6B, RTC=0x51
 *
 * LIBRAIRIES (Library Manager):
 *   - GFX Library for Arduino  par moononournation
 *   - MIDI Library             par Francois Best
 *   - NimBLE-Arduino           par h2zero
 *   + Arduino-BLE-MIDI ZIP     depuis github.com/lathoub/Arduino-BLE-MIDI
 *
 * BOARD: ESP32S3 Dev Module | Flash 32MB | PSRAM OPI | USB CDC ON
 */

#include <Wire.h>
#include <Arduino_GFX_Library.h>
#include <BLEMIDI_Transport.h>
#include <hardware/BLEMIDI_ESP32.h>

// ════════════════════════════════════════════
//  TYPES — en haut, obligatoire pour Arduino
// ════════════════════════════════════════════
struct TouchPoint { int x; int y; bool touched; };
enum Zone { ZONE_NONE, ZONE_TAP, ZONE_A, ZONE_B, ZONE_C };

// ════════════════════════════════════════════
//  PINS
// ════════════════════════════════════════════
#define LCD_CS    12
#define LCD_SCLK  11
#define LCD_D0     4
#define LCD_D1     5
#define LCD_D2     6
#define LCD_D3     7
#define LCD_RST    8
#define LCD_W    410
#define LCD_H    502

#define I2C_SDA   15    // ← CORRIGÉ (scan confirmé SDA=15)
#define I2C_SCL   14    // ← CORRIGÉ (scan confirmé SCL=14)
#define AXP_ADDR  0x34
#define FT_ADDR   0x38

// ════════════════════════════════════════════
//  DISPLAY — CO5300 via QSPI
// ════════════════════════════════════════════
Arduino_DataBus *bus = new Arduino_ESP32QSPI(
  LCD_CS, LCD_SCLK, LCD_D0, LCD_D1, LCD_D2, LCD_D3);
Arduino_GFX *gfx = new Arduino_CO5300(
  bus, LCD_RST, 0, false, LCD_W, LCD_H);

// ════════════════════════════════════════════
//  BLE-MIDI
// ════════════════════════════════════════════
BLEMIDI_CREATE_DEFAULT_INSTANCE();

// ════════════════════════════════════════════
//  MIDI CONFIG — Valeton GP-5
// ════════════════════════════════════════════
#define MIDI_CH   1    // GP-5 canal 1 uniquement
#define CC_PATCH  0    // Sélection preset
#define CC_CTL   69    // CTL = tap tempo potentiel
#define P_A      50
#define P_B      51
#define P_C      52

// ════════════════════════════════════════════
//  COULEURS RGB565 — fond noir = AMOLED off
// ════════════════════════════════════════════
#define BLACK   0x0000
#define WHITE   0xFFFF
#define GREY    0x4208
#define DKGREY  0x1082
#define BLUE    0x025F
#define CYAN    0x07FF
#define GREEN   0x07E0
#define RED     0xF800
#define ORANGE  0xFC60
#define YELLOW  0xFFE0

// ════════════════════════════════════════════
//  LAYOUT — 410×502px, coins arrondis ~10mm
// ════════════════════════════════════════════
#define TAP_X   55
#define TAP_Y   60
#define TAP_W  300
#define TAP_H  260
#define TAP_R   25
#define PR_Y   375
#define PR_H    85
#define PR_R    16
#define PA_X    25
#define PB_X   155
#define PC_X   285
#define PR_W   100

// ════════════════════════════════════════════
//  ÉTAT APPLICATION
// ════════════════════════════════════════════
bool          connected   = false;
int           preset      = P_A;
float         bpm         = 0;
bool          clkRunning  = false;
unsigned long tapT[4]     = {0,0,0,0};
int           tapN        = 0;
unsigned long clkInt      = 0;
unsigned long lastClk     = 0;
unsigned long lastTouch   = 0;
bool          held        = false;
bool          flash       = false;
bool          touchOK     = false;

// ════════════════════════════════════════════
//  AXP2101 — Gestion alimentation
// ════════════════════════════════════════════
void axpWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(AXP_ADDR);
  Wire.write(reg);
  Wire.write(val);
  Wire.endTransmission();
}

uint8_t axpRead(uint8_t reg) {
  Wire.beginTransmission(AXP_ADDR);
  Wire.write(reg);
  Wire.endTransmission(false);
  Wire.requestFrom(AXP_ADDR, 1);
  return Wire.available() ? Wire.read() : 0;
}

void initPower() {
  Serial.println("AXP2101: init...");

  // Vérif présence AXP
  Wire.beginTransmission(AXP_ADDR);
  if (Wire.endTransmission() != 0) {
    Serial.println("AXP2101: INTROUVABLE — vérifier pins I2C!");
    return;
  }

  // ALDO2 = 1.8V → VDDIO écran
  axpWrite(0x96, 0x05);
  axpWrite(0x90, axpRead(0x90) | 0x04);
  delay(10);

  // ALDO3 = 3.3V → VCC écran
  axpWrite(0x97, 0x14);
  axpWrite(0x90, axpRead(0x90) | 0x08);
  delay(10);

  // DLDO1 = 3.3V → backlight
  axpWrite(0x99, 0x14);
  axpWrite(0x90, axpRead(0x90) | 0x80);
  delay(50);

  Serial.printf("AXP2101 OK — reg90=0x%02X\n", axpRead(0x90));
}

// ════════════════════════════════════════════
//  FT3168 — Touch capacitif
// ════════════════════════════════════════════
TouchPoint readTouch() {
  TouchPoint tp = {0, 0, false};
  if (!touchOK) return tp;

  Wire.beginTransmission(FT_ADDR);
  Wire.write(0x02);
  if (Wire.endTransmission(false) != 0) return tp;

  Wire.requestFrom((uint8_t)FT_ADDR, (uint8_t)6);
  if (Wire.available() < 6) return tp;

  uint8_t n  = Wire.read() & 0x0F;
  uint8_t xh = Wire.read();
  uint8_t xl = Wire.read();
  uint8_t yh = Wire.read();
  uint8_t yl = Wire.read();
  Wire.read();

  if (n > 0) {
    tp.x = ((xh & 0x0F) << 8) | xl;
    tp.y = ((yh & 0x0F) << 8) | yl;
    tp.touched = true;
  }
  return tp;
}

// ════════════════════════════════════════════
//  ZONES TACTILES
// ════════════════════════════════════════════
Zone getZone(int x, int y) {
  if (x >= TAP_X && x <= TAP_X+TAP_W &&
      y >= TAP_Y && y <= TAP_Y+TAP_H) return ZONE_TAP;
  if (y >= PR_Y && y <= PR_Y+PR_H) {
    if (x >= PA_X && x <= PA_X+PR_W) return ZONE_A;
    if (x >= PB_X && x <= PB_X+PR_W) return ZONE_B;
    if (x >= PC_X && x <= PC_X+PR_W) return ZONE_C;
  }
  return ZONE_NONE;
}

// ════════════════════════════════════════════
//  TAP TEMPO
// ════════════════════════════════════════════
void doTap() {
  unsigned long now = micros();
  tapT[0]=tapT[1]; tapT[1]=tapT[2]; tapT[2]=tapT[3]; tapT[3]=now;
  if (tapN < 4) tapN++;

  if (tapN >= 2) {
    unsigned long sum = 0; int cnt = 0;
    for (int i = 1; i < 4; i++)
      if (tapT[i] > 0 && tapT[i-1] > 0) { sum += tapT[i]-tapT[i-1]; cnt++; }
    if (cnt > 0) {
      unsigned long avg = sum / cnt;
      bpm = constrain(60000000.0f / avg, 40.0f, 240.0f);
      clkInt   = avg / 24UL;
      clkRunning = true;
      lastClk  = micros();
      Serial.printf("TAP: %.1f BPM\n", bpm);
    }
  }

  // Méthode 1 : MIDI Beat Clock continu (24 PPQN)
  // → déclenché automatiquement via tickClock() dans loop()

  // Méthode 2 : CC69 toggle — simule bouton CTL physique
  if (connected) {
    MIDI.sendControlChange(CC_CTL, 127, MIDI_CH);
    delayMicroseconds(5000);
    MIDI.sendControlChange(CC_CTL, 0, MIDI_CH);
  }
  flash = true;
}

void tickClock() {
  if (!clkRunning || !connected || clkInt == 0) return;
  unsigned long now = micros();
  if (now - lastClk >= clkInt) {
    MIDI.sendRealTime(midi::Clock);
    lastClk = now;
  }
}

// ════════════════════════════════════════════
//  INTERFACE GRAPHIQUE
// ════════════════════════════════════════════
void drawBPM() {
  gfx->fillRect(TAP_X, 12, TAP_W, 42, BLACK);
  gfx->setTextSize(2);
  gfx->setTextColor(clkRunning ? YELLOW : GREY);
  char buf[20];
  if (clkRunning) sprintf(buf, "%.0f BPM", bpm);
  else            sprintf(buf, "-- BPM");
  int px = TAP_X + (TAP_W - (int)strlen(buf) * 12) / 2;
  gfx->setCursor(px, 20);
  gfx->print(buf);
}

void drawTap(bool pressed) {
  uint16_t col = !connected ? DKGREY : pressed ? CYAN : BLUE;
  gfx->fillRoundRect(TAP_X, TAP_Y, TAP_W, TAP_H, TAP_R, col);
  gfx->setTextColor(pressed ? BLACK : WHITE);
  gfx->setTextSize(4);
  gfx->setCursor(TAP_X + (TAP_W - 72) / 2, TAP_Y + 65);
  gfx->print("TAP");
  gfx->setTextSize(3);
  gfx->setCursor(TAP_X + (TAP_W - 90) / 2, TAP_Y + 145);
  gfx->print("TEMPO");
}

void drawPresets() {
  // Preset A
  gfx->fillRoundRect(PA_X, PR_Y, PR_W, PR_H, PR_R, preset==P_A ? ORANGE : GREY);
  gfx->setTextColor(WHITE); gfx->setTextSize(2);
  gfx->setCursor(PA_X+22, PR_Y+18); gfx->print("P50");
  gfx->setTextSize(1);
  gfx->setCursor(PA_X+20, PR_Y+52); gfx->print("CLEAN");

  // Preset B
  gfx->fillRoundRect(PB_X, PR_Y, PR_W, PR_H, PR_R, preset==P_B ? ORANGE : GREY);
  gfx->setTextColor(WHITE); gfx->setTextSize(2);
  gfx->setCursor(PB_X+22, PR_Y+18); gfx->print("P51");
  gfx->setTextSize(1);
  gfx->setCursor(PB_X+16, PR_Y+52); gfx->print("REVERB");

  // Preset C
  gfx->fillRoundRect(PC_X, PR_Y, PR_W, PR_H, PR_R, preset==P_C ? ORANGE : GREY);
  gfx->setTextColor(WHITE); gfx->setTextSize(2);
  gfx->setCursor(PC_X+22, PR_Y+18); gfx->print("P52");
  gfx->setTextSize(1);
  gfx->setCursor(PC_X+20, PR_Y+52); gfx->print("DELAY");
}

void drawStatus() {
  gfx->fillRect(0, PR_Y+PR_H+6, LCD_W, 18, BLACK);
  gfx->setTextSize(1);
  if (connected) {
    gfx->setTextColor(GREEN);
    gfx->setCursor(55, PR_Y+PR_H+10);
    gfx->print("BLE MIDI Connecte - GP-5");
  } else {
    gfx->setTextColor(RED);
    gfx->setCursor(80, PR_Y+PR_H+10);
    gfx->print("En attente du GP-5...");
  }
}

void drawAll() {
  gfx->fillScreen(BLACK);
  drawBPM();
  drawTap(false);
  drawPresets();
  drawStatus();
}

void selectPreset(int p) {
  preset = p;
  if (connected) MIDI.sendControlChange(CC_PATCH, p, MIDI_CH);
  Serial.printf("Preset: %d\n", p);
  drawPresets();
}

// ════════════════════════════════════════════
//  CALLBACKS BLE-MIDI
// ════════════════════════════════════════════
void onConnect() {
  connected = true;
  Serial.println(">>> GP-5 CONNECTE!");
  drawAll();
}
void onDisconnect() {
  connected  = false;
  clkRunning = false;
  Serial.println("<<< GP-5 DECONNECTE");
  drawAll();
}

// ════════════════════════════════════════════
//  SETUP
// ════════════════════════════════════════════
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== GP-5 Watch Controller ===");

  // I2C avec pins CONFIRMÉS par scan
  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.setClock(400000);
  Serial.printf("I2C: SDA=%d SCL=%d\n", I2C_SDA, I2C_SCL);

  // Vérif touch
  Wire.beginTransmission(FT_ADDR);
  touchOK = (Wire.endTransmission() == 0);
  Serial.printf("FT3168 touch: %s\n", touchOK ? "OK" : "NON TROUVE");

  // Alimentation écran
  initPower();

  // Display
  Serial.println("Init display...");
  gfx->begin();
  gfx->fillScreen(BLACK);

  // Splash screen
  gfx->setTextColor(BLUE);
  gfx->setTextSize(2);
  gfx->setCursor(90, 220);
  gfx->print("GP-5 Watch");
  gfx->setTextColor(GREY);
  gfx->setTextSize(1);
  gfx->setCursor(110, 258);
  gfx->print("Connexion BLE...");

  Serial.printf("Display: %dx%d\n", gfx->width(), gfx->height());

  // BLE-MIDI — nom "GP5-watch"
  MIDI.begin();
  BLEMIDI.setHandleConnected(onConnect);
  BLEMIDI.setHandleDisconnected(onDisconnect);
  BLEMIDI.setName("GP5-watch");
  Serial.println("BLE actif — en attente GP-5...");

  delay(1500);
  drawAll();
}

// ════════════════════════════════════════════
//  LOOP
// ════════════════════════════════════════════
void loop() {
  MIDI.read();
  tickClock();

  TouchPoint tp = readTouch();
  unsigned long now = millis();

  if (tp.touched) {
    if (!held && (now - lastTouch > 60)) {
      held = true;
      lastTouch = now;
      Zone z = getZone(tp.x, tp.y);
      switch (z) {
        case ZONE_TAP: drawTap(true); doTap(); drawBPM(); break;
        case ZONE_A:   selectPreset(P_A); break;
        case ZONE_B:   selectPreset(P_B); break;
        case ZONE_C:   selectPreset(P_C); break;
        default: break;
      }
    }
  } else {
    if (held) {
      held = false;
      if (flash) { flash = false; delay(60); drawTap(false); }
    }
  }

  // Reset compteur tap après 3s (clock continue)
  if (tapN > 0 && !held && (now - lastTouch) > 3000)
    tapN = 0;

  // Refresh statut connexion
  static bool lastConn = false;
  if (connected != lastConn) {
    lastConn = connected;
    drawStatus();
    drawTap(false);
  }
}
