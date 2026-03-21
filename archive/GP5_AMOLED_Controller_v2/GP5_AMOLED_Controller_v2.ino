/*
 * GP-5 BLE-MIDI Controller — Waveshare ESP32-S3-Touch-AMOLED-2.06
 * VERSION 2  (2026-02-28)
 * ─────────────────────────────────────────────────────────────────
 * CORRECTIONS v2 :
 *   [FIX 1] Display : RST pulsé manuellement AVANT gfx->begin(80MHz)
 *           → gfx->begin() retournait 0 (width=0) en v1
 *   [FIX 2] BLE     : BLEMIDI.setName() doit être appelé AVANT MIDI.begin()
 *           → en v1 le nom était ignoré, GP-5 ne trouvait pas "GP5-watch"
 *   [FIX 3] UI      : fond BLANC, textes noirs pour visibilité maximale
 *
 * PINS CONFIRMÉS PAR SCAN I2C (v1) :
 *   SDA=15, SCL=14  (inversé vs documentation!)
 *
 * LIBRAIRIES REQUISES :
 *   - GFX Library for Arduino  (moononournation)  — Library Manager
 *   - MIDI Library             (Francois Best)    — Library Manager
 *   - NimBLE-Arduino           (h2zero)           — Library Manager
 *   - Arduino-BLE-MIDI         (lathoub)          — GitHub ZIP
 *
 * BOARD : ESP32S3 Dev Module | Flash=32MB | PSRAM=OPI | USB CDC=ON
 */

#include <Wire.h>
#include <Arduino_GFX_Library.h>
#include <BLEMIDI_Transport.h>
#include <hardware/BLEMIDI_ESP32.h>

// ════════════════════════════════════════════
//  TYPES — déclarés en premier (obligatoire Arduino)
// ════════════════════════════════════════════
struct TouchPoint { int x; int y; bool touched; };
enum Zone { ZONE_NONE, ZONE_TAP, ZONE_A, ZONE_B, ZONE_C };

// ════════════════════════════════════════════
//  PINS DISPLAY — CO5300 QSPI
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

// ════════════════════════════════════════════
//  PINS I2C — CONFIRMÉS PAR SCAN
// ════════════════════════════════════════════
#define I2C_SDA   15
#define I2C_SCL   14
#define AXP_ADDR  0x34
#define FT_ADDR   0x38

// ════════════════════════════════════════════
//  DISPLAY — CO5300 via QSPI 80MHz
// ════════════════════════════════════════════
Arduino_DataBus *bus = new Arduino_ESP32QSPI(
  LCD_CS, LCD_SCLK, LCD_D0, LCD_D1, LCD_D2, LCD_D3);
Arduino_GFX *gfx = new Arduino_CO5300(
  bus, LCD_RST, 0 /*rotation*/, false /*IPS*/, LCD_W, LCD_H);

// ════════════════════════════════════════════
//  BLE-MIDI
// ════════════════════════════════════════════
BLEMIDI_CREATE_DEFAULT_INSTANCE();

// ════════════════════════════════════════════
//  MIDI CONFIG — Valeton GP-5
// ════════════════════════════════════════════
#define MIDI_CH   1
#define CC_PATCH  0
#define CC_CTL   69
#define P_A      50
#define P_B      51
#define P_C      52

// ════════════════════════════════════════════
//  COULEURS RGB565 — fond BLANC
// ════════════════════════════════════════════
#define BLACK    0x0000
#define WHITE    0xFFFF
#define LGREY    0xC618   // gris clair
#define MGREY    0x7BEF   // gris moyen
#define DGREY    0x4208   // gris foncé
#define BLUE     0x025F
#define LBLUE    0x5D5F   // bleu clair bouton TAP
#define CYAN     0x07FF
#define GREEN    0x07E0
#define DKGREEN  0x03E0
#define RED      0xF800
#define ORANGE   0xFC60
#define YELLOW   0xFFE0

// ════════════════════════════════════════════
//  LAYOUT — 410×502px, marges pour coins arrondis
// ════════════════════════════════════════════
#define TAP_X    55
#define TAP_Y    60
#define TAP_W   300
#define TAP_H   260
#define TAP_R    25
#define PR_Y    375
#define PR_H     85
#define PR_R     16
#define PA_X     25
#define PB_X    155
#define PC_X    285
#define PR_W    100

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
  Wire.requestFrom((uint8_t)AXP_ADDR, (uint8_t)1);
  return Wire.available() ? Wire.read() : 0;
}

void initPower() {
  Wire.beginTransmission(AXP_ADDR);
  if (Wire.endTransmission() != 0) {
    Serial.println("AXP2101: INTROUVABLE!");
    return;
  }
  Serial.println("AXP2101: init rails...");

  // ALDO2 = 1.8V → VDDIO écran
  axpWrite(0x96, 0x05);
  axpWrite(0x90, axpRead(0x90) | 0x04);
  delay(20);

  // ALDO3 = 3.3V → VCC écran
  axpWrite(0x97, 0x14);
  axpWrite(0x90, axpRead(0x90) | 0x08);
  delay(20);

  // DLDO1 = 3.3V → backlight
  axpWrite(0x99, 0x14);
  axpWrite(0x90, axpRead(0x90) | 0x80);
  delay(100);  // ← délai plus long pour stabilisation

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
  Wire.read();  // padding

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

  // CC69 toggle — simule bouton CTL physique sur GP-5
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
//  UI — FOND BLANC
// ════════════════════════════════════════════
void drawBPM() {
  gfx->fillRect(TAP_X, 12, TAP_W, 44, WHITE);
  gfx->setTextSize(2);
  char buf[20];
  if (clkRunning) {
    sprintf(buf, "%.0f BPM", bpm);
    gfx->setTextColor(BLUE);
  } else {
    sprintf(buf, "-- BPM");
    gfx->setTextColor(MGREY);
  }
  int px = TAP_X + (TAP_W - (int)strlen(buf) * 12) / 2;
  gfx->setCursor(px, 20);
  gfx->print(buf);
}

void drawTap(bool pressed) {
  uint16_t bg;
  if (!connected)    bg = LGREY;
  else if (pressed)  bg = CYAN;
  else               bg = LBLUE;

  gfx->fillRoundRect(TAP_X, TAP_Y, TAP_W, TAP_H, TAP_R, bg);

  // Bordure noire pour visibilité sur fond blanc
  gfx->drawRoundRect(TAP_X, TAP_Y, TAP_W, TAP_H, TAP_R, BLACK);

  gfx->setTextColor(pressed ? BLACK : WHITE);
  gfx->setTextSize(4);
  gfx->setCursor(TAP_X + (TAP_W - 72) / 2, TAP_Y + 65);
  gfx->print("TAP");
  gfx->setTextSize(3);
  gfx->setCursor(TAP_X + (TAP_W - 90) / 2, TAP_Y + 145);
  gfx->print("TEMPO");

  // BPM à l'intérieur du bouton si actif
  if (clkRunning) {
    char buf[12];
    sprintf(buf, "%.0f", bpm);
    gfx->setTextSize(2);
    gfx->setTextColor(pressed ? BLACK : YELLOW);
    int px = TAP_X + (TAP_W - (int)strlen(buf)*12) / 2;
    gfx->setCursor(px, TAP_Y + 210);
    gfx->print(buf);
  }
}

void drawPresets() {
  // P50
  gfx->fillRoundRect(PA_X, PR_Y, PR_W, PR_H, PR_R, preset==P_A ? ORANGE : MGREY);
  gfx->drawRoundRect(PA_X, PR_Y, PR_W, PR_H, PR_R, BLACK);
  gfx->setTextColor(WHITE); gfx->setTextSize(2);
  gfx->setCursor(PA_X+22, PR_Y+16); gfx->print("P50");
  gfx->setTextSize(1);
  gfx->setCursor(PA_X+20, PR_Y+50); gfx->print("CLEAN");

  // P51
  gfx->fillRoundRect(PB_X, PR_Y, PR_W, PR_H, PR_R, preset==P_B ? ORANGE : MGREY);
  gfx->drawRoundRect(PB_X, PR_Y, PR_W, PR_H, PR_R, BLACK);
  gfx->setTextColor(WHITE); gfx->setTextSize(2);
  gfx->setCursor(PB_X+22, PR_Y+16); gfx->print("P51");
  gfx->setTextSize(1);
  gfx->setCursor(PB_X+16, PR_Y+50); gfx->print("REVERB");

  // P52
  gfx->fillRoundRect(PC_X, PR_Y, PR_W, PR_H, PR_R, preset==P_C ? ORANGE : MGREY);
  gfx->drawRoundRect(PC_X, PR_Y, PR_W, PR_H, PR_R, BLACK);
  gfx->setTextColor(WHITE); gfx->setTextSize(2);
  gfx->setCursor(PC_X+22, PR_Y+16); gfx->print("P52");
  gfx->setTextSize(1);
  gfx->setCursor(PC_X+20, PR_Y+50); gfx->print("DELAY");
}

void drawStatus() {
  gfx->fillRect(0, PR_Y+PR_H+4, LCD_W, 20, WHITE);
  gfx->setTextSize(1);
  if (connected) {
    gfx->setTextColor(DKGREEN);
    gfx->setCursor(50, PR_Y+PR_H+8);
    gfx->print("BLE MIDI Connecte - GP-5");
  } else {
    gfx->setTextColor(RED);
    gfx->setCursor(75, PR_Y+PR_H+8);
    gfx->print("En attente du GP-5...");
  }
}

void drawAll() {
  gfx->fillScreen(WHITE);     // ← FOND BLANC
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
  Serial.println("\n=== GP-5 Watch Controller v2 ===");

  // ── I2C ──────────────────────────────────
  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.setClock(400000);
  Serial.printf("I2C: SDA=%d SCL=%d\n", I2C_SDA, I2C_SCL);

  // Vérif touch
  Wire.beginTransmission(FT_ADDR);
  touchOK = (Wire.endTransmission() == 0);
  Serial.printf("FT3168: %s\n", touchOK ? "OK" : "NON TROUVE");

  // ── ALIMENTATION écran (AXP2101) ─────────
  initPower();

  // ── [FIX 1] DISPLAY : RST manuel AVANT begin ──
  // Le driver gfx ne pulse pas toujours le RST correctement.
  // On le fait manuellement pour forcer l'init hardware du CO5300.
  Serial.println("Display: reset manuel...");
  pinMode(LCD_RST, OUTPUT);
  digitalWrite(LCD_RST, LOW);
  delay(200);
  digitalWrite(LCD_RST, HIGH);
  delay(200);

  Serial.println("Display: begin(80MHz)...");
  bool ok = gfx->begin(80000000UL);   // ← vitesse QSPI explicite
  if (!ok) {
    Serial.println("Display: ECHEC begin() ! Vérifier câblage QSPI.");
  } else {
    Serial.printf("Display OK: %d x %d\n", gfx->width(), gfx->height());
  }

  // Splash rapide — fond blanc
  gfx->fillScreen(WHITE);
  gfx->setTextColor(BLUE);
  gfx->setTextSize(2);
  gfx->setCursor(90, 210);
  gfx->print("GP-5 Watch");
  gfx->setTextColor(MGREY);
  gfx->setTextSize(1);
  gfx->setCursor(105, 248);
  gfx->print("v2 — connexion BLE...");

  // ── [FIX 2] BLE-MIDI : setName AVANT begin ───
  // L'ordre est critique : le nom BLE doit être défini
  // avant que la stack NimBLE démarre l'advertising.
  Serial.println("BLE: config...");
  BLEMIDI.setName("GP5-watch");                  // ← EN PREMIER
  BLEMIDI.setHandleConnected(onConnect);
  BLEMIDI.setHandleDisconnected(onDisconnect);
  MIDI.begin();                                   // ← APRÈS setName
  Serial.println("BLE: advertising 'GP5-watch'");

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

  // Reset compteur tap après 3s d'inactivité (clock continue)
  if (tapN > 0 && !held && (now - lastTouch) > 3000)
    tapN = 0;

  // Refresh statut connexion BLE
  static bool lastConn = false;
  if (connected != lastConn) {
    lastConn = connected;
    drawStatus();
    drawTap(false);
  }
}
