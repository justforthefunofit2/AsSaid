/*
 * GP-5 BLE-MIDI Controller — Waveshare ESP32-S3-Touch-AMOLED-2.06
 * VERSION 3  (2026-02-28)
 * ─────────────────────────────────────────────────────────────────
 * CORRECTIONS v3 :
 *   [FIX DISPLAY] Constructor CO5300 sans dimensions custom → width=0 corrigé
 *                 begin() sans fréquence forcée (80MHz cassait l'init)
 *                 Délai 500ms post-RST pour boot CO5300
 *   [FOND NOIR]   fillScreen(BLACK) comme demandé
 *   [MIDI TAP]    CC69 conservé + Beat Clock 0xF8 uniquement si delay en sync
 *
 * PINS CONFIRMÉS : SDA=15, SCL=14, AXP=0x34, FT3168=0x38
 * BOARD : ESP32S3 Dev Module | Flash=32MB | PSRAM=OPI | USB CDC=ON
 */

#include <Wire.h>
#include <Arduino_GFX_Library.h>
#include <BLEMIDI_Transport.h>
#include <hardware/BLEMIDI_ESP32.h>

// ── Types en premier ───────────────────────
struct TouchPoint { int x; int y; bool touched; };
enum Zone { ZONE_NONE, ZONE_TAP, ZONE_A, ZONE_B, ZONE_C };

// ── Pins display ───────────────────────────
#define LCD_CS    12
#define LCD_SCLK  11
#define LCD_D0     4
#define LCD_D1     5
#define LCD_D2     6
#define LCD_D3     7
#define LCD_RST    8

// ── Pins I2C (confirmés scan) ──────────────
#define I2C_SDA   15
#define I2C_SCL   14
#define AXP_ADDR  0x34
#define FT_ADDR   0x38

// ── [FIX] CO5300 sans dimensions custom ───
// Passer 410,502 causait width()=0.
// Le driver a ses propres dimensions internes.
Arduino_DataBus *bus = new Arduino_ESP32QSPI(
  LCD_CS, LCD_SCLK, LCD_D0, LCD_D1, LCD_D2, LCD_D3);
Arduino_GFX *gfx = new Arduino_CO5300(bus, LCD_RST, 0, false);

// Dimensions après begin() — seront lues dynamiquement
int LCD_W = 410;  // valeur fallback
int LCD_H = 502;

// ── BLE-MIDI ───────────────────────────────
BLEMIDI_CREATE_DEFAULT_INSTANCE();

// ── MIDI config ────────────────────────────
#define MIDI_CH   1
#define CC_PATCH  0
#define CC_TAP   69   // CTL physique GP-5 (à vérifier dans Global>MIDI)
#define P_A      50
#define P_B      51
#define P_C      52

// ── Couleurs ───────────────────────────────
#define BLACK   0x0000
#define WHITE   0xFFFF
#define GREY    0x4208
#define MGREY   0x7BEF
#define BLUE    0x025F
#define LBLUE   0x04BF
#define CYAN    0x07FF
#define GREEN   0x07E0
#define RED     0xF800
#define ORANGE  0xFC60
#define YELLOW  0xFFE0

// ── Layout ─────────────────────────────────
#define TAP_X   55
#define TAP_Y   60
#define TAP_W   300
#define TAP_H   260
#define TAP_R   25
#define PR_Y    375
#define PR_H    85
#define PR_R    16
#define PA_X    25
#define PB_X    155
#define PC_X    285
#define PR_W    100

// ── État ───────────────────────────────────
bool          connected  = false;
int           preset     = P_A;
float         bpm        = 0;
bool          clkRunning = false;
unsigned long tapT[4]    = {0,0,0,0};
int           tapN       = 0;
unsigned long clkInt     = 0;
unsigned long lastClk    = 0;
unsigned long lastTouch  = 0;
bool          held       = false;
bool          flash      = false;
bool          touchOK    = false;
bool          dispOK     = false;

// ── AXP2101 ────────────────────────────────
void axpWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(AXP_ADDR);
  Wire.write(reg); Wire.write(val);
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
  if (Wire.endTransmission() != 0) { Serial.println("AXP: absent!"); return; }
  axpWrite(0x96, 0x05); axpWrite(0x90, axpRead(0x90)|0x04); delay(20); // ALDO2=1.8V
  axpWrite(0x97, 0x14); axpWrite(0x90, axpRead(0x90)|0x08); delay(20); // ALDO3=3.3V
  axpWrite(0x99, 0x14); axpWrite(0x90, axpRead(0x90)|0x80); delay(100);// DLDO1=3.3V
  Serial.printf("AXP OK reg90=0x%02X\n", axpRead(0x90));
}

// ── Touch FT3168 ───────────────────────────
TouchPoint readTouch() {
  TouchPoint tp = {0,0,false};
  if (!touchOK) return tp;
  Wire.beginTransmission(FT_ADDR);
  Wire.write(0x02);
  if (Wire.endTransmission(false) != 0) return tp;
  Wire.requestFrom((uint8_t)FT_ADDR, (uint8_t)6);
  if (Wire.available() < 6) return tp;
  uint8_t n=Wire.read()&0x0F, xh=Wire.read(), xl=Wire.read(),
          yh=Wire.read(), yl=Wire.read(); Wire.read();
  if (n > 0) { tp.x=((xh&0x0F)<<8)|xl; tp.y=((yh&0x0F)<<8)|yl; tp.touched=true; }
  return tp;
}

// ── Zones ──────────────────────────────────
Zone getZone(int x, int y) {
  if (x>=TAP_X&&x<=TAP_X+TAP_W&&y>=TAP_Y&&y<=TAP_Y+TAP_H) return ZONE_TAP;
  if (y>=PR_Y&&y<=PR_Y+PR_H) {
    if (x>=PA_X&&x<=PA_X+PR_W) return ZONE_A;
    if (x>=PB_X&&x<=PB_X+PR_W) return ZONE_B;
    if (x>=PC_X&&x<=PC_X+PR_W) return ZONE_C;
  }
  return ZONE_NONE;
}

// ── Tap Tempo ──────────────────────────────
void doTap() {
  unsigned long now = micros();
  tapT[0]=tapT[1]; tapT[1]=tapT[2]; tapT[2]=tapT[3]; tapT[3]=now;
  if (tapN < 4) tapN++;
  if (tapN >= 2) {
    unsigned long sum=0; int cnt=0;
    for (int i=1;i<4;i++)
      if (tapT[i]>0&&tapT[i-1]>0){sum+=tapT[i]-tapT[i-1];cnt++;}
    if (cnt>0) {
      unsigned long avg=sum/cnt;
      bpm=constrain(60000000.0f/avg,40.0f,240.0f);
      clkInt=avg/24UL; clkRunning=true; lastClk=micros();
      Serial.printf("TAP %.1f BPM\n",bpm);
    }
  }
  if (connected) {
    MIDI.sendControlChange(CC_TAP,127,MIDI_CH);
    delayMicroseconds(5000);
    MIDI.sendControlChange(CC_TAP,0,MIDI_CH);
  }
  flash=true;
}

// Beat Clock continu (delay MIDI sync seulement)
void tickClock() {
  if (!clkRunning||!connected||clkInt==0) return;
  unsigned long now=micros();
  if (now-lastClk>=clkInt) { MIDI.sendRealTime(midi::Clock); lastClk=now; }
}

// ── UI ─────────────────────────────────────
void drawBPM() {
  if (!dispOK) return;
  gfx->fillRect(TAP_X,12,TAP_W,44,BLACK);
  char buf[20];
  if (clkRunning) { sprintf(buf,"%.0f BPM",bpm); gfx->setTextColor(YELLOW); }
  else            { sprintf(buf,"-- BPM");        gfx->setTextColor(GREY);   }
  gfx->setTextSize(2);
  gfx->setCursor(TAP_X+(TAP_W-(int)strlen(buf)*12)/2,20);
  gfx->print(buf);
}

void drawTap(bool pressed) {
  if (!dispOK) return;
  uint16_t col = !connected ? GREY : pressed ? CYAN : BLUE;
  gfx->fillRoundRect(TAP_X,TAP_Y,TAP_W,TAP_H,TAP_R,col);
  gfx->setTextColor(pressed?BLACK:WHITE); gfx->setTextSize(4);
  gfx->setCursor(TAP_X+(TAP_W-72)/2, TAP_Y+65);  gfx->print("TAP");
  gfx->setTextSize(3);
  gfx->setCursor(TAP_X+(TAP_W-90)/2, TAP_Y+145); gfx->print("TEMPO");
  if (clkRunning) {
    char buf[8]; sprintf(buf,"%.0f",bpm);
    gfx->setTextSize(2); gfx->setTextColor(YELLOW);
    gfx->setCursor(TAP_X+(TAP_W-(int)strlen(buf)*12)/2, TAP_Y+210);
    gfx->print(buf);
  }
}

void drawPresets() {
  if (!dispOK) return;
  struct { int x; int p; const char* num; const char* lbl; } pr[3] = {
    {PA_X,P_A,"P50","CLEAN"},{PB_X,P_B,"P51","REVERB"},{PC_X,P_C,"P52","DELAY"}
  };
  for (auto& r : pr) {
    gfx->fillRoundRect(r.x,PR_Y,PR_W,PR_H,PR_R,preset==r.p?ORANGE:GREY);
    gfx->setTextColor(WHITE); gfx->setTextSize(2);
    gfx->setCursor(r.x+22,PR_Y+16); gfx->print(r.num);
    gfx->setTextSize(1);
    gfx->setCursor(r.x+(PR_W-(int)strlen(r.lbl)*6)/2,PR_Y+50); gfx->print(r.lbl);
  }
}

void drawStatus() {
  if (!dispOK) return;
  gfx->fillRect(0,PR_Y+PR_H+4,LCD_W,20,BLACK);
  gfx->setTextSize(1);
  if (connected) {
    gfx->setTextColor(GREEN);
    gfx->setCursor(50,PR_Y+PR_H+8); gfx->print("BLE MIDI Connecte - GP-5");
  } else {
    gfx->setTextColor(RED);
    gfx->setCursor(75,PR_Y+PR_H+8); gfx->print("En attente du GP-5...");
  }
}

void drawAll() {
  if (!dispOK) return;
  gfx->fillScreen(BLACK);  // ← FOND NOIR
  drawBPM(); drawTap(false); drawPresets(); drawStatus();
}

void selectPreset(int p) {
  preset=p;
  if (connected) MIDI.sendControlChange(CC_PATCH,p,MIDI_CH);
  Serial.printf("Preset %d\n",p);
  drawPresets();
}

// ── BLE Callbacks ──────────────────────────
void onConnect()    { connected=true;  Serial.println(">>> GP-5 CONNECTE!"); drawAll(); }
void onDisconnect() { connected=false; clkRunning=false; Serial.println("<<< DECONNECTE"); drawAll(); }

// ════════════════════════════════════════════
//  SETUP
// ════════════════════════════════════════════
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== GP-5 Watch v3 ===");

  // I2C
  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.setClock(400000);
  Wire.beginTransmission(FT_ADDR);
  touchOK = (Wire.endTransmission()==0);
  Serial.printf("FT3168: %s\n", touchOK?"OK":"ABSENT");

  // Alimentation AVANT display
  initPower();

  // ── [FIX DISPLAY] RST long + begin() sans fréquence ──
  pinMode(LCD_RST, OUTPUT);
  digitalWrite(LCD_RST, LOW);  delay(300);
  digitalWrite(LCD_RST, HIGH); delay(500);  // ← 500ms pour boot CO5300

  dispOK = gfx->begin();  // ← PAS de fréquence forcée en v3

  // Lire les dimensions réelles du driver
  if (gfx->width()  > 0) LCD_W = gfx->width();
  if (gfx->height() > 0) LCD_H = gfx->height();
  Serial.printf("Display: %s — %dx%d\n", dispOK?"OK":"ECHEC", LCD_W, LCD_H);

  if (dispOK) {
    gfx->fillScreen(BLACK);
    gfx->setTextColor(BLUE); gfx->setTextSize(2);
    gfx->setCursor(90, 210); gfx->print("GP-5 Watch");
    gfx->setTextColor(GREY); gfx->setTextSize(1);
    gfx->setCursor(95, 248); gfx->print("v3 - connexion BLE...");
  }

  // ── BLE-MIDI : setName AVANT begin ──
  BLEMIDI.setName("GP5-watch");
  BLEMIDI.setHandleConnected(onConnect);
  BLEMIDI.setHandleDisconnected(onDisconnect);
  MIDI.begin();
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
    if (!held && (now-lastTouch > 60)) {
      held=true; lastTouch=now;
      Zone z=getZone(tp.x,tp.y);
      switch(z) {
        case ZONE_TAP: drawTap(true); doTap(); drawBPM(); break;
        case ZONE_A:   selectPreset(P_A); break;
        case ZONE_B:   selectPreset(P_B); break;
        case ZONE_C:   selectPreset(P_C); break;
        default: break;
      }
    }
  } else {
    if (held) { held=false; if(flash){flash=false; delay(60); drawTap(false);} }
  }

  if (tapN>0 && !held && (now-lastTouch)>3000) tapN=0;

  static bool lastConn=false;
  if (connected!=lastConn) { lastConn=connected; drawStatus(); drawTap(false); }
}
