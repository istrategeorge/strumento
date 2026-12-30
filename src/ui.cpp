// ─────────────────────────────────────────────────────────────────────────────
//  STRUMENTO — La Marzocco companion UI
//
//  Idle   : ivory enamel panel · single chronograph dial · brass hairlines
//  Brewing: warm-black watch face · sweeping LM-red second hand · big numerals
//
//  Design notes:
//    • One accent colour (LM_RED). Everything else is ivory/ink/brass.
//    • Letterspaced small-caps for every label — drawn char-by-char.
//    • No rounded rects on the light theme; only hairlines and circles.
//    • Dial bezel = four concentric rings (ink/brass/brass-hi/paper) for the
//      lathed-metal look of the real brew gauge.
// ─────────────────────────────────────────────────────────────────────────────
#include "ui.h"
#include "config.h"
#include "lm_cloud.h"
#include "lm_ble.h"
#include "scale.h"
#include "shotlog.h"
#include "phonesync.h"
#include "dose.h"
#include "ota.h"
#include "storage.h"
#include "keyboard.h"
#include "fonts.h"
#include "version.h"
#include <time.h>
#include <sys/time.h>

using namespace cfg;
namespace ui {

// ── theme ── dark mode reuses the brewing palette everywhere ────────────────
static bool g_dark = false;
static constexpr uint16_t NIGHT_LO = 0x2104;       // hairlines/separators on dark
static inline uint16_t BG()    { return g_dark?NIGHT   :IVORY;    }
static inline uint16_t BG_LO() { return g_dark?NIGHT_LO:IVORY_LO; }
static inline uint16_t FG()    { return g_dark?LUME    :INK;      }
static inline uint16_t FACE()  { return g_dark?NIGHT   :PAPER;    }
void setDark(bool d){ g_dark=d; }

// ── temperature unit ────────────────────────────────────────────────────────
static inline float c2disp(float c){ return settings.fahrenheit?c*1.8f+32.f:c; }
static inline float disp2c(float d){ return settings.fahrenheit?(d-32.f)/1.8f:d; }
static inline float tempStep()     { return settings.fahrenheit?1.f:0.5f; }

// VLW handles parsed once at boot — switching is then a pointer swap.
struct AAFont {
  lgfx::PointerWrapper data;
  lgfx::VLWfont        vlw;
  void load(const uint8_t* p, size_t n){ data.set(p,n); vlw.loadFont(&data); }
};
static AAFont AA_WORDMARK, AA_SERIF_SM, AA_LABEL, AA_LABEL_SM, AA_NUM_LG, AA_NUM_MD;
#define F_WORDMARK  AA_WORDMARK.vlw
#define F_SERIF_SM  AA_SERIF_SM.vlw
#define F_LABEL     AA_LABEL.vlw
#define F_LABEL_SM  AA_LABEL_SM.vlw
#define F_NUM_LG    AA_NUM_LG.vlw
#define F_NUM_MD    AA_NUM_MD.vlw

enum class Screen { Home, Brewing, Controls, Settings, Stats, Policy };
static Screen   g_scr = Screen::Home;
static volatile bool g_dirty = true;   // also set from the cloud/BLE tasks (onChange)
static M5Canvas g_can(&M5.Display);
static uint32_t g_lastFrame = 0;
static float    g_shotHold = 0;       // seconds shown briefly after brew ends
static uint32_t g_shotHoldUntil = 0;  // millis() deadline for the post-shot freeze
static constexpr uint32_t SHOT_HOLD_UNTIL_TAP = UINT32_MAX;
static float    g_dbgBrewSec = -1;    // <0 = live; ≥0 = forced brewing seconds
static bool     g_dbgOn      = false; // force "machine on" view on Home
static int      g_ctrlScroll = 0;     // px offset into Controls content
static int      g_ctrlMax    = 0;
static bool     g_dragging   = false;
static int      g_dragStartY = 0, g_dragStartScroll = 0;
static int      g_dragStartX = 0;
static int      g_homePage   = 0;       // 0=dial 1=tally 2=clock
static constexpr int HOME_PAGES = 3;
static uint32_t g_vibOffAt   = 0;       // non-blocking haptic deadline
static uint8_t  g_baseRot    = 1;       // display rotation as M5Unified set it up

// Grind picker: offered over Home once the beans are weighed (or by tapping the
// infoline), 0.1 steps around the grind the next shot would copy. +/-3 steps fit on
// screen; the strip drags sideways for the rest.
static bool     g_grindOpen    = false;
static uint32_t g_grindCloseAt = 0;
static constexpr uint32_t GRIND_OPEN_MS = 45000;
static constexpr int      GRIND_STEPS   = 15;    // each side, 0.1 apart
static constexpr int      GRIND_SHOWN   = 3;     // each side, without dragging
static constexpr int      GRIND_TW = 40, GRIND_PITCH = GRIND_TW + 4;   // tile, tile + gap
static constexpr float    GRIND_MAX     = 16.0f; // top of the range Dial-In accepts
static int      g_grindX       = 0;     // strip offset in px; 0 = base in the middle
static int      g_dragStartGrind = 0;
static bool     g_bagsOpen     = false; // the picker shows the open bags instead

// ── power / battery ─────────────────────────────────────────────────────────
static constexpr uint8_t BRIGHT_FULL = 200, BRIGHT_DIM = 20;
static int8_t   g_batPct       = -1;      // 0-100, -1 = unknown
static bool     g_batChg       = false;
static bool     g_dimmed       = false;
static uint32_t g_lastActivity = 0;
static constexpr uint8_t DIM_OPTS[]   = {0,15,30,60,120};
static constexpr uint8_t SLEEP_OPTS[] = {0,1,2,5,10,30};
static constexpr uint8_t BF_OPTS[]    = {0,20,30,40,60,80,100};
template<size_t N>
static uint8_t nextOpt(const uint8_t (&a)[N], uint8_t cur){
  for(size_t i=0;i<N;++i) if(a[i]==cur) return a[(i+1)%N];
  return a[0];
}
// Screen-off standby: backlight + panel off, WiFi/Bluetooth stay connected, so a
// paddle pull (shot or flush) or a touch brings the display straight back.
static bool g_screenOff = false;
static void screenOff(){
  g_screenOff=true; g_dimmed=false;
  M5.Display.setBrightness(0); M5.Display.sleep();
}
static void screenOn(){
  if (!g_screenOff) return;
  g_screenOff=false;
  M5.Display.wakeup(); M5.Display.setBrightness(BRIGHT_FULL);
}
static void noteActivity(){
  g_lastActivity=millis();
  screenOn();
  if (g_dimmed){ g_dimmed=false; M5.Display.setBrightness(BRIGHT_FULL); }
}
static void goToSleep(){
  M5.Power.setVibration(0);
  M5.Speaker.tone(1400,40); delay(60);
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setBrightness(0);
  M5.Power.powerOff();          // AXP shutdown — power button wakes (cold boot)
  M5.Power.deepSleep(0, true);  // PMIC-less fallback: ESP deep sleep, touch wake
  esp_deep_sleep_start();       // last resort — never returns
}
// Idle auto-sleep. On USB power keep the device connected with just the screen
// off, so moving the paddle wakes it; on battery, power off as before.
static bool onUsbPower(){
  int16_t vbus = M5.Power.getVBUSVoltage();           // mV, -1/0 if unknown
  bool chg = M5.Power.isCharging()==m5::Power_Class::is_charging;
  Serial.printf("[pwr] vbus=%d mV charging=%d\n", vbus, chg);
  return vbus > 4000 || chg;
}
static void autoSleep(){
  if (onUsbPower()) { Serial.println("[pwr] idle: screen off, staying connected"); screenOff(); }
  else              { Serial.println("[pwr] idle on battery: power off");        goToSleep(); }
}

struct Btn { int x,y,w,h; std::function<void()> tap; };
static std::vector<Btn> g_btns;

static void applyFlip(){
  M5.Display.setRotation(settings.flipScreen ? (g_baseRot+2)&3 : g_baseRot);
}
static float grindAt(int d){ return roundf(shotlog::grindBase()*10 + d)/10; }
static bool  grindValid(int d){
  float v=grindAt(d); return d==0 || (v>=0 && v<=GRIND_MAX);
}
// Stop where the outermost usable tile sits at the edge of the screen.
static void clampGrind(){
  int lo=-GRIND_STEPS, hi=GRIND_STEPS;
  while (lo<0 && !grindValid(lo)) ++lo;
  while (hi>0 && !grindValid(hi)) --hi;
  g_grindX = constrain(g_grindX, min(0,lo+GRIND_SHOWN)*GRIND_PITCH,
                                 max(0,hi-GRIND_SHOWN)*GRIND_PITCH);
}
// Another open bag than the one in use, so there's something to choose.
static bool bagChoice(){
  uint32_t cur=shotlog::currentBag();
  for (auto& b:shotlog::bags()) if (b.key!=cur) return true;
  return false;
}
static void openGrind(){
  // nothing to offer until the app has sent a grind or several bags
  g_bagsOpen = shotlog::grindBase() <= 0;
  if (g_bagsOpen && !bagChoice()) return;
  // start on what's selected: the pick if there is one, else the base
  float pick = shotlog::pickedGrind();
  g_grindX = isnan(pick) ? 0 : (int)lroundf((pick-shotlog::grindBase())*10)*GRIND_PITCH;
  clampGrind();
  g_grindOpen=true; g_grindCloseAt=millis()+GRIND_OPEN_MS; g_dirty=true;
}
static void closeGrind(){ g_grindOpen=false; g_dirty=true; }

// ── helpers ──────────────────────────────────────────────────────────────────
static int64_t epochMs() {
  struct timeval tv; gettimeofday(&tv,nullptr);
  return (int64_t)tv.tv_sec*1000 + tv.tv_usec/1000;
}
static String fmtClock() {
  time_t now = time(nullptr); struct tm t; localtime_r(&now,&t);
  char b[8]; snprintf(b,sizeof b,"%02d:%02d",t.tm_hour,t.tm_min); return b;
}
static String ago(int64_t atMs) {
  if (!atMs) return "—";
  int64_t s = (epochMs()-atMs)/1000;
  if (s<90)     return String((int)s)+"s";
  if (s<5400)   return String((int)(s/60))+"m";
  if (s<172800) return String((int)(s/3600))+"h";
  return String((int)(s/86400))+"d";
}
// "50" for whole grams, "50.5" otherwise
static String grams(float g){
  char b[12]; snprintf(b,sizeof b,(fabsf(g-roundf(g))<0.05f)?"%.0f":"%.1f",g); return b;
}
static String hhmm(int min){ char b[24]; snprintf(b,sizeof b,"%02d:%02d",min/60,min%60); return b; }

static void applyTimeZone() {
  configTzTime(cfg::timeZoneChoice(settings.timeZoneIndex).posix, cfg::NTP_POOL);
}

// Letterspaced small-caps. M5GFX has no tracking, so draw glyph-by-glyph.
static int tracked(int x, int y, const char* s, int track,
                   uint16_t col, const lgfx::IFont* f, lgfx::textdatum_t d=top_left) {
  g_can.setFont(f); g_can.setTextColor(col); g_can.setTextDatum(top_left);
  char ch[2]={0,0};
  int total=0; for(const char*p=s;*p;++p){ ch[0]=*p; total += g_can.textWidth(ch)+track; }
  total -= track;
  int cx = x;
  if (d==top_center||d==middle_center||d==bottom_center) cx -= total/2;
  if (d==top_right ||d==middle_right ||d==bottom_right ) cx -= total;
  int cy = y;
  if (d==middle_left||d==middle_center||d==middle_right) cy -= g_can.fontHeight()/2;
  for(const char*p=s;*p;++p){
    ch[0]=*p;
    g_can.drawString(ch,cx,cy);
    cx += g_can.textWidth(ch) + track;
  }
  return total;
}

// Subtle corner vignette.
static void vignette() {
  if (g_dark) return;                              // night needs no vignette
  for (int i=0;i<3;++i){
    int r=28-i*10;
    g_can.fillRect(0,0,r,r,IVORY_LO); g_can.fillRect(W-r,0,r,r,IVORY_LO);
    g_can.fillRect(0,H-r,r,r,IVORY_LO); g_can.fillRect(W-r,H-r,r,r,IVORY_LO);
  }
  g_can.fillCircle(28,28,28,IVORY);   g_can.fillCircle(W-28,28,28,IVORY);
  g_can.fillCircle(28,H-28,28,IVORY); g_can.fillCircle(W-28,H-28,28,IVORY);
}

// AA ring annulus (full circle).
static void ring(int cx,int cy,int rOuter,int rInner,uint16_t col,uint16_t bg){
  g_can.fillSmoothCircle(cx,cy,rOuter,col);
  g_can.fillSmoothCircle(cx,cy,rInner,bg);
}

// AA arc segment via short wide-lines along the curve.
static void smoothArc(int cx,int cy,float rad,float halfW,float a0,float a1,uint16_t col){
  if (a1<a0) std::swap(a0,a1);
  float step = 3.f;                                       // 3° segments
  float px=cx+cosf(a0*DEG_TO_RAD)*rad, py=cy+sinf(a0*DEG_TO_RAD)*rad;
  for(float a=a0+step; a<=a1+0.01f; a+=step){
    float aa=min(a,a1);
    float x=cx+cosf(aa*DEG_TO_RAD)*rad, y=cy+sinf(aa*DEG_TO_RAD)*rad;
    g_can.drawWideLine(px,py,x,y,halfW,col);
    px=x; py=y;
  }
}

// Chronograph bezel: concentric AA rings.
static void bezel(int cx,int cy,int r,uint16_t face) {
  g_can.fillSmoothCircle(cx,cy,r+6,INK);
  g_can.fillSmoothCircle(cx,cy,r+5,BRASS);
  g_can.fillSmoothCircle(cx,cy,r+2,BRASS_HI);
  g_can.fillSmoothCircle(cx,cy,r,  face);
}

// Tick ring: n marks over a sweep, every `major`-th longer.
static void ticks(int cx,int cy,int r,int n,int major,float a0,float sweep,
                  uint16_t col,uint16_t colMajor) {
  for(int i=0;i<=n;++i){
    float a=(a0 + sweep*i/n)*DEG_TO_RAD, c=cosf(a), s=sinf(a);
    bool  m=(i%major==0);
    int   l=m?10:5;
    g_can.drawWideLine(cx+c*(r-2), cy+s*(r-2),
                       cx+c*(r-2-l), cy+s*(r-2-l),
                       m?1.0f:0.5f, m?colMajor:col);
  }
}

// Watch hand: AA tapered wedge + counterweight tail.
static void hand(int cx,int cy,int len,float deg,uint16_t col) {
  float a=deg*DEG_TO_RAD, c=cosf(a), s=sinf(a);
  g_can.drawWedgeLine(cx,cy, cx+c*len,cy+s*len, 2.0f,0.5f, col);   // blade
  g_can.drawWedgeLine(cx,cy, cx-c*14, cy-s*14,  1.0f,2.5f, col);   // tail
  g_can.drawSpot(cx,cy,4,INK);
  g_can.drawSpot(cx,cy,2,BRASS_HI);
}

// Horizontal hairline with optional centred caption.
static void hairline(int y, const char* cap=nullptr) {
  g_can.drawFastHLine(12,y,W-24,BRASS);
  if (cap) {
    int w = tracked(W/2, y-6, cap, 3, INK_40, &F_LABEL, top_center);
    g_can.fillRect(W/2-w/2-8, y-1, w+16, 3, BG());    // erase line under caption
    tracked(W/2, y-6, cap, 3, INK_40, &F_LABEL, top_center);
  }
}

static const char* boilerWord(lmcloud::BoilerStatus b){
  using B=lmcloud::BoilerStatus;
  switch(b){case B::Ready:return "READY";case B::HeatingUp:return "HEATING";
    case B::NoWater:return "NO WATER";case B::Off:return "OFF";
    case B::StandBy:return "STANDBY";default:return "—";}
}

// 20×10px cell, right-aligned at rx; bolt overlay while the AXP says charging.
static void batteryGlyph(int rx,int cy,uint16_t bg,uint16_t fg){
  if (g_batPct<0) return;
  const int bw=18, bh=10, nub=2;
  int bx=rx-bw-nub;
  g_can.fillRect(bx-2,cy-bh/2-2,bw+nub+4,bh+4,bg);          // erase hairline
  g_can.drawRect(bx,cy-bh/2,bw,bh,BRASS);
  g_can.fillRect(bx+bw,cy-2,nub,4,BRASS);
  int fw = (bw-4)*constrain((int)g_batPct,0,100)/100;
  uint16_t fc = g_batChg?BRASS_HI : (g_batPct<=15?LM_RED:fg);
  if (fw>0) g_can.fillRect(bx+2,cy-bh/2+2,fw,bh-4,fc);
  if (g_batChg){
    int mx=bx+bw/2;
    g_can.fillTriangle(mx+2,cy-bh/2+1, mx-2,cy+1, mx+1,cy+1, LM_RED);
    g_can.fillTriangle(mx-1,cy-1, mx+2,cy-1, mx-2,cy+bh/2-1, LM_RED);
  }
}

// ── header ───────────────────────────────────────────────────────────────────
static void header(const lmcloud::State& s, bool forceDark=false) {
  bool dark = forceDark || g_dark;
  uint16_t bg = dark?NIGHT:IVORY, fg = dark?LUME:INK_40;
  // hairline + wordmark
  g_can.drawFastHLine(12,20,W-24, dark?INK_40:BRASS);
  // wordmark in serif italic — closest to the etched logo on the grouphead
  g_can.setFont(&F_WORDMARK);
  g_can.setTextColor(dark?LUME:INK); g_can.setTextDatum(middle_center);
  String wm = s.modelName.isEmpty() ? "strumento" : s.modelName;
  wm.toLowerCase();
  int ww = g_can.textWidth(wm);
  g_can.fillRect(W/2-ww/2-8,10,ww+16,20,bg);
  g_can.drawString(wm, W/2, 19);
  // status dot · clock — clear hairline behind both
  // gold = live link to the machine (cloud WS or direct Bluetooth)
  uint16_t dot = (s.net==lmcloud::Net::WsLive || lmble::live())?BRASS_HI:
                 (s.net>=lmcloud::Net::AuthOk)?INK_40:LM_RED;
  g_can.fillRect(10,16,16,8,bg);
  g_can.drawSpot(18,19,2,dot);
  g_can.setFont(&F_LABEL_SM); g_can.setTextColor(fg);
  g_can.setTextDatum(middle_right);
  String ck=fmtClock(); int cw=g_can.textWidth(ck);
  g_can.fillRect(W-14-cw-38,12,cw+44,16,bg);      // clears clock + battery zone
  g_can.drawString(ck, W-14, 19);
  batteryGlyph(W-14-cw-10, 19, bg, fg);
}

// ── piano-key bottom bar ─────────────────────────────────────────────────────
static void keys(std::initializer_list<std::pair<const char*,std::function<void()>>> ks) {
  int n=ks.size(), i=0, kw=W/n;
  uint16_t line=g_dark?INK_40:BRASS, fg=FG();
  g_can.drawFastHLine(0,KEY_Y,W,line);
  for (auto& k:ks){
    int x=i*kw;
    if(i) g_can.drawFastVLine(x,KEY_Y+6,KEY_H-12,line);
    tracked(x+kw/2, KEY_Y+KEY_H/2, k.first, 1, fg, &F_LABEL, middle_center);
    g_btns.push_back({x,KEY_Y,kw,KEY_H,k.second});
    ++i;
  }
}

// ── HOME ── swipeable pages ──────────────────────────────────────────────────
// La Marzocco refuses REST reads until the account accepts its updated
// privacy policy — tell the user where to fix it instead of showing OFFLINE/0.
// Tapping it opens the on-device confirm screen.
static void policyNotice(const lmcloud::State& s,int cx,int cy){
  using PA = lmcloud::State::PolicyAccept;
  tracked(cx,cy-18,"ACCEPT",2,LM_RED,&F_LABEL,middle_center);
  tracked(cx,cy-2, "POLICY",2,LM_RED,&F_LABEL,middle_center);
  const char* sub = s.policyAccept==PA::Sending ? "SENDING..."
                  : s.policyAccept==PA::Failed  ? "FAILED - TAP"
                  :                               "TAP HERE";
  tracked(cx,cy+16,sub,1,INK_40,&F_LABEL_SM,middle_center);
  g_btns.push_back({cx-60,cy-60,120,120,[]{ g_scr=Screen::Policy; g_dirty=true; }});
}

static void homeDial(const lmcloud::State& s,bool on,float temp,
                     lmcloud::BoilerStatus cstat){
  const int cx=W/2, cy=106, r=66;
  float range = max(2.f, s.coffeeTempMax - s.coffeeTempMin);
  int   nT = max(4,(int)(range*2)), maj = max(1,(int)(range/2));
  bezel(cx,cy,r,FACE());
  ticks(cx,cy,r, nT,maj, 135,270, INK_40,FG());
  g_can.fillRect(cx-1, cy-r+2, 3, 8, LM_RED);
  if (on && temp>0){
    float frac=constrain((temp-s.coffeeTempMin)/range,0.f,1.f);
    float a=(135+270*frac)*DEG_TO_RAD;
    g_can.drawWedgeLine(cx+cosf(a)*(r-22),cy+sinf(a)*(r-22),
                        cx+cosf(a)*(r-6), cy+sinf(a)*(r-6), 1.5f,0.5f, LM_RED);
    // Needle + number show the live boiler temp (Bluetooth); a brass dot on
    // the rim marks the target so heat-up progress reads at a glance.
    if (!g_dbgOn && s.coffeeTempLive>0 && s.coffeeTarget>0){
      float tf=constrain((s.coffeeTarget-s.coffeeTempMin)/range,0.f,1.f);
      float ta=(135+270*tf)*DEG_TO_RAD;
      g_can.drawSpot(cx+cosf(ta)*(r-3), cy+sinf(ta)*(r-3), 3, BRASS_HI);
    }
    char tbuf[16]; snprintf(tbuf,sizeof tbuf,"%.0f",c2disp(temp));
    g_can.setFont(&F_NUM_LG); g_can.setTextColor(FG());
    g_can.setTextDatum(middle_center);
    int tw=g_can.textWidth(tbuf);
    g_can.drawString(tbuf, cx, cy-2);
    ring(cx+tw/2+6, cy-16, 3,2, INK_40, FACE());
    tracked(cx, cy+30, boilerWord(cstat), 3, FG(), &F_LABEL, middle_center);
  } else if (s.policyBlocked) {
    policyNotice(s,cx,cy);
  } else {
    tracked(cx,cy-2,
            s.machine==lmcloud::MachineStatus::StandBy?"STANDBY":"OFFLINE",
            4,INK_40,&F_LABEL,middle_center);
    g_can.drawSpot(cx,cy+28,3,INK_40);
  }
}

static void homeTally(const lmcloud::State& s){
  const int cx=W/2, cy=106, r=66;
  bezel(cx,cy,r,FACE());
  if (s.policyBlocked && s.totalCoffee==0){ policyNotice(s,cx,cy); return; }
  char n[10]; snprintf(n,sizeof n,"%d",s.totalCoffee);
  g_can.setFont(&F_NUM_LG); g_can.setTextColor(FG());
  g_can.setTextDatum(middle_center);
  g_can.drawString(n,cx,cy-8);
  tracked(cx,cy+26,"COFFEES",4,INK_40,&F_LABEL,middle_center);
  // last shot mark on the rim — fraction of a 60s sweep
  if (s.lastShotSec>0){
    float a=(-90+constrain(s.lastShotSec,0.f,60.f)*6.f)*DEG_TO_RAD;
    g_can.drawSpot(cx+cosf(a)*(r-6), cy+sinf(a)*(r-6), 3, LM_RED);
  }
}

static void homeClock(const lmcloud::State&){
  const int cx=W/2, cy=106, r=66;
  bezel(cx,cy,r,FACE());
  ticks(cx,cy,r, 60,5, -90,360, INK_40,FG());
  time_t now=time(nullptr); struct tm t; localtime_r(&now,&t);
  float ha=(-90 + (t.tm_hour%12 + t.tm_min/60.f)*30.f)*DEG_TO_RAD;
  float ma=(-90 +  t.tm_min*6.f)*DEG_TO_RAD;
  g_can.drawWedgeLine(cx,cy,cx+cosf(ha)*(r-30),cy+sinf(ha)*(r-30),2.5f,1.0f,FG());
  g_can.drawWedgeLine(cx,cy,cx+cosf(ma)*(r-12),cy+sinf(ma)*(r-12),1.5f,0.5f,LM_RED);
  g_can.drawSpot(cx,cy,4,INK); g_can.drawSpot(cx,cy,2,BRASS_HI);
}

static void renderHome(const lmcloud::State& s){
  g_can.fillScreen(BG()); vignette(); g_btns.clear();
  header(s);

  bool on = g_dbgOn || s.machine==lmcloud::MachineStatus::PoweredOn ||
            s.machine==lmcloud::MachineStatus::Brewing;
  float temp = g_dbgOn ? 93.f
             : s.coffeeTempLive>0 ? s.coffeeTempLive   // actual, over Bluetooth
             : s.coffeeTarget;                         // cloud only knows the target
  auto cstat = g_dbgOn ? lmcloud::BoilerStatus::Ready : s.coffeeStatus;

  switch(g_homePage){
    case 1:  homeTally(s);            break;
    case 2:  homeClock(s);            break;
    default: homeDial(s,on,temp,cstat);
  }

  // ── infoline + page dots (the dots double as the divider) ──
  const int ly=KEY_Y-12, dotW=(HOME_PAGES-1)*10;
  for(int i=0;i<HOME_PAGES;++i)
    g_can.drawSpot(W/2-dotW/2+i*10, ly, 2, i==g_homePage?BRASS:INK_40);

  int  cleanDays = s.lastCleanMs ? (int)((epochMs()-s.lastCleanMs)/86400000) : -1;
  bool cleanDue  = cleanDays > 7;
  uint16_t sinceBf = shotlog::shotsSinceBackflush();
  bool bfDue = settings.bfEvery && sinceBf >= settings.bfEvery;
  // Left: the beans just weighed (and where the shot should land), else the
  // last shot time.
  char l[28] = "";
  uint16_t lc = INK_40;
  float pick = shotlog::pickedGrind();
  if (dose::pending()){
    float tg = shotlog::target();
    if (!isnan(pick)) snprintf(l,sizeof l,"IN %.1f  G %.1f",dose::value(),pick);
    else if (tg > 0)  snprintf(l,sizeof l,"IN %.1f  OUT %s",dose::value(),grams(tg).c_str());
    else              snprintf(l,sizeof l,"IN %.1f G",dose::value());
    lc = BRASS;
  } else if (!isnan(pick)){
    snprintf(l,sizeof l,"NEXT  G %.1f",pick);
    lc = BRASS;
  } else if (s.lastShotSec>0){
    snprintf(l,sizeof l,"LAST  %.1fs",s.lastShotSec);
  }
  if (*l) tracked(W/2-dotW/2-12,ly,l,1,lc,&F_LABEL_SM,middle_right);
  // tap the left of the infoline to pick the next shot's grind
  if (shotlog::grindBase() > 0 || bagChoice())
    g_btns.push_back({0,ly-14,W/2-dotW/2-4,KEY_Y-(ly-14),[]{ openGrind(); }});
  // Right: maintenance first, then shots not yet in the Dial-In app (worth
  // knowing before switching the Core2 off), then how long since the last one.
  char rb[24] = "";
  uint16_t rc = INK_40;
  size_t toSync = shotlog::pendingCount();
  if (bfDue)         { snprintf(rb,sizeof rb,"BACKFLUSH  %u",(unsigned)sinceBf); rc=LM_RED; }
  else if (cleanDue) { snprintf(rb,sizeof rb,"CLEAN  %dd",cleanDays); rc=LM_RED; }
  else if (toSync)   { snprintf(rb,sizeof rb,"%u TO SYNC",(unsigned)toSync); rc=BRASS; }
  else if (s.lastShotSec>0) snprintf(rb,sizeof rb,"%s AGO",ago(s.lastShotAtMs).c_str());
  if (*rb) tracked(W/2+dotW/2+12,ly,rb,1,rc,&F_LABEL_SM,middle_left);

  keys({
    { on?"STANDBY":"WAKE", [on]{ lmcloud::setPower(!on); } },
    { "MACHINE", []{ g_scr=Screen::Controls; g_ctrlScroll=0; g_dirty=true; } },
    { "STATS",   []{ g_scr=Screen::Stats;    g_ctrlScroll=0; g_dirty=true; } },
  });
}

// ── GRIND — quick pick for the next shot ─────────────────────────────────────
static void renderGrind(const lmcloud::State& s){
  g_can.fillScreen(BG()); vignette(); g_btns.clear();
  header(s);
  float base = shotlog::grindBase(), pick = shotlog::pickedGrind();
  bool choice = bagChoice();
  const char* title = "GRIND";
  auto bags = shotlog::bags();
  for (auto& b:bags) if (choice && b.key==shotlog::currentBag()) title=b.name;
  int nw=tracked(W/2,36,title,choice?1:4,FG(),&F_LABEL,top_center);
  auto toBags=[]{ g_bagsOpen=true; g_dirty=true; };
  if (choice){                                     // the coffee; tap for the others
    int tx=W/2+nw/2+14;
    g_can.fillTriangle(tx-5,41,tx+5,41,tx,48,BRASS);
    g_btns.push_back({0,28,W,56,toBags});
  }
  char sub[40];
  if (dose::pending()) snprintf(sub,sizeof sub,"IN %.1f G   LAST %.1f",dose::value(),base);
  else                 snprintf(sub,sizeof sub,"LAST %.1f",base);
  tracked(W/2,62,sub,1,INK_40,&F_LABEL_SM,top_center);

  const int tw=GRIND_TW, th=76, ty=88;
  bool moreL=false, moreR=false;
  for(int d=-GRIND_STEPS; d<=GRIND_STEPS; ++d){
    if (!grindValid(d)) continue;
    float v=grindAt(d);
    int x=W/2-tw/2+d*GRIND_PITCH-g_grindX;
    if (x<0)    moreL=true;                        // cut off or off screen
    if (x+tw>W) moreR=true;
    if (x+tw<=0 || x>=W) continue;
    bool sel = isnan(pick) ? d==0 : fabsf(v-pick)<0.05f;
    uint16_t fg = sel ? PAPER : FG();
    g_can.fillSmoothRoundRect(x,ty,tw,th,6,sel?LM_RED:FACE());
    if (!sel) g_can.drawRoundRect(x,ty,tw,th,6,BRASS);
    char vb[8]; snprintf(vb,sizeof vb,"%.1f",v);
    g_can.setFont(&F_NUM_MD);
    const lgfx::IFont* vf = g_can.textWidth(vb) <= tw-6 ? (const lgfx::IFont*)&F_NUM_MD : &F_LABEL;
    g_can.setFont(vf); g_can.setTextColor(fg); g_can.setTextDatum(middle_center);
    g_can.drawString(vb, x+tw/2, ty+th/2-9);
    char db[8];
    if (d==0) snprintf(db,sizeof db,"SAME"); else snprintf(db,sizeof db,"%+.1f",d*0.1f);
    tracked(x+tw/2, ty+th-14, db, 0, sel?PAPER:INK_40, &F_LABEL_SM, middle_center);
    g_btns.push_back({x,ty,tw,th,[d,v]{ shotlog::pickGrind(d==0?NAN:v); closeGrind(); }});
  }
  const int hy=ty+th+16;
  tracked(W/2,hy,"FOR THE NEXT SHOT",2,INK_40,&F_LABEL_SM,middle_center);
  // arrows: there's more that way
  if (moreL) g_can.fillTriangle(12,hy,20,hy-6,20,hy+6,BRASS);
  if (moreR) g_can.fillTriangle(W-12,hy,W-20,hy-6,W-20,hy+6,BRASS);
  if (choice) keys({{ "COFFEE", toBags }, { "CLOSE", []{ closeGrind(); } }});
  else        keys({{ "CLOSE", []{ closeGrind(); } }});
}

// ── COFFEE — which open bag the next shots come from ─────────────────────────
static void renderBags(const lmcloud::State& s){
  g_can.fillScreen(BG()); vignette(); g_btns.clear();
  header(s);
  tracked(W/2,32,"COFFEE",4,FG(),&F_LABEL,top_center);
  auto bags = shotlog::bags();
  uint32_t cur = shotlog::currentBag();
  const int rh=30, gap=4, x=14, w=W-28;
  int y=54;
  for (auto& b:bags){
    bool sel = b.key==cur;
    g_can.fillSmoothRoundRect(x,y,w,rh,6,sel?LM_RED:FACE());
    if (!sel) g_can.drawRoundRect(x,y,w,rh,6,BRASS);
    tracked(x+12,y+rh/2,b.name,1,sel?PAPER:FG(),&F_LABEL,middle_left);
    if (b.grind>0){
      char g[12]; snprintf(g,sizeof g,"G %.1f",b.grind);
      tracked(x+w-12,y+rh/2,g,0,sel?PAPER:INK_40,&F_LABEL_SM,middle_right);
    }
    uint32_t key=b.key;
    g_btns.push_back({x,y,w,rh+gap,[key]{
      shotlog::pickBag(key);
      if (shotlog::grindBase()>0) openGrind();       // on to that coffee's grind
      else closeGrind();
    }});
    y+=rh+gap;
  }
  keys({{ shotlog::grindBase()>0?"BACK":"CLOSE", []{
    if (shotlog::grindBase()>0){ g_bagsOpen=false; g_dirty=true; } else closeGrind();
  }}});
}

// ── BREWING — the chronograph ────────────────────────────────────────────────
static void renderBrewing(const lmcloud::State& s){
  g_can.fillScreen(NIGHT); g_btns.clear();
  header(s,true);

  float sec = (g_dbgBrewSec>=0) ? g_dbgBrewSec
            : s.brewingStartMs ? (epochMs()-s.brewingStartMs)/1000.0f : g_shotHold;
  if (sec<0) sec=0;

  // haptic + tone cue at 25s and 30s — buzz once per threshold per shot.
  // With a target yield and the scale on, the yield alert replaces them.
  float target = shotlog::target();
  bool  byYield = target>0 && settings.yieldAlert && scale::live();
  static int s_buzzedAt = -1;
  int isec = (int)sec;
  if (isec < s_buzzedAt) s_buzzedAt = -1;             // new shot started
  if (!byYield && (isec==25 || isec==30) && isec!=s_buzzedAt){
    s_buzzedAt = isec;
    M5.Power.setVibration(128); g_vibOffAt = millis()+40;
    M5.Speaker.tone(1800,60);
  }

  const int cx=W/2, cy=132, r=96;
  // bezel — brass ring (3px) on dark
  ring(cx,cy,r+3,r-1,BRASS,NIGHT);
  smoothArc(cx,cy,r+3,0.5f,0,360,BRASS_HI);
  // 60 ticks, majors at 5s
  ticks(cx,cy,r, 60,5, -90,360, 0x39C7,LUME);
  // rim numerals — drawn last so the hand never covers them
  auto rimNums=[&]{
    g_can.setFont(&F_LABEL_SM); g_can.setTextColor(INK_40);
    g_can.setTextDatum(middle_center);
    for(int v=10;v<60;v+=10){
      float a=(-90+v*6)*DEG_TO_RAD;
      g_can.drawNumber(v, cx+(int)(cosf(a)*(r-22)), cy+(int)(sinf(a)*(r-22)));
    }
  };
  // trail arc + hand — kept to the outer ring so the centre stays clear
  float deg=fmodf(sec,60.f)*6.f;
  if (deg>0.5f) smoothArc(cx,cy,r-5,3.0f, -90, -90+deg, LM_RED);
  hand(cx,cy,r-10,-90+deg,LM_RED);
  // clear a disc for the readout so the hand never crosses it
  g_can.fillSmoothCircle(cx,cy,58,NIGHT);
  rimNums();    // numerals on top of arc/hand, outside the cleared disc
  // big numerals
  char tbuf[8]; snprintf(tbuf,sizeof tbuf,"%d",(int)sec);
  g_can.setFont(&F_NUM_LG); g_can.setTextColor(LUME);
  g_can.setTextDatum(middle_center);
  int tw=g_can.textWidth(tbuf);
  g_can.drawString(tbuf,cx,cy-4);
  g_can.setFont(&F_NUM_MD); g_can.setTextColor(BRASS_HI);
  g_can.setTextDatum(bottom_left);
  char frac[4]; snprintf(frac,sizeof frac,".%d",(int)(sec*10)%10);
  g_can.drawString(frac, cx+tw/2+2, cy+16);

  // Scale connected: weight in the cup (against the target, when one is set)
  // and the scale's own flow rate, instead of the "SECONDS" caption.
  if (scale::live() && scale::weightAgeMs() < 1500){
    float y = shotlog::yieldNow();
    if (isnan(y)) y = scale::weight();
    char wb[24];
    if (target>0) snprintf(wb,sizeof wb,"%.1f / %s G",y,grams(target).c_str());
    else          snprintf(wb,sizeof wb,"%.1f G",y);
    tracked(cx,cy+34,wb,2,BRASS_HI,&F_LABEL,middle_center);
    float f = shotlog::flowNow();
    if (!isnan(f)){
      char fb[16]; snprintf(fb,sizeof fb,"%.1f G/S",f);
      tracked(cx,cy+50,fb,2,INK_40,&F_LABEL_SM,middle_center);
    }
    // progress toward the target, just outside the readout; brass turns to
    // lume once it's time to lower the paddle
    if (target>0 && y>0){
      float frac = constrain(y/target,0.f,1.f);
      bool  go   = shotlog::alerted() || y >= target - shotlog::drip();
      if (frac>0.005f) smoothArc(cx,cy,63,1.5f,-90,-90+360*frac, go?LUME:BRASS);
    }
  } else {
    tracked(cx,cy+40,"SECONDS",4,INK_40,&F_LABEL_SM,middle_center);
  }
}

// ── CONTROLS ─────────────────────────────────────────────────────────────────
static void toggleRow(int y,const char* label,bool on,std::function<void()> tap){
  tracked(18,y+18,label,2,FG(),&F_LABEL,middle_left);
  // physical-style toggle — nested smooth round-rects for a clean AA ring
  int tx=W-18-54, ty=y+18;
  g_can.fillSmoothRoundRect(tx-1,ty-11,56,22,11, BRASS);
  g_can.fillSmoothRoundRect(tx+1,ty-9, 52,18, 9, on?LM_RED:BG_LO());
  g_can.fillSmoothCircle   (tx+(on?44:10), ty, 7, g_dark?LUME:PAPER);
  g_can.drawFastHLine(12,y+36,W-24,BG_LO());
  g_btns.push_back({0,y,W,36,std::move(tap)});
}

// stepper row:  label · [-] value [+]
static void stepRow(int y,const char* label,float v,float step,
                    std::function<void(float)> set,const char* fmt="%.1f"){
  tracked(18,y+18,label,2,FG(),&F_LABEL,middle_left);
  char tv[10]; snprintf(tv,sizeof tv,fmt,v);
  int vcx=W-86;
  g_can.setFont(&F_NUM_MD); g_can.setTextColor(FG());
  g_can.setTextDatum(middle_center); g_can.drawString(tv,vcx,y+18);
  int bx0=vcx-50, bx1=vcx+50;
  for(int bx:{bx0,bx1}){
    ring(bx,y+18,14,12,BRASS,BG());
    g_can.drawWideLine(bx-5,y+18,bx+5,y+18,1.0f,FG());
    if(bx==bx1) g_can.drawWideLine(bx,y+13,bx,y+23,1.0f,FG());
  }
  // generous hit-rects: split the right half of the row at the value centre,
  // and let "+" extend to the screen edge.
  g_btns.push_back({bx0-22,y,vcx-(bx0-22),36,[=]{ set(v-step); }});
  g_btns.push_back({vcx,   y,W-vcx,        36,[=]{ set(v+step); }});
  g_can.drawFastHLine(12,y+36,W-24,BG_LO());
}

// cycler row: tap value to advance through options
static void cycleRow(int y,const char* label,const char* val,std::function<void()> tap){
  tracked(18,y+18,label,2,FG(),&F_LABEL,middle_left);
  int vw = tracked(W-18,y+18,val,2,FG(),&F_LABEL,middle_right);
  g_can.drawFastHLine(W-18-vw,y+28,vw,BRASS);          // underline = tappable
  g_can.drawFastHLine(12,y+36,W-24,BG_LO());
  g_btns.push_back({0,y,W,36,std::move(tap)});
}

static void renderControls(const lmcloud::State& s){
  g_can.fillScreen(BG()); vignette(); g_btns.clear();

  bool steamOn=s.steamEnabled;
  bool sbEn=s.sbEnabled, sbAfter=s.sbAfterBrew; int sbMin=s.sbMinutes;
  float t=s.coffeeTarget, pin=s.preBrewIn, pout=s.preBrewOut;
  auto  pm=s.preMode; uint8_t pmAvail=s.preModesAvail;
  const int top=54, viewH=KEY_Y-top;
  int y = top - g_ctrlScroll;

  g_can.setClipRect(0,top,W,viewH);
  toggleRow(y,"STEAM BOILER",steamOn,[steamOn]{ lmcloud::setSteam(!steamOn);}); y+=40;
  if (s.steamLevelSupported){
    stepRow(y,"STEAM LEVEL",(float)s.steamLevel,1,
            [](float v){ lmcloud::setSteamLevel((uint8_t)constrain(v,1.f,3.f)); },"%.0f"); y+=40;
  }
  stepRow  (y,"BREW TEMP", c2disp(t), tempStep(),
            [](float v){lmcloud::setCoffeeTemp(disp2c(v));},
            settings.fahrenheit?"%.0f":"%.1f");                                 y+=40;
  if (pmAvail){
    const char* pmLabel = pm==lmcloud::PreMode::PreBrewing  ? "PREBREW"
                        : pm==lmcloud::PreMode::PreInfusion ? "PREINFUSE" : "DISABLED";
    cycleRow(y,"PRE-EXTRACTION",pmLabel,[pm,pmAvail]{
      lmcloud::PreMode m=pm;
      for(int k=0;k<3;++k){
        m=(lmcloud::PreMode)(((uint8_t)m+1)%3);
        if(m==lmcloud::PreMode::Disabled) break;
        if(m==lmcloud::PreMode::PreBrewing  && (pmAvail&1)) break;
        if(m==lmcloud::PreMode::PreInfusion && (pmAvail&2)) break;
      }
      lmcloud::setPreMode(m);
    }); y+=40;
    if (pm!=lmcloud::PreMode::Disabled){
      stepRow(y,"  PRE  IN  s",pin, 0.5f,[pout](float v){lmcloud::setPreBrewTimes(v,pout);}); y+=40;
      stepRow(y,"  PRE OUT s", pout,0.5f,[pin](float v){lmcloud::setPreBrewTimes(pin,v);});  y+=40;
    }
  }
  // backflush — the cloud only *arms* cleaning; the machine then waits ~15s for
  // the user to move the brew paddle (else it aborts), then pulses water in
  // go/pause cycles. Reflect that state machine so a tap isn't a silent no-op:
  // START → ARMING (waiting on machine) → MOVE PADDLE + countdown (armed)
  // → FLUSHING/CLEANING (pulses) → START. Never say MOVE PADDLE before the
  // machine confirms, or a paddle lift just pulls a normal shot.
  tracked(18,y+18,"BACKFLUSH",2,LM_RED,&F_LABEL,middle_left);
  if (s.backflush==lmcloud::BackflushStatus::Arming){
    tracked(W-18,y+18,"ARMING - WAIT",1,LM_RED,&F_LABEL_SM,middle_right);
  } else if (s.backflush==lmcloud::BackflushStatus::Requested){
    uint32_t el = millis()-s.bfPhaseAtMs;
    int left = (s.bfPhaseAtMs && el<cfg::BACKFLUSH_ARM_MS)
               ? (int)((cfg::BACKFLUSH_ARM_MS-el+999)/1000) : 0;
    char b[32];
    if (left) snprintf(b,sizeof b,"MOVE PADDLE  %d",left);
    else      snprintf(b,sizeof b,"MOVE PADDLE");     // grace: window lapsed,
                                                      // waiting on the cloud
    tracked(W-18,y+18,b,1,LM_RED,&F_LABEL_SM,middle_right);
  } else if (s.backflush==lmcloud::BackflushStatus::Cleaning){
    // during the cycle the machine pulses the pump; Brewing = water running
    tracked(W-18,y+18,
            s.machine==lmcloud::MachineStatus::Brewing?"FLUSHING":"CLEANING",
            2,LM_RED,&F_LABEL,middle_right);
  } else {
    g_can.fillSmoothRoundRect(W-18-90,y+6,90,24,12,LM_RED);
    g_can.fillSmoothRoundRect(W-18-89,y+7,88,22,11,BG());
    tracked(W-18-45,y+18,"START",2,LM_RED,&F_LABEL,middle_center);
    g_btns.push_back({W-18-100,y+2,118,32,[]{ lmcloud::startBackflush(); }});
  }
  y+=40;
  // smart standby
  toggleRow(y,"SMART STANDBY",sbEn,[=]{ lmcloud::setSmartStandby(!sbEn,sbMin,sbAfter);}); y+=40;
  stepRow  (y,"  STANDBY MIN",(float)sbMin,5,
            [=](float v){ lmcloud::setSmartStandby(sbEn,(int)v,sbAfter); },"%.0f");       y+=40;
  cycleRow (y,"  STANDBY AFTER", sbAfter?"LAST BREW":"POWER ON",
            [=]{ lmcloud::setSmartStandby(sbEn,sbMin,!sbAfter); });                       y+=40;

  g_can.clearClipRect();
  int contentH = y - (top - g_ctrlScroll);
  g_ctrlMax = max(0, contentH - viewH);
  // clamp content hit-rects to the viewport so nothing is tappable under chrome
  for(auto& b:g_btns){
    int y0=max(b.y,top), y1=min(b.y+b.h,KEY_Y);
    b.y=y0; b.h=y1-y0;
  }
  g_btns.erase(std::remove_if(g_btns.begin(),g_btns.end(),
    [](const Btn&b){ return b.h<=0; }), g_btns.end());
  // chrome on top of scrolled content
  g_can.fillRect(0,0,W,top,BG()); g_can.fillRect(0,KEY_Y,W,KEY_H,BG());
  header(s);
  tracked(W/2,36,"MACHINE",4,FG(),&F_LABEL,top_center);
  if (g_ctrlMax>0){
    int thH = max(12, viewH*viewH/contentH);
    int thY = top + (viewH-thH) * g_ctrlScroll / g_ctrlMax;
    g_can.fillSmoothRoundRect(W-6,thY,3,thH,1,BRASS);
  }
  keys({{ "BACK", []{ g_scr=Screen::Home; g_ctrlScroll=0; g_dirty=true; } }});
}

// ── STATS — read-only scrollable list ────────────────────────────────────────
static void statRow(int y,const char* k,const String& v,uint16_t vc=0){
  if(!vc) vc=FG();
  g_can.setFont(&F_SERIF_SM); g_can.setTextColor(INK_40);
  g_can.setTextDatum(middle_left); g_can.drawString(k,18,y+16);
  tracked(W-18,y+16,v.c_str(),1,vc,&F_LABEL_SM,middle_right);
  g_can.drawFastHLine(12,y+32,W-24,BG_LO());
}
static String dayStr(uint8_t m){
  static const char* D[]={"Mo","Tu","We","Th","Fr","Sa","Su"};
  String s; for(int i=0;i<7;++i) if(m&(1<<i)) s+=D[i];
  return s.isEmpty()?String("—"):s;
}

static void renderStats(const lmcloud::State& s){
  g_can.fillScreen(BG()); vignette(); g_btns.clear();

  const int top=54, viewH=KEY_Y-top;
  int y = top - g_ctrlScroll;
  g_can.setClipRect(0,top,W,viewH);

  statRow(y,"strumento",     STRUMENTO_VERSION, INK_40);                      y+=36;
  statRow(y,"total coffees", String(s.totalCoffee));                          y+=36;
  statRow(y,"total flushes", String(s.totalFlush));                           y+=36;
  statRow(y,"last clean",    s.lastCleanMs?ago(s.lastCleanMs)+" AGO":"—",
          (s.lastCleanMs && (epochMs()-s.lastCleanMs)>7LL*86400000)?LM_RED:0);   y+=36;
  statRow(y,"water",         s.plumbedIn?"PLUMBED":"TANK");                   y+=36;
  statRow(y,"wifi",          String(s.wifiRssi)+" dBm");                      y+=36;
  { String bt = lmble::status(); bt.toUpperCase();
    statRow(y,"bluetooth",   bt, lmble::live()?0:INK_40); }                   y+=36;
  { String sc = scale::live() ? String(scale::weight(),1)+" G" : String("NOT FOUND");
    if (scale::live() && scale::battery()>=0) sc += "  "+String(scale::battery())+"%";
    statRow(y,"scale",       sc, scale::live()?0:INK_40); }                   y+=36;
  { size_t n = shotlog::pendingCount();
    String v = n ? String(n)+" WAITING" : String("UP TO DATE");
    if (phonesync::connected()) v += "  PHONE";
    statRow(y,"dial-in sync",v, n?LM_RED:0); }                                y+=36;
  statRow(y,"dose",          dose::pending() ? String(dose::value(),1)+" G" : String("-"),
          dose::pending()?0:INK_40);                                            y+=36;
  statRow(y,"target yield",  shotlog::target()>0 ? grams(shotlog::target())+" G" : String("NOT SET"),
          shotlog::target()>0?0:INK_40);                                        y+=36;
  statRow(y,"after-drip",    String(shotlog::drip(),1)+" G");                   y+=36;
  statRow(y,"reaction",      String(shotlog::reaction(),1)+" S");               y+=36;
  { uint16_t n = shotlog::shotsSinceBackflush();
    statRow(y,"since backflush", String(n)+" SHOTS",
            settings.bfEvery && n>=settings.bfEvery ? LM_RED : 0); }            y+=36;
  for (auto& f : s.firmwares){
    String k = f.type; k.toLowerCase(); k += " fw";
    String v = f.version; if(f.status.length()) v += "  "+f.status;
    statRow(y, k.c_str(), v);                                                 y+=36;
  }
  for (auto& w : s.schedules){
    String k = "wake  "+dayStr(w.dayMask);
    String v = hhmm(w.onMin)+"-"+hhmm(w.offMin);
    statRow(y, k.c_str(), v, w.enabled?0:INK_40);                             y+=36;
  }

  g_can.clearClipRect();
  int contentH = y - (top - g_ctrlScroll);
  g_ctrlMax = max(0, contentH - viewH);
  // chrome
  g_can.fillRect(0,0,W,top,BG()); g_can.fillRect(0,KEY_Y,W,KEY_H,BG());
  header(s);
  tracked(W/2,36,"STATS",4,FG(),&F_LABEL,top_center);
  if (g_ctrlMax>0){
    int thH = max(12, viewH*viewH/contentH);
    int thY = top + (viewH-thH) * g_ctrlScroll / g_ctrlMax;
    g_can.fillSmoothRoundRect(W-6,thY,3,thH,1,BRASS);
  }
  keys({
    { "BACK",  []{ g_scr=Screen::Home;     g_ctrlScroll=0; g_dirty=true; } },
    { "SETUP", []{ g_scr=Screen::Settings; g_ctrlScroll=0; g_dirty=true; } },
  });
}

// ── POLICY — confirm accepting La Marzocco's required privacy policy ─────────
static void renderPolicy(const lmcloud::State& s){
  g_can.fillScreen(BG()); vignette(); g_btns.clear();
  header(s);
  tracked(W/2,36,"PRIVACY POLICY",4,FG(),&F_LABEL,top_center);
  static const char* L[] = {
    "LA MARZOCCO HOLDS BACK DATA",
    "UNTIL YOUR ACCOUNT ACCEPTS",
    "ITS LATEST PRIVACY POLICY.",
    "",
    "ACCEPT SENDS THAT FOR YOUR",
    "ACCOUNT. OPTIONAL MARKETING",
    "AND PROFILING STAY OFF.",
  };
  int y=70;
  for (const char* l : L){
    if (*l) tracked(W/2,y,l,1,INK_40,&F_LABEL_SM,top_center);
    y+=17;
  }
  keys({
    { "CANCEL", []{ g_scr=Screen::Home; g_dirty=true; } },
    { "ACCEPT", []{ lmcloud::acceptPolicy(); g_scr=Screen::Home; g_homePage=0; g_dirty=true; } },
  });
}

// ── SETTINGS ─────────────────────────────────────────────────────────────────
static void settingRow(int y,const char* k,const String& v,bool mask,std::function<void()> tap){
  g_can.setFont(&F_SERIF_SM); g_can.setTextColor(INK_40);
  g_can.setTextDatum(middle_left); g_can.drawString(k,18,y+16);
  String s; if(mask) for(int i=0;i<8;++i) s+='*'; else s=v;
  if(s.length()>24) s=s.substring(0,23)+"..";
  g_can.setFont(&F_LABEL_SM); g_can.setTextColor(FG());
  g_can.setTextDatum(middle_left); g_can.drawString(s,100,y+16);
  g_can.drawFastHLine(12,y+32,W-24,BG_LO());
  g_btns.push_back({0,y,W,32,std::move(tap)});
}

static void renderSettings(){
  auto& s=lmcloud::state();
  g_can.fillScreen(BG()); vignette(); g_btns.clear();

  const int top=54, viewH=KEY_Y-top;
  int y = top - g_ctrlScroll;
  g_can.setClipRect(0,top,W,viewH);

  settingRow(y,"network", settings.wifiSsid,false,[]{ if(keyboardPrompt(M5.Display,"WiFi SSID",settings.wifiSsid)) settings.save(); g_dirty=true; }); y+=36;
  settingRow(y,"wifi key",settings.wifiPass,true, []{ if(keyboardPrompt(M5.Display,"WiFi password",settings.wifiPass,true)) settings.save(); g_dirty=true; }); y+=36;
  settingRow(y,"account", settings.lmUser,  false,[]{ if(keyboardPrompt(M5.Display,"La Marzocco e-mail",settings.lmUser)) settings.save(); g_dirty=true; }); y+=36;
  settingRow(y,"password",settings.lmPass,  true, []{ if(keyboardPrompt(M5.Display,"La Marzocco password",settings.lmPass,true)) settings.save(); g_dirty=true; }); y+=36;
  toggleRow(y,"DARK MODE",settings.darkMode,[]{
    settings.darkMode=!settings.darkMode; settings.save();
    g_dark=settings.darkMode; g_dirty=true;
  }); y+=40;
  toggleRow(y,"FAHRENHEIT",settings.fahrenheit,[]{
    settings.fahrenheit=!settings.fahrenheit; settings.save(); g_dirty=true;
  }); y+=40;
  // Upside down, for mounting the Core2 the other way round.
  toggleRow(y,"FLIP SCREEN",settings.flipScreen,[]{
    settings.flipScreen=!settings.flipScreen; settings.save();
    applyFlip(); g_dirty=true;
  }); y+=40;
  settingRow(y,"timezone", cfg::timeZoneChoice(settings.timeZoneIndex).label, false, []{
    settings.timeZoneIndex = (settings.timeZoneIndex + 1) % cfg::TIME_ZONE_COUNT;
    settings.save();
    applyTimeZone();
    g_dirty=true;
  }); y+=36;
  settingRow(y,"shot hold", cfg::shotHoldChoice(settings.shotHoldIndex).label, false, []{
    settings.shotHoldIndex = (settings.shotHoldIndex + 1) % cfg::SHOT_HOLD_COUNT;
    settings.save();
    g_dirty=true;
  }); y+=36;
  // Direct Bluetooth link for an instant shot timer. Off frees the machine's
  // Bluetooth for the phone app; the cloud timer then takes over.
  toggleRow(y,"BT SHOT TIMER",settings.bleTimer,[]{
    settings.bleTimer=!settings.bleTimer; settings.save();
    lmble::setEnabled(settings.bleTimer); g_dirty=true;
  }); y+=40;
  // Buzz when the cup is about to reach the target yield set in Dial-In.
  toggleRow(y,"YIELD ALERT",settings.yieldAlert,[]{
    settings.yieldAlert=!settings.yieldAlert; settings.save(); g_dirty=true;
  }); y+=40;
  { String v = settings.bfEvery ? String(settings.bfEvery)+" SHOTS" : String("OFF");
    cycleRow(y,"BACKFLUSH AFTER",v.c_str(),[]{
      settings.bfEvery=nextOpt(BF_OPTS,settings.bfEvery); settings.save(); g_dirty=true;
    }); } y+=40;
  { using OS = ota::Status;
    OS st = ota::status();
    String v = st==OS::Checking   ? String("CHECKING")
             : st==OS::UpToDate   ? String("UP TO DATE")
             : st==OS::Available  ? String("INSTALL ")+ota::available().substring(0,6)
             : st==OS::Installing ? String("UPDATING ")+ota::progress()+"%"
             : st==OS::Failed     ? String("FAILED - RETRY")
             :                      String("CHECK");
    cycleRow(y,"UPDATE",v.c_str(),[]{ ota::request(); g_dirty=true; }); } y+=40;
  auto secLbl=[](uint8_t s)->String{ return s==0?"OFF":s<60?String(s)+"s":String(s/60)+"m"; };
  auto minLbl=[](uint8_t m)->String{ return m==0?"OFF":String(m)+"m"; };
  cycleRow(y,"DIM AFTER", secLbl(settings.dimSec).c_str(), []{
    settings.dimSec=nextOpt(DIM_OPTS,settings.dimSec); settings.save(); g_dirty=true;
  }); y+=40;
  cycleRow(y,"AUTO SLEEP", minLbl(settings.sleepMin).c_str(), []{
    settings.sleepMin=nextOpt(SLEEP_OPTS,settings.sleepMin); settings.save(); g_dirty=true;
  }); y+=40;

  g_can.clearClipRect();
  int contentH = y - (top - g_ctrlScroll);
  g_ctrlMax = max(0, contentH - viewH);
  for(auto& b:g_btns){ int y0=max(b.y,top),y1=min(b.y+b.h,KEY_Y); b.y=y0; b.h=y1-y0; }
  g_btns.erase(std::remove_if(g_btns.begin(),g_btns.end(),
    [](const Btn&b){return b.h<=0;}),g_btns.end());
  g_can.fillRect(0,0,W,top,BG()); g_can.fillRect(0,KEY_Y,W,KEY_H,BG());
  header(s);
  tracked(W/2,36,"SETUP",4,FG(),&F_LABEL,top_center);
  if (g_ctrlMax>0){
    int thH=max(12,viewH*viewH/contentH);
    int thY=top+(viewH-thH)*g_ctrlScroll/g_ctrlMax;
    g_can.fillSmoothRoundRect(W-6,thY,3,thH,1,BRASS);
  }
  keys({
    { "BACK",    []{ g_scr=Screen::Home; g_ctrlScroll=0; g_dirty=true; } },
    { "RECONNECT",[]{ lmcloud::reconnect(); g_scr=Screen::Home; g_dirty=true; } },
  });
}

// ── frame ────────────────────────────────────────────────────────────────────
static void render(){
  lmcloud::lockState();
  auto& s=lmcloud::state();
  if (g_dbgBrewSec>=0){ /* debug: honour g_scr as set */ }
  else if (s.machine==lmcloud::MachineStatus::Brewing &&
           s.backflush==lmcloud::BackflushStatus::Off && g_scr!=Screen::Settings){
    // backflush cycles pulse the pump and report Brewing — that's cleaning,
    // not a shot, so don't hijack the chronograph for it
    if (g_scr!=Screen::Brewing) noteActivity();      // wake a dimmed screen for the shot
    g_scr=Screen::Brewing; g_shotHoldUntil=0;        // live brew — cancel any freeze
  }
  else if (g_scr==Screen::Brewing &&
           s.backflush!=lmcloud::BackflushStatus::Off){
    // a cleaning pulse leaked us onto the chronograph (backflush status landed
    // a frame late) — bail without faking a "shot ended" freeze
    g_shotHoldUntil=0; g_scr=Screen::Home;
  }
  else if (g_scr==Screen::Brewing){
    // Brew ended. The cloud reports the stop a beat after the paddle drops, so
    // the live count (device clock − server brew-start) has already overshot the
    // real pour. Snap the dial to LM's authoritative extractionSeconds and hold
    // it on screen briefly, so the last number shown is the machine's own
    // measurement — not the latency-inflated live value.
    // lastBrewSec: the shot, or a flush — whatever the pump just ran for.
    if (g_shotHoldUntil==0 && s.lastBrewSec>0){
      const auto& hold = cfg::shotHoldChoice(settings.shotHoldIndex);
      g_shotHold=s.lastBrewSec;
      g_shotHoldUntil = hold.seconds ? millis() + hold.seconds * 1000UL : SHOT_HOLD_UNTIL_TAP;
    }
    if (g_shotHoldUntil==0 ||
        (g_shotHoldUntil!=SHOT_HOLD_UNTIL_TAP && millis()>=g_shotHoldUntil)){
      g_shotHoldUntil=0; g_scr=Screen::Home;
    }
  }
  if (g_scr!=Screen::Home) g_grindOpen=false;      // e.g. the shot started
  switch(g_scr){
    case Screen::Home:     if (!g_grindOpen) renderHome(s);
                           else if (g_bagsOpen) renderBags(s); else renderGrind(s);
                           break;
    case Screen::Brewing:  renderBrewing(s);  break;
    case Screen::Controls: renderControls(s); break;
    case Screen::Settings: renderSettings();  break;
    case Screen::Stats:    renderStats(s);    break;
    case Screen::Policy:   renderPolicy(s);   break;
  }
  lmcloud::unlockState();
  g_can.pushSprite(0,0);
}

// ── public ───────────────────────────────────────────────────────────────────
void begin(){
  g_can.setPsram(true);
  g_can.setColorDepth(16);
  g_can.createSprite(W,H);
  g_baseRot = M5.Display.getRotation();
  applyFlip();
  M5.Display.setBrightness(BRIGHT_FULL);
  g_lastActivity = millis();
  // Parse VLW headers once; setFont(&F_*) is then a pointer swap.
  AA_WORDMARK.load(vlw_wordmark, sizeof vlw_wordmark);
  AA_SERIF_SM.load(vlw_serif_sm, sizeof vlw_serif_sm);
  AA_LABEL   .load(vlw_label,    sizeof vlw_label);
  AA_LABEL_SM.load(vlw_label_sm, sizeof vlw_label_sm);
  AA_NUM_LG  .load(vlw_num_lg,   sizeof vlw_num_lg);
  AA_NUM_MD  .load(vlw_num_md,   sizeof vlw_num_md);
  g_dark = settings.darkMode;
  lmcloud::onChange([]{ g_dirty=true; });
  onUsbPower();                              // log what the PMIC reports at boot
}

void forceSetup(){ g_scr=Screen::Settings; g_dirty=true; }

void splash(const char* line){
  g_can.fillScreen(BG());
  g_can.setTextDatum(middle_center);
  g_can.setFont(&F_WORDMARK); g_can.setTextColor(FG());
  g_can.drawString("strumento", W/2, H/2-18);
  g_can.drawFastHLine(W/2-56,H/2+6,112,BRASS);
  tracked(W/2,H/2+22,STRUMENTO_VERSION,3,INK_40,&F_LABEL_SM,middle_center);
  g_can.setFont(&F_LABEL_SM); g_can.setTextColor(INK_40);
  g_can.setTextDatum(middle_center);
  g_can.drawString(line, W/2, H-22);
  g_can.pushSprite(0,0);
}

void screenshot(){
  noteActivity();
  const uint8_t* buf=(const uint8_t*)g_can.getBuffer();
  static const char* T="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  Serial.flush(); delay(10);
  Serial.println("###SHOT_BEGIN###");
  char line[16+ (W*2+2)/3*4 +2];
  for(int y=0;y<H;++y){
    const uint8_t* row=buf+(size_t)y*W*2;
    int li=snprintf(line,sizeof line,"#R%03d:",y);
    for(int i=0;i<W*2;i+=3){
      uint32_t v=row[i]<<16 | (i+1<W*2?row[i+1]:0)<<8 | (i+2<W*2?row[i+2]:0);
      line[li++]=T[(v>>18)&63]; line[li++]=T[(v>>12)&63];
      line[li++]=(i+1<W*2)?T[(v>>6)&63]:'='; line[li++]=(i+2<W*2)?T[v&63]:'=';
    }
    line[li]=0; Serial.println(line);
  }
  Serial.println("###SHOT_END###");
}

void debugScreen(int n,float arg){
  noteActivity();
  g_dbgBrewSec = (n==1)?arg:-1;
  g_dbgOn      = (n==4||n==6||n==7);
  g_homePage   = (n==6)?1:(n==7)?2:0;
  g_ctrlScroll = 0;
  g_grindOpen = (n==9||n==10); g_bagsOpen = (n==10);
  if (g_grindOpen){ g_grindCloseAt = millis()+GRIND_OPEN_MS; g_grindX=(int)arg*GRIND_PITCH; clampGrind(); }
  g_scr = (n==4||n==6||n==7||n==9||n==10)?Screen::Home
        : (n==5)?Screen::Stats
        : (n==8)?Screen::Settings : (Screen)n;
  render();
  if (n==8){ g_ctrlScroll=g_ctrlMax; render(); }   // second pass: scrolled to bottom
}

void tick(){
  M5.update();
  uint32_t now=millis();
  if (g_vibOffAt && now>=g_vibOffAt){ M5.Power.setVibration(0); g_vibOffAt=0; }

  // ── power button: short-press = AXP power-off ──
  // (skip first ~1.5 s so the wake-up press itself can't read back as a click)
  if (M5.BtnPWR.wasClicked() && now>1500) goToSleep();

  auto t=M5.Touch.getDetail();
  bool scrollable = (g_scr==Screen::Controls || g_scr==Screen::Stats ||
                     g_scr==Screen::Settings);
  bool swipeable  = (g_scr==Screen::Home && !g_grindOpen);
  bool touched    = t.wasPressed() || t.isPressed() || t.wasReleased();

  // ── target yield reached (minus after-drip): time to lower the paddle ──
  static uint32_t s_alertSeq = shotlog::alertSeq();
  uint32_t as = shotlog::alertSeq();
  if (as != s_alertSeq){
    s_alertSeq = as;
    M5.Power.setVibration(200); g_vibOffAt = now+400;
    M5.Speaker.tone(2400,220);
    g_dirty=true;
  }
  // ── beans just weighed: wake the screen to show the dose ──
  static bool s_dose=false;
  bool dp = dose::pending();
  if (dp && !s_dose){ noteActivity(); M5.Speaker.tone(1800,30); openGrind(); g_dirty=true; }
  s_dose = dp;
  if (g_grindOpen && (int32_t)(now-g_grindCloseAt)>=0) closeGrind();

  // ── activity / dim / auto-sleep ──
  static bool s_swallow=false;              // eat the touch that woke a dim screen
  bool brewing = (g_scr==Screen::Brewing);
  if (touched || brewing) g_lastActivity = now;
  if (g_dimmed && (touched || brewing)){    // shot start also snaps back to full
    g_dimmed=false; M5.Display.setBrightness(BRIGHT_FULL);
    if (touched) s_swallow=true;
  }
  // Screen-off standby: the pump starting (shot or flush — the machine reports
  // both as Brewing the moment the paddle moves) or a touch wakes it.
  if (g_screenOff){
    bool pump = lmcloud::state().machine==lmcloud::MachineStatus::Brewing;
    if (touched || pump){
      screenOn(); g_lastActivity=now; g_dirty=true;
      if (touched) s_swallow=true;
    }
  }
  uint32_t idle = now - g_lastActivity;
  if (!g_screenOff && !g_dimmed && settings.dimSec && idle > (uint32_t)settings.dimSec*1000){
    g_dimmed=true; M5.Display.setBrightness(BRIGHT_DIM);
  }
  if (!g_screenOff && settings.sleepMin && idle > (uint32_t)settings.sleepMin*60000) autoSleep();

  if (t.wasPressed()){
    g_dragging=false; g_dragStartX=t.x; g_dragStartY=t.y;
    g_dragStartScroll=g_ctrlScroll; g_dragStartGrind=g_grindX;
  }
  if (g_grindOpen && !s_swallow){
    if (touched) g_grindCloseAt=now+GRIND_OPEN_MS;  // still being used
    int dx=t.x-g_dragStartX;
    if (!g_bagsOpen && t.isPressed() && (g_dragging || abs(dx)>8)){
      g_dragging=true;                              // suppress tap
      g_grindX=g_dragStartGrind-dx; clampGrind(); g_dirty=true;
    }
    if (t.wasReleased() && g_dragging){             // settle on a whole tile
      g_grindX=(int)lroundf((float)g_grindX/GRIND_PITCH)*GRIND_PITCH;
      clampGrind(); g_dirty=true;
    }
  }
  if (t.isPressed() && scrollable && !s_swallow){
    int dy=t.y-g_dragStartY;
    if (g_dragging || abs(dy)>8){
      g_dragging=true;
      g_ctrlScroll=constrain(g_dragStartScroll-dy,0,g_ctrlMax);
      g_dirty=true;
    }
  }
  if (t.wasReleased() && swipeable && !s_swallow){
    int dx=t.x-g_dragStartX, dy=t.y-g_dragStartY;
    if (abs(dx)>50 && abs(dx)>2*abs(dy)){
      g_homePage = (g_homePage + (dx<0?1:HOME_PAGES-1)) % HOME_PAGES;
      M5.Speaker.tone(2000,14);
      g_dragging=true; g_dirty=true;      // suppress tap
    }
  }
  if (t.wasReleased() && !g_dragging && !s_swallow){
    if (g_scr==Screen::Brewing && g_shotHoldUntil==SHOT_HOLD_UNTIL_TAP) {
      g_shotHoldUntil=0; g_scr=Screen::Home; g_dirty=true;
    }
    for(auto& b:g_btns) if(t.x>=b.x&&t.x<b.x+b.w&&t.y>=b.y&&t.y<b.y+b.h){
      M5.Speaker.tone(2200,18);
      if(b.tap) b.tap();
      g_lastActivity=millis();   // tap handlers may block (keyboard modal)
      g_dirty=true; break;
    }
  }
  if (t.wasReleased()) s_swallow=false;

  // ── battery poll (AXP I2C) — 5 s cadence, redraw only on change ──
  static uint32_t s_batAt=0;
  if (now>=s_batAt){
    s_batAt = now+5000;
    int32_t raw=M5.Power.getBatteryLevel();
    int8_t  p = (raw<0||raw>100) ? -1 : (int8_t)raw;   // -1 = hide (no gauge)
    bool    c = M5.Power.isCharging()==m5::Power_Class::is_charging;
    if (p!=g_batPct || c!=g_batChg){ g_batPct=p; g_batChg=c; g_dirty=true; }
  }

  bool fast = (g_scr==Screen::Brewing) || (scrollable && t.isPressed());
  bool due  = fast ? (now-g_lastFrame>60) : (now-g_lastFrame>1000);
  if (g_dirty||due){ g_lastFrame=now; g_dirty=false; render(); }
}

}  // namespace ui
