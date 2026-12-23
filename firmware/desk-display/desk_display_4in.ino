/* ============================================================================
   BATTERY MONITORING SYSTEM  —  desk display  (single 4.0" board, CARD design)
   Superior Laundry Equipment / warehouse stackers

   Board : Hosyond / LCDWIKI E32R40T — ESP32-WROOM-32E + 4.0" ST7796S 480x320.
   Layout: a header row (title + clock) and three rounded cards, one per
           stacker: name / big SoC% (or charging time) / status badge /
           progress bar / voltage. Dark theme, pastel status colors.

   LIBRARY: TFT_eSPI (use the provided User_Setup.h) + ArduinoJson.
   First upload over USB; after that, OTA (no cable).
   ============================================================================ */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <freertos/FreeRTOS.h>   // dual-core: background network task
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <time.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <HTTPUpdate.h>
#include <Preferences.h>
#include <TFT_eSPI.h>
#include "fonts/Big50.h"    // big SoC number / charging time
#include "fonts/Num34.h"    // 3-digit fallback (100%, long hours)
#include "fonts/VoltC26.h"  // voltage number (condensed)
#include "fonts/NameC18.h"  // card name (short)
#include "fonts/NameC15.h"  // card name (medium)
#include "fonts/NameC13.h"  // card name (long, e.g. "Order Picker 3")
#include "fonts/UI16.h"     // title + units (%, min, V)
#include "fonts/UI11.h"     // clock + subtitle
#include "fonts/UI10.h"     // status badge labels + metric units
// batt_icon.h (the 🔋 emoji bitmap) is no longer used: its background was baked in
// for the old white header, so it cannot follow the light/dark theme. The header
// battery is drawn with primitives in drawBatteryGlyph() instead.

/* ------------------------------- CONFIG ------------------------------------ */
// Credentials are NOT stored here — they live in the ESP32's NVS (set once with
// the provision sketch), so this firmware carries no secrets and can be built
// publicly by CI. Loaded into these at boot:
String WIFI_SSID, WIFI_PASS, SB_URL, SB_KEY;
Preferences prefs;

#define OTA_HOSTNAME  "stacker-display"
#define POLL_MS   12000
#define TZ_INFO   "EST5EDT,M3.2.0,M11.1.0"
#define TFT_BL_PIN 27

// ---- auto pull-OTA (self-update from a public GitHub release) ----
#ifndef FW_VERSION
#define FW_VERSION 0                 // CI overrides this with the build number
#endif
#define FW_REPO     "nlatsabidze-hw/battery-monitoring-system-fw"  // PUBLIC repo: OTA .bin only
#define FW_CHECK_MS 60000UL          // check every 1 min now; raise to 3600000 (1h) later

// geometry (480x320 landscape)
#define SCRW 480
#define SCRH 320
#define M     10
#define GAPX   8
#define CW   148
#define CY    52
#define CH   256
#define PX    12
/* --------------------------------------------------------------------------- */

TFT_eSPI tft = TFT_eSPI();
const int CX[3] = { M, M+CW+GAPX, M+2*(CW+GAPX) };

struct Stacker { int id; const char* name; float nominal; const char* chem; };
Stacker STK[3] = {
  {1, "Stacker 1",      36, "lead"},
  {2, "Stacker 2",      36, "lead"},
  {3, "Order Picker 3", 24, "lead"},
};

// ---- palette (RGB565, filled in setColors from the web dashboard's CSS vars) ----
// Dark  = index.html  :root                      (--bg/--surface/--accent/...)
// Light = index.html  :root[data-theme="light"]
// Keeping the two in step means a battery never reads one colour on the site and
// a different one here. Tap the header button to switch; the choice sticks in NVS.
uint8_t  gTheme = 0;                 // 0 = dark, 1 = light
uint16_t C_BG, C_CARD, C_SURF2, C_LINE, C_TX, C_MUT, C_TRACK;
uint16_t C_HEAD, C_HEADTX, C_BATT;   // header panel + its text + battery glyph
uint16_t C_AMP;                      // ampere line in the detail graph — --viol
// per status: 0=ok 1=warn 2=crit 3=charging -> number, pill label, pill bg, pill border
uint16_t TH_NUM[4], TH_LAB[4], TH_PBG[4], TH_PBD[4];
uint16_t TH_CARDBG[4];               // status tint — detail-view charge band
// metric colours, matching .m-volt/.m-current/.m-cap/.m-energy on the site
uint16_t C_MET[4], C_MDIV[4];        // 0=V(accent) 1=A(viol) 2=Ah(ok) 3=kWh(warn)
// detail-view chart: gridlines, the dashed zero line, and the tint under each trace
uint16_t C_GRID, C_DASH, C_VFILL, C_AFILL, C_DIV;
uint16_t C_SUN;                      // theme button: its own colour, not a metric's
void toggleTheme();                  // defined after repaintCurrentView()

// ---- live values ----
float  gV[3]={0,0,0}; bool gCharging[3]={false,false,false}; int gPct[3]={0,0,0};
float  gCur[3]={NAN,NAN,NAN};       // latest current (A, + = charging); NAN = no clamp / no data -> "N/A"
// Remaining capacity, straight from the battery_capacity() RPC — the same source
// the dashboard uses, so coulomb-counted packs read identically on both screens.
float  gAh[3]={NAN,NAN,NAN}, gWh[3]={NAN,NAN,NAN};
volatile time_t gSeen[3]={0,0,0};   // UTC time of each stacker's newest reading (4-byte, atomic across cores)
#define OFFLINE_SEC 180             // no reading for 3 min -> show OFFLINE on the card
time_t gChargeStart[3]={0,0,0};
float  gDrainPph[3]={-1,-1,-1}; int gState[3]={0,0,0};   // drain %/h (shown) ; 0=rest 1=discharge 2=charge
// persistent analytics for the voltage-only SoC/consumption model (applyReading)
float  anRestSoc[3]={-1,-1,-1}; time_t anRestTime[3]={0,0,0}; float anDrainPph[3]={-1,-1,-1};
uint32_t lastFetchMs=0; bool haveData=false; float gFill=0;
uint32_t cycleStart=0, lastAnim=0, lastSec=0; int cyclesCnt=0;   // animation/refresh timing

// ---- dual-core async fetch ----------------------------------------------------
// The Supabase fetch is blocking (TLS GET takes ~1-3s). Running it inside loop()
// froze the animation and the clock every cycle. Instead a background task on
// core 0 does the fetching and writes a staging snapshot; loop() (core 1) keeps
// animating/ticking non-stop and latches the new values only at a CYCLE BOUNDARY
// (so a value that arrives mid-animation is applied on the next cycle, never
// interrupting the fill). netMutex serializes TLS so the fetch task and the OTA
// check never open two TLS sockets at once (which would spike heap).
#define FETCH_PERIOD_MS 14000          // how often the background task polls Supabase
SemaphoreHandle_t netMutex = nullptr;              // serialize TLS (fetch vs OTA)
portMUX_TYPE dataMux = portMUX_INITIALIZER_UNLOCKED; // guard the staging snapshot
volatile bool dataReady = false;                   // staging has new values for loop()
float  sV[3]; int sPct[3]; bool sCharging[3]; time_t sChargeStart[3]; float sDrainPph[3]; int sState[3]; float sCur[3];
float  sAh[3]={NAN,NAN,NAN}, sWh[3]={NAN,NAN,NAN};

/* One cached text field: its last string and the width that string drew at.
   Declared up here, ahead of every function, because the Arduino preprocessor
   inserts its generated prototypes before the first function definition — a
   prototype taking Fld& would otherwise be parsed before the type exists. */
struct Fld { char last[16]; int16_t w; };

/* ---- SoC curves ---- */
const float LEAD_V[]={12.73,12.62,12.50,12.37,12.24,12.10,11.96,11.81,11.66,11.51,11.40};
const int   LEAD_P[]={100,90,80,70,60,50,40,30,20,10,0}; const int LEAD_N=11;
const float LIFE_V[]={3.45,3.40,3.35,3.32,3.30,3.28,3.26,3.25,3.22,3.20,3.13,3.00,2.80};
const int   LIFE_P[]={100,99,90,80,70,60,50,40,30,20,10,5,0}; const int LIFE_N=13;
int lerpSoC(const float* vt,const int* pt,int n,float x){
  if(x>=vt[0])return 100; if(x<=vt[n-1])return 0;
  for(int i=0;i<n-1;i++) if(x<=vt[i]&&x>=vt[i+1])
    return (int)lround(pt[i+1]+(x-vt[i+1])/(vt[i]-vt[i+1])*(pt[i]-pt[i+1]));
  return 0;
}
int pctFromV(const Stacker& s,float v){
  if(!strcmp(s.chem,"lead"))    return lerpSoC(LEAD_V,LEAD_P,LEAD_N,v/(s.nominal/12.0));
  if(!strcmp(s.chem,"lifepo4")) return lerpSoC(LIFE_V,LIFE_P,LIFE_N,v/round(s.nominal/3.2));
  return 0;
}
float chargeThreshold(const Stacker& s){ return !strcmp(s.chem,"lifepo4")?s.nominal*1.12:s.nominal*1.10; }

// --- state detection + voltage-only consumption model (Phase 1) ---
// Trend is measured per 12V block (same for 24V and 36V), in volts per minute.
// Charging if the pack is rising fast enough OR already above the charge voltage;
// resting (open-circuit V valid for SoC) when nearly flat; discharging otherwise.
// SoC is trusted from voltage ONLY at rest; while discharging it coasts down by
// the learned drain rate, so load sag no longer makes the % jump. Safe to tune.
#define SLOPE_UP_VBM    0.012f   // >= this per-block rise (V/min) -> charging
#define SLOPE_REST_VBM  0.006f   // |slope| below this -> resting (trust OCV)
#define DRAIN_EMA       0.4f     // smoothing on the learned discharge rate
// Current-based charging: a node with a current clamp reports amps into the pack.
// >= CHG_A amps counts as charging (matches the web dashboard). Nodes without a
// clamp report NULL current -> fall back to the voltage model above, and the card
// shows "N/A" where the amps would be.
#define CHG_A           10.0f    // >= this many amps into the battery -> charging

// Status key for stacker i (0 ok / 1 warn / 2 crit / 3 charging) + label.
// Thresholds and labels are kept identical to statusOf() in index.html, so the
// same battery never shows a different colour on the display than on the site.
int statusKey(int i,const char** label){
  if(gCharging[i]){ *label="Charging"; return 3; }   // blue theme
  int p=gPct[i];
  if(p>=50){ *label="Charged"; return 0; }
  if(p>=20){ *label="Charge soon"; return 1; }
  *label="Low battery"; return 2;
}

/* ---------------------------- text helpers --------------------------------- */
int widthF(const char* s,const GFXfont* f){ tft.setFreeFont(f); return tft.textWidth(s); }
int drawL(const char* s,int x,int by,const GFXfont* f,uint16_t col){   // left, baseline
  tft.setFreeFont(f); tft.setTextColor(col); tft.setTextDatum(L_BASELINE);
  tft.drawString(s,x,by); return x+tft.textWidth(s);
}
void drawR(const char* s,int xr,int by,const GFXfont* f,uint16_t col){ // right, baseline
  tft.setFreeFont(f); tft.setTextColor(col); tft.setTextDatum(R_BASELINE); tft.drawString(s,xr,by);
}

/* Anti-aliased rounded panel with a 1 px border. Two smooth fills rather than
   fill+draw: the inner one blends against the border and the outer against the
   backdrop, so the silhouette has no stair-steps on the curves. The smooth
   primitives cost O(r^2) extra work in the corners only — the body is still one
   fillRect — so even the ~16 fps charge bar can afford them at r=3.          */
static void panel(int x,int y,int w,int h,int r,uint16_t fill,uint16_t border,uint16_t behind){
  tft.fillSmoothRoundRect(x,y,w,h,r,border,behind);
  tft.fillSmoothRoundRect(x+1,y+1,w-2,h-2,r-1,fill,border);
}

/* ---- in-place value fields --------------------------------------------------
   A value repaints only when its own string changes, and the glyphs are drawn
   opaque over the card, so there is no erase-then-draw gap. The only thing
   cleared is the sliver a now-shorter string leaves behind. This is what stops
   the panels blinking: before, one value changing wiped the whole band.
   ------------------------------------------------------------------------- */
void fldReset(Fld& f){ f.last[0]=0; f.w=0; }
// Ink extent relative to the baseline, measured from the glyph tables.
// tft.fontHeight() reports yAdvance (Big50: 78 against 50 of ink) and clearing
// that tall would reach into the row above.
static void fontInk(const GFXfont* f,int& top,int& h){
  if(f==&Big50){ top=-49; h=51; }
  else if(f==&Num34){ top=-35; h=46; }
  else if(f==&UI16){ top=-18; h=24; }
  else if(f==&UI11){ top=-12; h=17; }
  else { top=-11; h=15; }                       // UI10
}
// left-aligned at x, on baseline by. Returns false when nothing was touched.
bool fldL(Fld& f,const char* s,int x,int by,const GFXfont* fnt,uint16_t col,uint16_t bg){
  if(f.last[0] && !strcmp(f.last,s)) return false;
  tft.setFreeFont(fnt); int w=tft.textWidth(s);
  if(w<f.w){ int t,h; fontInk(fnt,t,h); tft.fillRect(x+w, by+t, f.w-w, h, bg); }
  tft.setTextColor(col,bg); tft.setTextDatum(L_BASELINE); tft.drawString(s,x,by);
  strcpy(f.last,s); f.w=w; return true;
}
// right-aligned at xr, on baseline by
bool fldR(Fld& f,const char* s,int xr,int by,const GFXfont* fnt,uint16_t col,uint16_t bg){
  if(f.last[0] && !strcmp(f.last,s)) return false;
  tft.setFreeFont(fnt); int w=tft.textWidth(s);
  if(w<f.w){ int t,h; fontInk(fnt,t,h); tft.fillRect(xr-f.w, by+t, f.w-w, h, bg); }
  tft.setTextColor(col,bg); tft.setTextDatum(R_BASELINE); tft.drawString(s,xr,by);
  strcpy(f.last,s); f.w=w; return true;
}

/* ---------------------------- status icons --------------------------------- */
void icoCheck(int x,int cy,uint16_t c){ tft.drawWideLine(x,cy+1,x+3,cy+4,2,c); tft.drawWideLine(x+3,cy+4,x+8,cy-4,2,c); }
void icoBolt (int x,int cy,uint16_t c){     // clean lightning (matches the preview polygon)
  int Ax=x+6,Ay=cy-6, Bx=x,By=cy+1, Cx=x+4,Cy=cy+1, Dx=x+2,Dy=cy+7, Ex=x+9,Ey=cy-1, Fx=x+5,Fy=cy-1;
  tft.fillTriangle(Ax,Ay, Bx,By, Fx,Fy, c);
  tft.fillTriangle(Bx,By, Cx,Cy, Fx,Fy, c);
  tft.fillTriangle(Cx,Cy, Ex,Ey, Fx,Fy, c);
  tft.fillTriangle(Cx,Cy, Dx,Dy, Ex,Ey, c);
}
void icoWarn (int x,int cy,uint16_t c){ tft.drawTriangle(x+5,cy-5,x+10,cy+4,x,cy+4,c); tft.fillRect(x+4,cy-2,2,4,c); tft.fillRect(x+4,cy+3,2,1,c); }
void drawIcon(int key,bool charging,int x,int cy,uint16_t c){
  if(charging) icoBolt(x,cy,c); else if(key==0) icoCheck(x,cy,c); else icoWarn(x,cy,c);
}

const GFXfont* nameFont(const char* nm){
  const GFXfont* f=&NameC18; const int W=CW-2*PX;
  if(widthF(nm,f)>W) f=&NameC15; if(widthF(nm,f)>W) f=&NameC13; return f;
}

// charging elapsed -> big + unit
void chargeBig(int i,char* big,char* unit){
  long m = gChargeStart[i]>0 ? (long)((time(nullptr)-gChargeStart[i])/60) : 0; if(m<0)m=0;
  if(m>=60){ long h=m/60; if(h>99)h=99; snprintf(big,8,"%ld",h); strcpy(unit,"h"); }
  else     { snprintf(big,8,"%ld",m); strcpy(unit,"min"); }
}

/* ---------------------------- drawing --------------------------------------
   Card layout (y relative to CY), mirroring a dashboard card:
     CY+  0  status accent bar, 4px
     CY+  8  card body starts (neutral --surface, --line border)
     CY+ 30  name
     CY+ 46  context line: CHARGE LEVEL / CHARGING FOR / ~3H LEFT / RESTING
     CY+100  big value baseline + its unit
     CY+110  status pill, 22px
     CY+142  progress bar, 8px
     CY+176  metric rows, 22px apart: V, A, AH, KWH
   The inner width is only 124px, so the metric labels are units rather than the
   site's words ("CAPACITY" alone is 77px); the colour carries the rest.
   --------------------------------------------------------------------------- */
#define CB_Y    (CY+8)            // card body
#define CB_H    (CH-8)
#define BAR_Y   (CY+142)
#define BAR_H    8
#define MET_Y0  (CY+176)          // first metric row baseline
#define MET_DY   22
int lastFw[3]={-1,-1,-1};
void drawBar(int i){                                   // progress / charging-fill bar
  const char* lab; int key=statusKey(i,&lab);
  const int ix=CX[i]+PX, by=BAR_Y, bw=CW-2*PX, bh=BAR_H;
  const int fx=ix+1, fy=by+1, fh=bh-2, fmax=bw-2;      // fill sits inside the border
  if(gCharging[i]){
    int fw=(int)(fmax*gFill); if(fw<fh)fw=fh;           // gFill set by loop
    if(lastFw[i]<0 || fw<lastFw[i]){                    // first draw or cycle reset -> lay the track
      panel(ix,by,bw,bh,bh/2, C_TRACK,C_LINE,C_CARD);
    }
    // only GROW the fill (no per-frame track repaint). Blended against the
    // track, which is what the rounded leading edge actually sits on.
    tft.fillSmoothRoundRect(fx,fy,fw,fh,fh/2, TH_NUM[key], C_TRACK);
    lastFw[i]=fw;
  }else{
    panel(ix,by,bw,bh,bh/2, C_TRACK,C_LINE,C_CARD);
    if(gPct[i]>0){ int fw=fmax*gPct[i]/100; if(fw<fh)fw=fh;
      tft.fillSmoothRoundRect(fx,fy,fw,fh,fh/2, TH_NUM[key], C_TRACK); }
    lastFw[i]=-1;
  }
}

bool isOffline(int i){ return gSeen[i]>0 && (time(nullptr)-gSeen[i]) > OFFLINE_SEC; }

/* One metric row — the display's version of .metric on the site: a 2px coloured
   divider on the left, the unit in --muted, and the value in that metric's own
   colour, right-aligned. Missing data (no clamp, stale feed, RPC silent) -> N/A. */
const char* MET_UNIT[4] = {"V","A","AH","KWH"};
// Per-card field caches. A full card repaint resets them, so the next update
// draws every value once and from then on only what actually moves.
Fld fCtx[3], fBig[3], fMet[3][4];
const GFXfont* bigFont[3]={nullptr,nullptr,nullptr};   // font the big value last drew with
void cardFldReset(int i){ fldReset(fCtx[i]); fldReset(fBig[i]); bigFont[i]=nullptr; for(int r=0;r<4;r++) fldReset(fMet[i][r]); }

// the parts of a metric row that never change: the coloured rule and the unit
void drawMetricChrome(int i,int r){
  const int ix=CX[i]+PX, by=MET_Y0+r*MET_DY;
  tft.fillRect(ix, by-13, 2, 17, C_MDIV[r]);        // .metric border-left
  drawL(MET_UNIT[r], ix+8, by, &UI10, C_MUT);       // .ml -> --muted
}
void metricValue(int i,int r,char* out,int n,uint16_t* col){
  *col=C_MET[r]; bool off=isOffline(i);
  switch(r){
    case 0:                                                      // voltage
      if(off) strcpy(out,"N/A"); else snprintf(out,n,"%.2f",gV[i]);
      break;
    case 1: {                                                    // current, signed
      if(off||isnan(gCur[i])) strcpy(out,"N/A");
      else { int ia=(int)lround(gCur[i]); snprintf(out,n, ia>0?"+%d":"%d", ia); }
      break; }
    case 2:                                                      // remaining Ah
      if(off||isnan(gAh[i])) strcpy(out,"N/A"); else snprintf(out,n,"%.0f",gAh[i]);
      break;
    default: {                                                   // remaining kWh
      if(off||isnan(gWh[i])) strcpy(out,"N/A");
      else { float k=gWh[i]/1000.0f; snprintf(out,n, k>=10?"%.1f":"%.2f", k); }
      break; }
  }
  if(!strcmp(out,"N/A")) *col=C_MUT;
}
// the line under the stacker's name: what the big number means right now
void cardContext(int i,char* out,int n,uint16_t* col){
  *col=C_MUT;
  if(isOffline(i)){ snprintf(out,n,"OFFLINE"); *col=TH_NUM[2]; return; }
  if(gCharging[i]){ snprintf(out,n,"CHARGING FOR"); return; }
  if(gState[i]==1 && gDrainPph[i]>0){
    // "EST." rather than a "~": these GFX fonts only carry 0x20..0x7a, so a tilde
    // (0x7e) is silently dropped by TFT_eSPI and the estimate reads as a fact.
    float hl=gPct[i]/gDrainPph[i];
    if(hl>=1) snprintf(out,n,"EST. %dH LEFT",(int)lround(hl));
    else      snprintf(out,n,"EST. %dM LEFT",(int)lround(hl*60));
    return;
  }
  if(gState[i]==0){ snprintf(out,n,"RESTING"); return; }
  snprintf(out,n,"CHARGE LEVEL");
}
// one value, repainted only if its text moved
void drawMetricValue(int i,int r){
  const int ix=CX[i]+PX, iw=CW-2*PX, by=MET_Y0+r*MET_DY;
  char vb[12]; uint16_t col;
  metricValue(i,r,vb,sizeof(vb),&col);
  fldR(fMet[i][r], vb, ix+iw, by, &UI16, col, C_CARD);
}
void drawBigVal(int i){
  const char* lab; int key=statusKey(i,&lab);
  const int ix=CX[i]+PX, iw=CW-2*PX, by=CY+100;
  const bool off=isOffline(i);
  char big[8],unit[6];
  if(off){ strcpy(big,"N/A"); unit[0]=0; }
  else if(gCharging[i]) chargeBig(i,big,unit);
  else { snprintf(big,sizeof(big),"%d",gPct[i]); strcpy(unit,"%"); }
  char ks[16]; snprintf(ks,sizeof(ks),"%s%s",big,unit);
  if(fBig[i].last[0] && !strcmp(fBig[i].last,ks)) return;

  const GFXfont* bf = off ? &UI16 : &Big50;        // shrink if it will not fit with the unit
  if(bf==&Big50 && widthF(big,bf)+6+widthF(unit,&UI16) > iw) bf=&Num34;
  const uint16_t col = off ? C_MUT : TH_NUM[key];
  const int bby = off ? CY+96 : by;

  // A font change also flips the status key and repaints the whole card, but
  // clear the band anyway if it ever reaches this path: a short font cannot
  // erase what a tall one left behind.
  if(bigFont[i]!=bf){ tft.fillRect(ix, CY+50, iw, 56, C_CARD); bigFont[i]=bf; }

  tft.setFreeFont(bf); tft.setTextColor(col,C_CARD); tft.setTextDatum(L_BASELINE);
  tft.drawString(big,ix,bby);
  int ex=ix+tft.textWidth(big);
  // Everything right of the number is cleared at FULL band height, and before
  // the unit is drawn. drawString does paint an opaque box behind its glyphs,
  // but only as tall as the font in use, so the little UI16 unit cannot erase
  // the 50 px digit that stood where it now sits when the number loses one.
  // That, and the 6 px gap, is where the stray pixels came from.
  if(ex < ix+iw) tft.fillRect(ex, CY+50, ix+iw-ex, 56, C_CARD);
  if(unit[0]){ tft.setFreeFont(&UI16); tft.setTextColor(col,C_CARD);
    tft.drawString(unit,ex+6,by); }
  strcpy(fBig[i].last,ks);
}
void drawCard(int i){
  const char* lab; int key=statusKey(i,&lab);
  const int x=CX[i], ix=x+PX, iw=CW-2*PX;

  tft.fillSmoothRoundRect(x,CY,CW,4,2, TH_NUM[key], C_BG);     // status accent bar
  panel(x,CB_Y,CW,CB_H,12, C_CARD,C_LINE,C_BG);                // neutral card, as on the site

  drawL(STK[i].name, ix, CY+30, nameFont(STK[i].name), C_TX);

  cardFldReset(i);                             // card is new -> every field draws once
  char ctx[20]; uint16_t ccol; cardContext(i,ctx,sizeof(ctx),&ccol);
  fldL(fCtx[i], ctx, ix, CY+46, &UI10, ccol, C_CARD);

  drawBigVal(i);

  // status pill
  {
    int lw=widthF(lab,&UI10), icoW=10, gap=4;
    int ph=22, py=CY+110;                      // fixed-width pill — same for every card
    int cw=icoW+gap+lw, cx=ix+(iw-cw)/2;       // icon+label centered in the pill
    panel(ix,py,iw,ph,ph/2, TH_PBG[key],TH_PBD[key],C_CARD);
    drawIcon(key, gCharging[i], cx, py+ph/2, TH_LAB[key]);
    drawL(lab, cx+icoW+gap, py+ph/2+4, &UI10, TH_LAB[key]);
  }

  lastFw[i]=-1; drawBar(i);   // card was just repainted -> force a fresh track under the bar

  for(int r=0;r<4;r++){ drawMetricChrome(i,r); drawMetricValue(i,r); }
}

/* flicker-free update: same status key -> clear only the two value bands and
   redraw in place over the card background. No full-card repaint, no flash.
   The card is now one neutral colour, so C_CARD is the erase colour.           */
// Update pass: each value decides for itself whether to repaint. Nothing is
// erased wholesale, so a card with one changed digit shows exactly one change.
void redrawNums(int i){
  const int ix=CX[i]+PX;
  char ctx[20]; uint16_t ccol; cardContext(i,ctx,sizeof(ctx),&ccol);
  fldL(fCtx[i], ctx, ix, CY+46, &UI10, ccol, C_CARD);
  drawBigVal(i);
  drawBar(i);                                  // already a localized track/fill repaint
  for(int r=0;r<4;r++) drawMetricValue(i,r);
}

/* header — panel on the card colour, battery glyph, title, theme button, clock.
   Widths at UI16: title 201, widest clock ("12:47:10 PM") 154. The button is
   parked left of a fixed 158px clock slot so it never moves as the time ticks. */
#define HDR_Y     8
#define HDR_H     36
#define HDR_MIDY  (HDR_Y+HDR_H/2)              // 26
#define HDR_CLKR  (SCRW-20)                    // 460 — clock right edge
// Clock at UI11, not UI16: "12:47:10 AM" is 104 px there against 155, so the slot
// drops from 158 to 108. The theme button hangs off the slot's left edge, so the
// narrower clock is also what opens the gap to the title (255 -> 314, was 13 px).
#define HDR_CLKW  108                          // reserved clock slot
#define HDR_CLKB  (HDR_MIDY+6)                 // clock sits on the title's baseline
#define TB_W      30
#define TB_H      26
#define TB_GAP    8                            // button to clock slot
#define TB_X      (HDR_CLKR-HDR_CLKW-TB_GAP-TB_W)
#define TB_Y      (HDR_MIDY-TB_H/2)            // 13
// Drawn rather than blitted: the old 🔋 bitmap had the white header baked into
// its background, which would show as a white box once the header follows a theme.
void drawBatteryGlyph(int x,int cy){
  tft.drawSmoothRoundRect(x,cy-7,3,2,21,14, C_BATT,C_HEAD);
  tft.fillRect(x+21,cy-3,3,6, C_BATT);         // terminal nub
  tft.fillRect(x+3,cy-4,12,8, C_BATT);         // level
}
// Sun while dark (tap for light), moon while light (tap for dark) — the same
// affordance as the dashboard's .theme-btn.
void drawThemeButton(){
  const int cx=TB_X+TB_W/2, cy=TB_Y+TB_H/2;
  panel(TB_X,TB_Y,TB_W,TB_H,8, C_SURF2,C_LINE,C_HEAD);
  if(gTheme==0){
    tft.fillCircle(cx,cy,4, C_SUN);
    for(int a=0;a<8;a++){ float an=a*(float)M_PI/4.0f;
      tft.drawLine(cx+(int)lroundf(6*cosf(an)), cy+(int)lroundf(6*sinf(an)),
                   cx+(int)lroundf(9*cosf(an)), cy+(int)lroundf(9*sinf(an)), C_SUN); }
  }else{
    tft.fillCircle(cx,cy,7, C_MET[0]);
    tft.fillCircle(cx+3,cy-2,7, C_SURF2);      // bite out of the disc -> crescent
  }
}
void drawHeaderPanel(){
  const int hx=M, hw=SCRW-2*M;
  panel(hx,HDR_Y,hw,HDR_H,10, C_HEAD,C_LINE,C_BG);
  drawBatteryGlyph(hx+10, HDR_MIDY);
  drawL("Battery monitor", hx+44, HDR_MIDY+6, &UI16, C_HEADTX);
  drawThemeButton();
}
char lastClk[16]="";
void drawClockLine(){
  char clk[16]="--:--:-- --"; time_t now=time(nullptr); struct tm tm;
  if(localtime_r(&now,&tm)) strftime(clk,sizeof(clk),"%I:%M:%S %p",&tm);
  if(!strcmp(clk,lastClk)) return;
  // Right-aligned: when the string gets shorter (12:59 -> 1:00) its old left edge
  // would stay behind, so clear the slot on a width change. Otherwise opaque text
  // repaints in place — no per-second flicker.
  bool widthChanged = (lastClk[0]==0) || (strlen(clk)!=strlen(lastClk));
  strcpy(lastClk,clk);
  if(widthChanged) tft.fillRect(HDR_CLKR-HDR_CLKW, HDR_Y+4, HDR_CLKW, HDR_H-8, C_HEAD);
  tft.setFreeFont(&UI11); tft.setTextDatum(R_BASELINE);
  tft.setTextColor(C_HEADTX,C_HEAD);
  tft.drawString(clk, HDR_CLKR, HDR_CLKB);
}

/* redraw a card only when its visible content changed -> no flicker */
char cSig[3][64]={"","",""};
int  cKey[3]={-9,-9,-9};   // structural state (status key + charging) last drawn; -9 = never
// Everything the card actually shows goes in the signature (NAN -> sentinel), so a
// value that changed always repaints and one that didn't never does.
void cardSig(int i,char* out,int n){
  const char* lab; int key=statusKey(i,&lab);
  float cur=isnan(gCur[i])?-999.0f:roundf(gCur[i]);
  float ah =isnan(gAh[i]) ?-1.0f  :roundf(gAh[i]);
  float wh =isnan(gWh[i]) ?-1.0f  :roundf(gWh[i]/10.0f);
  char ctx[20]; uint16_t cc; cardContext(i,ctx,sizeof(ctx),&cc);
  if(gCharging[i]){ char b[8],u[6]; chargeBig(i,b,u);
    snprintf(out,n,"c%d|%s%s|%.2f|%.0f|%.0f|%.0f",key,b,u,gV[i],cur,ah,wh); }
  else snprintf(out,n,"p%d|%d|%.2f|%s|%.0f|%.0f|%.0f",key,gPct[i],gV[i],ctx,cur,ah,wh);
}
void redrawChanged(){
  for(int i=0;i<3;i++){
    const char* lab; int key=statusKey(i,&lab);
    int ks=key*4+(gCharging[i]?2:0)+(isOffline(i)?1:0);  // offline flip also forces a full repaint
    char s[64]; cardSig(i,s,sizeof(s));
    if(ks!=cKey[i]){ drawCard(i); cKey[i]=ks; strcpy(cSig[i],s); }      // full repaint (rare)
    else if(strcmp(s,cSig[i])){ redrawNums(i); strcpy(cSig[i],s); }     // numbers in place (no flash)
  }
}

/* ------------------------------ network ------------------------------------ */
bool httpGet(const String& path,String& out){
  if(WiFi.status()!=WL_CONNECTED) return false;
  WiFiClientSecure client; client.setInsecure();
  HTTPClient https;
  if(!https.begin(client,SB_URL+path)) return false;
  https.addHeader("apikey",SB_KEY);
  https.addHeader("Authorization",String("Bearer ")+SB_KEY);
  int code=https.GET(); bool ok=(code==200);
  if(ok) out=https.getString(); https.end(); return ok;
}
time_t timegm_utc(struct tm* t){
  static const int cum[]={0,31,59,90,120,151,181,212,243,273,304,334};
  long year=t->tm_year+1900;
  long days=(year-1970)*365+(year-1969)/4-(year-1901)/100+(year-1601)/400;
  days+=cum[t->tm_mon]+(t->tm_mday-1);
  if(t->tm_mon>1 && ((year%4==0&&year%100!=0)||year%400==0)) days+=1;
  return ((time_t)days*24L*3600L)+t->tm_hour*3600L+t->tm_min*60L+t->tm_sec;
}
bool fetchLatest(const Stacker& s,float& v){
  String body,path="/rest/v1/readings?stacker_id=eq."+String(s.id)+
                    "&select=voltage&order=created_at.desc&limit=1";
  if(!httpGet(path,body)) return false;
  JsonDocument doc; if(deserializeJson(doc,body)||doc.size()<1) return false;
  v=doc[0]["voltage"].as<float>(); return true;
}
time_t fetchChargeStart(const Stacker& s){
  String body,path="/rest/v1/readings?stacker_id=eq."+String(s.id)+
                    "&voltage=lt."+String(chargeThreshold(s),2)+
                    "&select=created_at&order=created_at.desc&limit=1";
  if(!httpGet(path,body)) return 0;
  JsonDocument doc; if(deserializeJson(doc,body)||doc.size()<1) return 0;
  struct tm tm={0}; const char* ts=doc[0]["created_at"];
  if(ts && strptime(ts,"%Y-%m-%dT%H:%M:%S",&tm)) return timegm_utc(&tm);
  return 0;
}
// Current-based charge start (clamp nodes): newest reading whose current was still
// below CHG_A -> charging began right after it. Used for the "Xmin / Xh" elapsed.
time_t fetchChargeStartCur(const Stacker& s){
  String body,path="/rest/v1/readings?stacker_id=eq."+String(s.id)+
                    "&current=lt."+String(CHG_A,1)+
                    "&select=created_at&order=created_at.desc&limit=1";
  if(!httpGet(path,body)) return 0;
  JsonDocument doc; if(deserializeJson(doc,body)||doc.size()<1) return 0;
  struct tm tm={0}; const char* ts=doc[0]["created_at"];
  if(ts && strptime(ts,"%Y-%m-%dT%H:%M:%S",&tm)) return timegm_utc(&tm);
  return 0;
}
// Fetch the last few readings and fit a line: returns the newest voltage and the
// voltage trend (volts/min, + = rising). Drives charge/rest/discharge detection.
bool fetchSeries(const Stacker& s,float& vLatest,float& cLatest,float& slopeVpm,time_t& tSeen){
  tSeen=0; cLatest=NAN;
  String body,path="/rest/v1/readings?stacker_id=eq."+String(s.id)+
                   "&select=voltage,current,created_at&order=created_at.desc&limit=10";
  if(!httpGet(path,body)) return false;
  JsonDocument doc; if(deserializeJson(doc,body)||doc.size()<1) return false;
  int n=doc.size();
  vLatest=doc[0]["voltage"].as<float>();
  if(!doc[0]["current"].isNull()) cLatest=doc[0]["current"].as<float>();   // NULL -> stays NAN -> "N/A"
  double tx[10],vy[10]; int m=0; time_t t0=0;         // x=minutes rel. to newest (<=0)
  for(int k=0;k<n && m<10;k++){
    const char* ts=doc[k]["created_at"]; struct tm tm={0};
    if(ts && strptime(ts,"%Y-%m-%dT%H:%M:%S",&tm)){
      time_t t=timegm_utc(&tm); if(m==0){ t0=t; tSeen=t; }
      tx[m]=(double)(t-t0)/60.0; vy[m]=doc[k]["voltage"].as<float>(); m++;
    }
  }
  if(m<2){ slopeVpm=0; return true; }
  double sx=0,sy=0,sxx=0,sxy=0;
  for(int k=0;k<m;k++){ sx+=tx[k]; sy+=vy[k]; sxx+=tx[k]*tx[k]; sxy+=tx[k]*vy[k]; }
  double den=(double)m*sxx - sx*sx;
  slopeVpm = (den>-1e-9 && den<1e-9)?0.0f:(float)(((double)m*sxy - sx*sy)/den);
  return true;
}
// Remaining capacity for the whole fleet in one call — the SAME battery_capacity()
// RPC the dashboard uses, so coulomb-counted packs and voltage-estimated ones read
// identically on both screens. STABLE function, so PostgREST serves it over GET.
// A stacker the RPC omits (or reports NULL for) keeps NAN and shows "N/A".
bool fetchCapacity(float* ah,float* wh){
  String body;
  if(!httpGet("/rest/v1/rpc/battery_capacity",body)) return false;
  JsonDocument doc; if(deserializeJson(doc,body)) return false;
  for(int i=0;i<3;i++){ ah[i]=NAN; wh[i]=NAN; }
  for(JsonVariant it: doc.as<JsonArray>()){
    int id=it["stacker_id"]|0;
    for(int i=0;i<3;i++) if(STK[i].id==id){
      if(!it["remaining_ah"].isNull()) ah[i]=it["remaining_ah"].as<float>();
      if(!it["remaining_wh"].isNull()) wh[i]=it["remaining_wh"].as<float>();
    }
  }
  return true;
}
// Turn a reading + trend into displayed values, updating the persistent rest/drain
// model. Writes through pointers so the setup poll (g*) and the background task
// (l*) share one implementation.  oSt holds the PREVIOUS state on entry.
void applyReading(int i,float v,float c,float slopeVpm,
                  float* oV,int* oPct,bool* oCh,time_t* oCs,float* oDr,int* oSt,float* oCur){
  const Stacker& s=STK[i];
  float sl = slopeVpm/(s.nominal/12.0f);              // V per 12V-block per minute
  time_t now=time(nullptr); bool clk=now>1600000000;  // NTP synced?
  int raw=pctFromV(s,v);
  bool haveCur = !isnan(c);                           // clamp present for this node?
  bool charging = haveCur ? (c>=CHG_A)               // current says charging (>= CHG_A amps in)
                          : ((sl>=SLOPE_UP_VBM) || (v>=chargeThreshold(s)));  // else voltage model
  int state = charging?2:(sl<=-SLOPE_REST_VBM?1:0);   // 0 rest 1 discharge 2 charge
  int pct;
  if(charging){
    if(*oSt!=2) *oCs = haveCur ? fetchChargeStartCur(s) : fetchChargeStart(s);  // just transitioned in
    pct = (anRestSoc[i]>=0)?(int)lround(anRestSoc[i]):raw;
  } else {
    *oCs=0;
    if(state==0){                                      // RESTING: open-circuit V is valid
      if(clk && anRestSoc[i]>=0 && anRestTime[i]>0 && now>anRestTime[i]){
        float dsoc=anRestSoc[i]-raw, dh=(now-anRestTime[i])/3600.0f;
        if(dsoc>0 && dh>0.08f){ float r=dsoc/dh;       // learn drain between two rests
          anDrainPph[i]=(anDrainPph[i]<0)?r:(DRAIN_EMA*r+(1.0f-DRAIN_EMA)*anDrainPph[i]); }
      }
      anRestSoc[i]=raw; anRestTime[i]=clk?now:0; pct=raw;
    } else {                                           // DISCHARGING: coast down by learned rate
      if(clk && anRestSoc[i]>=0 && anRestTime[i]>0 && anDrainPph[i]>0){
        float est=anRestSoc[i]-anDrainPph[i]*((now-anRestTime[i])/3600.0f);
        if(est>anRestSoc[i])est=anRestSoc[i]; pct=(int)lround(est);
      } else pct=raw;                                  // no model yet -> fall back to OCV
    }
  }
  if(pct<0)pct=0; if(pct>100)pct=100;
  *oV=v; *oPct=pct; *oCh=charging; *oDr=anDrainPph[i]; *oSt=state; *oCur=c;
}
void poll(){
  bool any=false;
  for(int i=0;i<3;i++){ float v,c,slope;
    time_t ts=0;
    if(fetchSeries(STK[i],v,c,slope,ts)){ any=true; gSeen[i]=ts;
      applyReading(i,v,c,slope,&gV[i],&gPct[i],&gCharging[i],&gChargeStart[i],&gDrainPph[i],&gState[i],&gCur[i]); }
  }
  fetchCapacity(gAh,gWh);                     // one call for the whole fleet
  if(any){ haveData=true; lastFetchMs=millis(); }
  redrawChanged();
}

// Background task (core 0): fetch Supabase, write the staging snapshot, flag loop().
// Never touches the TFT — all drawing stays on core 1. Seeds from the values that
// setup()'s initial poll() already placed in the live arrays, so a stacker whose
// fetch fails keeps its last known value instead of resetting.
/* ===================== touch + detail (tap a card -> graph) ================= */
// XPT2046 resistive touch. Tap a card on the home screen to open its voltage
// graph; BACK returns; 1h/12h/24h pick the range. Points come pre-averaged from
// the Supabase readings_buckets() RPC, so the ESP32 parses only ~120 rows.
uint16_t touchCal[5]; bool haveTouchCal=false;
int  gView=0;            // 0 = home, 1 = detail
int  gDetStk=0;          // stacker shown in detail
int  gDetHours=12;       // detail range in hours (1 / 12 / 24)
bool gTouchDown=false;   // act on the press edge only
uint32_t gDetFetchMs=0;
// async detail fetch: display core requests, netTask (core 0) fetches, display core paints.
// Handshake prevents both cores touching the dv[] arrays at once (see netTask / loop).
volatile bool gDetReq=false;    // display -> net: please fetch
volatile bool gDetReady=false;  // net -> display: dv[] holds fresh data, paint it
int gDetReqStk=0, gDetReqHours=12;   // what the display core asked for
int gDetGotStk=0, gDetGotHours=0;    // what dv[] actually holds now (set by netTask before gDetReady)

/* Detail-view geometry, laid out to mirror the dashboard's detail modal:
     row 1  BACK pill + title
     row 2  segmented range control (one bar, the active range a filled pill)
     card   VOLTAGE pane over CURRENT pane, shared time axis, all inside one card
     strip  VOLTAGE | CURRENT | CAPACITY | ENERGY
   Verified against the real GFX fonts: the widest title ("Order Picker 3  24V",
   244 px at UI16) clears the BACK pill, and the widest strip value needs the
   number at UI16 with its unit at UI10 to stay inside a 115 px cell.          */
#define D_MG   10
#define D_BKX  D_MG
#define D_BKY  8
// BACK pill, sized from the glyphs rather than guessed: arrow 14 + gap 10 +
// "BACK" 67 at UI16 = 91, plus 13 px padding either side. The old 104 px pill
// cut 3 px off the K. Baseline 31 puts the 16 px cap height 7 px off each edge.
#define D_BKAW 14
#define D_BKPD 13
#define D_BKW  (D_BKAW+10+67+2*D_BKPD)
#define D_BKH  30
#define D_BKBL 31
#define D_SEGY 44                        // segmented range control
#define D_SEGH 30
#define D_SEGW (SCRW-2*D_MG)
#define D_CDY  80                        // chart card
#define D_CDH  194
#define D_CL   62                        // plot left / right
#define D_CR   (SCRW-D_MG-12)
#define D_VHY  96                        // VOLTAGE header baseline
#define D_VPT  108                       // voltage plot top / bottom
#define D_VPB  168
#define D_DIVY 180                       // divider between the panes
#define D_AHY  196                       // CURRENT header baseline
#define D_APT  208                       // current plot top / bottom
#define D_APB  248
#define D_TXY  266                       // time-axis baseline
#define D_STY  280                       // stats strip
#define D_STH  38
const int D_SGW  = (D_SEGW-6)/3;
const int D_CELL = (SCRW-2*D_MG)/4;      // 115
const int D_HRS[3] = {1,12,24};

int  dvN=0; long dvSec[130]; float dvV[130]; float dvC[130];   // dvC: avg current per bucket, NAN when the node has no clamp
bool fetchBuckets(int stkId,int hours){
  dvN=0;
  if(!netMutex || xSemaphoreTake(netMutex,pdMS_TO_TICKS(4000))!=pdTRUE) return false;
  String body,path="/rest/v1/rpc/readings_buckets?p_stacker="+String(stkId)+
                   "&p_hours="+String(hours)+"&p_buckets=120";
  bool ok=httpGet(path,body);
  xSemaphoreGive(netMutex);
  if(!ok) return false;
  JsonDocument doc; if(deserializeJson(doc,body)) return false;
  for(JsonVariant it: doc.as<JsonArray>()){
    if(dvN>=130) break;
    dvSec[dvN]=(long)it["sec"].as<long long>(); dvV[dvN]=it["v"].as<float>();
    dvC[dvN]=it["c"].isNull()?NAN:it["c"].as<float>(); dvN++;
  }
  return dvN>0;
}
// Segmented control: one bar, the active range a filled accent pill. Repainting the
// whole bar each time is what erases the pill that was active before.
void drawRangeBtns(){
  panel(D_MG,D_SEGY,D_SEGW,D_SEGH,10, C_CARD,C_LINE,C_BG);
  tft.setFreeFont(&UI16); tft.setTextDatum(MC_DATUM);
  for(int b=0;b<3;b++){
    int bx=D_MG+3+b*D_SGW; bool on=(gDetHours==D_HRS[b]);
    char lb[6]; snprintf(lb,sizeof(lb),"%dh",D_HRS[b]);
    if(on){ tft.fillSmoothRoundRect(bx,D_SEGY+3,D_SGW,D_SEGH-6,8, TH_NUM[3],C_CARD); tft.setTextColor(C_CARD); }
    else  { tft.setTextColor(C_MUT); }
    tft.drawString(lb,bx+D_SGW/2,D_SEGY+D_SEGH/2+1);
  }
}
// Tint under a trace, from the trace down (or up) to a baseline row.
static void fillUnder(int x0,int y0,int x1,int y1,int base,uint16_t col){
  for(int xx=x0; xx<=x1; xx++){
    int yy = (x1==x0)? y1 : y0+(y1-y0)*(xx-x0)/(x1-x0);
    if(yy<base) tft.drawFastVLine(xx,yy,base-yy,col);
    else if(yy>base) tft.drawFastVLine(xx,base,yy-base,col);
  }
}
// One card holding a VOLTAGE pane over a CURRENT pane (zero-centered), each with a
// tinted area under its trace, sharing one time axis. A node with no clamp gives the
// voltage pane the whole card and keeps the charge band, which is then the only thing
// left showing when it was on charge.
void drawDetailChart(){
  const Stacker& s=STK[gDetStk];
  const int W=D_CR-D_CL;
  panel(D_MG,D_CDY,SCRW-2*D_MG,D_CDH,12, C_CARD,C_LINE,C_BG);
  if(dvN<1){ tft.setFreeFont(&UI16); tft.setTextColor(C_MUT,C_CARD); tft.setTextDatum(MC_DATUM);
    tft.drawString("no data for this range",SCRW/2,D_CDY+D_CDH/2); return; }

  bool hasCur=false; for(int i=0;i<dvN;i++) if(!isnan(dvC[i])){ hasCur=true; break; }
  const int vTop=D_VPT, vBot = hasCur? D_VPB : D_APB;   // no clamp -> voltage takes the card

  time_t tEnd=time(nullptr), tStart=tEnd-(time_t)gDetHours*3600;
  auto X=[&](long sec)->int{ float f=(float)(sec-tStart)/(float)(tEnd-tStart); if(f<0)f=0; if(f>1)f=1; return D_CL+(int)(f*W); };

  // ---------- voltage pane ----------
  float rmn=dvV[0],rmx=dvV[0];
  for(int i=0;i<dvN;i++){ if(dvV[i]<rmn)rmn=dvV[i]; if(dvV[i]>rmx)rmx=dvV[i]; }
  float mn=rmn,mx=rmx; if(mx-mn<0.3f){ float m=(mn+mx)/2; mn=m-0.2f; mx=m+0.2f; }
  float pad=(mx-mn)*0.12f; mn-=pad; mx+=pad;
  auto YV=[&](float v)->int{ float f=(v-mn)/(mx-mn); if(f<0)f=0; if(f>1)f=1; return vBot-(int)(f*(vBot-vTop)); };

  tft.fillRect(D_MG+12,D_VHY-10,3,11, TH_NUM[0]);
  drawL("VOLTAGE", D_MG+20, D_VHY, &UI10, C_MUT);   // label only: the value is in the strip

  // charge band first, so the area tint and gridlines land on top of it
  if(!hasCur){ float cth=chargeThreshold(s);
    for(int i=0;i<dvN;){ if(dvV[i]>=cth){ int j=i; while(j+1<dvN && dvV[j+1]>=cth) j++;
        int x1=X(dvSec[i]),x2=X(dvSec[j]); if(x2<=x1)x2=x1+2;
        tft.fillRect(x1,vTop,x2-x1,vBot-vTop,TH_CARDBG[3]); i=j+1; } else i++; } }

  { int px=0,py=0;
    for(int i=0;i<dvN;i++){ int x=X(dvSec[i]),y=YV(dvV[i]);
      if(i) fillUnder(px,py,x,y,vBot,C_VFILL); px=x;py=y; } }
  tft.setFreeFont(&UI11); tft.setTextDatum(MR_DATUM); tft.setTextColor(C_MUT,C_CARD);
  for(int k=0;k<=2;k++){ float vv=mn+(mx-mn)*k/2; int yy=YV(vv);
    tft.drawFastHLine(D_CL,yy,W,C_GRID);
    char l[8]; snprintf(l,sizeof(l),"%.1f",vv); tft.drawString(l,D_CL-6,yy); }
  { int px=0,py=0;
    for(int i=0;i<dvN;i++){ int x=X(dvSec[i]),y=YV(dvV[i]); if(i) tft.drawWideLine(px,py,x,y,2,TH_NUM[0]); px=x;py=y; }
    tft.fillCircle(px,py,3,TH_NUM[0]); }

  // ---------- current pane (violet, zero-centered) ----------
  if(hasCur){
    // edge to edge inside the card: an inset rule reads as stray ink, a full-width
    // one reads as the boundary between the two panes
    tft.drawFastHLine(D_MG+1,D_DIVY,SCRW-2*D_MG-2,C_DIV);
    float amx=1; for(int i=0;i<dvN;i++) if(!isnan(dvC[i])){ float a=fabsf(dvC[i]); if(a>amx)amx=a; }
    amx*=1.15f;
    const int aMid=(D_APT+D_APB)/2, aHalf=(D_APB-D_APT)/2;
    auto YA=[&](float a)->int{ float f=a/amx; if(f<-1)f=-1; if(f>1)f=1; return aMid-(int)(f*aHalf); };
    int af=amx>=10?0:1, az=YA(0);

    tft.fillRect(D_MG+12,D_AHY-10,3,11, C_AMP);
    drawL("CURRENT", D_MG+20, D_AHY, &UI10, C_MUT);

    { int px=0,py=0; bool first=true;
      for(int i=0;i<dvN;i++){ if(isnan(dvC[i])) continue; int x=X(dvSec[i]),y=YA(dvC[i]);
        if(!first) fillUnder(px,py,x,y,az,C_AFILL); px=x;py=y; first=false; } }
    tft.setFreeFont(&UI11); tft.setTextDatum(MR_DATUM); tft.setTextColor(C_MUT,C_CARD);
    for(int k=1;k>=-1;k-=2){ float av=amx*k; int yy=YA(av);
      tft.drawFastHLine(D_CL,yy,W,C_GRID);
      char l[8]; snprintf(l,sizeof(l),"%+.*f",af,av); tft.drawString(l,D_CL-6,yy); }
    for(int xx=D_CL; xx<D_CR; xx+=6) tft.drawFastHLine(xx,az,3,C_DASH);   // dashed zero
    tft.drawString("0",D_CL-6,az);
    { int qx=0,qy=0;
      for(int i=0;i<dvN;i++){ if(isnan(dvC[i])) continue; int x=X(dvSec[i]),y=YA(dvC[i]);
        if(qx) tft.drawWideLine(qx,qy,x,y,2,C_AMP); qx=x;qy=y; }
      if(qx) tft.fillCircle(qx,qy,3,C_AMP); }
  }

  // ---------- shared time axis ----------
  tft.setFreeFont(&UI11); tft.setTextColor(C_MUT,C_CARD);
  for(int k=0;k<=2;k++){ time_t t=tStart+(time_t)(tEnd-tStart)*k/2; struct tm tm; char l[8]="";
    if(localtime_r(&t,&tm)) strftime(l,sizeof(l),"%H:%M",&tm);
    tft.setTextDatum(k==0?BL_DATUM:(k==2?BR_DATUM:BC_DATUM));
    tft.drawString(k==2?"now":l, k==0?D_CL:(k==2?D_CR:(D_CL+D_CR)/2), D_TXY); }
}
// VOLTAGE | CURRENT | CAPACITY | ENERGY, the live values. The panes above carry
// only their labels, so nothing is printed twice. The number is UI16 and its unit
// UI10, which keeps the widest value ("22.5 kWh", 116 px all at UI16) inside a
// 115 px cell.
Fld fStat[4];
// VOLTAGE | CURRENT | CAPACITY | ENERGY, the live values. force=true repaints the
// strip whole (entering the view, theme change); otherwise each cell repaints only
// when its own text moved, so a poll that changes nothing draws nothing.
void drawDetailStats(bool force){
  const int i=gDetStk; const bool off=isOffline(i);
  const char* lab[4]={"VOLTAGE","CURRENT","CAPACITY","ENERGY"};
  const char* unit[4]={"V","A","Ah","kWh"};
  char val[4][12];
  if(off) strcpy(val[0],"N/A"); else snprintf(val[0],12,"%.2f",gV[i]);
  if(off||isnan(gCur[i])) strcpy(val[1],"N/A"); else snprintf(val[1],12,"%+.1f",gCur[i]);
  if(off||isnan(gAh[i]))  strcpy(val[2],"N/A"); else snprintf(val[2],12,"%.0f",gAh[i]);
  if(off||isnan(gWh[i]))  strcpy(val[3],"N/A");
  else { float k=gWh[i]/1000.0f; snprintf(val[3],12, k>=10?"%.1f":"%.2f", k); }

  if(force){
    panel(D_MG,D_STY,SCRW-2*D_MG,D_STH,10, C_CARD,C_LINE,C_BG);
    for(int c=0;c<4;c++){
      int cx=D_MG+c*D_CELL;
      if(c) tft.drawFastVLine(cx,D_STY+7,D_STH-14,C_LINE);
      drawL(lab[c], cx+10, D_STY+14, &UI10, C_MUT);
      fldReset(fStat[c]);
    }
  }
  for(int c=0;c<4;c++){
    char txt[20]; snprintf(txt,sizeof(txt),"%s %s",val[c],unit[c]);
    if(fStat[c].last[0] && !strcmp(fStat[c].last,txt)) continue;
    const int cx=D_MG+c*D_CELL, by=D_STY+33;
    const bool na=!strcmp(val[c],"N/A");
    tft.setFreeFont(&UI16); tft.setTextColor(na?C_MUT:C_MET[c],C_CARD); tft.setTextDatum(L_BASELINE);
    tft.drawString(val[c],cx+10,by);
    int ex=cx+10+tft.textWidth(val[c]);
    // cleared before the unit goes down, for the same reason as the big value:
    // the UI10 unit's own opaque box is too short to erase a UI16 digit
    int edge=cx+D_CELL-3;
    if(ex<edge) tft.fillRect(ex, by-18, edge-ex, 24, C_CARD);
    if(!na){ tft.setFreeFont(&UI10); tft.setTextColor(C_MUT,C_CARD);
      tft.drawString(unit[c],ex+4,by); }
    strcpy(fStat[c].last,txt);
  }
}
// --- detail data cache (display core only): instant reopen of a recently viewed graph ---
#define NBCACHE   6
#define BCACHE_TTL 120000UL       // 2 min; after this a reopen re-fetches for freshness
struct BCache{ int stk=-1,hrs=0; uint32_t ts=0; int n=0; long sec[130]; float v[130]; float c[130]; };
BCache bcache[NBCACHE]; int bcacheHead=0;
int cacheFind(int stk,int hrs){
  for(int i=0;i<NBCACHE;i++)
    if(bcache[i].n>0 && bcache[i].stk==stk && bcache[i].hrs==hrs && millis()-bcache[i].ts<BCACHE_TTL) return i;
  return -1;
}
void cacheLoad(int i){ dvN=bcache[i].n; for(int k=0;k<dvN;k++){ dvSec[k]=bcache[i].sec[k]; dvV[k]=bcache[i].v[k]; dvC[k]=bcache[i].c[k]; } }
void cacheStore(int stk,int hrs){           // copy current dv[] into a slot (reuse matching key, else ring)
  if(dvN<=0) return;
  int slot=-1; for(int i=0;i<NBCACHE;i++) if(bcache[i].stk==stk && bcache[i].hrs==hrs){ slot=i; break; }
  if(slot<0){ slot=bcacheHead; bcacheHead=(bcacheHead+1)%NBCACHE; }
  bcache[slot].stk=stk; bcache[slot].hrs=hrs; bcache[slot].ts=millis(); bcache[slot].n=dvN;
  for(int k=0;k<dvN;k++){ bcache[slot].sec[k]=dvSec[k]; bcache[slot].v[k]=dvV[k]; bcache[slot].c[k]=dvC[k]; }
}

// Copy netTask's staging values into the live set. Core 1 only. Returns true if it
// latched anything, so callers know whether to repaint. One copy on purpose: every
// new g* field has to be added here and nowhere else.
bool latchLive(){
  if(!dataReady) return false;
  portENTER_CRITICAL(&dataMux);
  for(int i=0;i<3;i++){ gV[i]=sV[i]; gPct[i]=sPct[i]; gCharging[i]=sCharging[i];
    gChargeStart[i]=sChargeStart[i]; gDrainPph[i]=sDrainPph[i]; gState[i]=sState[i];
    gCur[i]=sCur[i]; gAh[i]=sAh[i]; gWh[i]=sWh[i]; }
  dataReady=false;
  portEXIT_CRITICAL(&dataMux);
  haveData=true; return true;
}

// clear the chart card + stats strip region (below the range control), full width
void showDetailLoading(){
  panel(D_MG,D_CDY,SCRW-2*D_MG,D_CDH,12, C_CARD,C_LINE,C_BG);
  tft.setFreeFont(&UI16); tft.setTextColor(C_MUT,C_CARD); tft.setTextDatum(MC_DATUM);
  tft.drawString("Loading...",SCRW/2,D_CDY+D_CDH/2);
  drawDetailStats(true);
}
// paint dv[] over the body (called from loop when data arrives, or straight from cache) — no flash
void paintDetailData(){ drawDetailChart(); drawDetailStats(false); }
// show the current stacker/range. interactive (tap): instant from cache, else Loading + fetch.
// non-interactive (10-min auto-refresh): always fetch fresh in the background, keep the old chart.
void requestDetail(bool interactive){
  gDetFetchMs=millis();
  int stk=STK[gDetStk].id, hrs=gDetHours;
  if(interactive){
    int c=cacheFind(stk,hrs);
    if(c>=0){ cacheLoad(c); paintDetailData(); return; }  // cache hit -> instant, no network, no Loading
    showDetailLoading();
  }
  gDetReady=false; gDetReqStk=stk; gDetReqHours=hrs; gDetReq=true;
}
// instant frame: BACK, title, range buttons. Only the top band is cleared here; the body is cleared
// once by requestDetail (Loading) or paintDetailData (chart) -> one body repaint instead of two.
void drawDetailFrame(){
  const Stacker& s=STK[gDetStk];
  // the one wholesale clear in this view: it only runs on entering the graph or
  // on a theme flip, which lets the card, the strip and every value repaint locally
  tft.fillScreen(C_BG);
  panel(D_BKX,D_BKY,D_BKW,D_BKH,D_BKH/2, C_CARD,TH_PBD[3],C_BG);
  // a real left arrow (shaft + head) rather than a solid triangle, drawn with the
  // anti-aliased wide-line so the diagonals are not stair-stepped
  const float ax=D_BKX+D_BKPD, cy=D_BKY+D_BKH/2.0f;
  tft.drawWideLine(ax, cy, ax+D_BKAW, cy, 2.4f, TH_NUM[3], C_CARD);
  tft.drawWideLine(ax, cy, ax+7, cy-6.5f, 2.4f, TH_NUM[3], C_CARD);
  tft.drawWideLine(ax, cy, ax+7, cy+6.5f, 2.4f, TH_NUM[3], C_CARD);
  drawL("BACK", D_BKX+D_BKPD+D_BKAW+10, D_BKBL, &UI16, TH_NUM[3]);
  char ttl[36]; snprintf(ttl,sizeof(ttl),"%s  %dV",s.name,(int)s.nominal);
  tft.setFreeFont(&UI16); tft.setTextDatum(MR_DATUM); tft.setTextColor(C_TX);
  tft.drawString(ttl,SCRW-D_MG-2,D_BKY+D_BKH/2+1);
  drawRangeBtns();
}
bool inRect(int x,int y,int rx,int ry,int rw,int rh){ return x>=rx&&x<rx+rw&&y>=ry&&y<ry+rh; }
void openDetail(int i){ gView=1; gDetStk=i; gDetHours=12; drawDetailFrame(); requestDetail(true); }
void closeDetail(){
  gView=0;
  latchLive();
  tft.fillScreen(C_BG); drawHeaderPanel();
  for(int i=0;i<3;i++){ cSig[i][0]=0; cKey[i]=-9; lastFw[i]=-1; } lastClk[0]=0;
  redrawChanged(); drawClockLine(); cycleStart=millis(); gFill=0;
}
void handleTouch(){
  if(!haveTouchCal) return;
  uint16_t tx,ty;
  if(!tft.getTouch(&tx,&ty,300)){ gTouchDown=false; return; }   // 300 (was default 600): accept lighter presses
  if(gTouchDown) return; gTouchDown=true;
  if(gView==0){
    if(inRect(tx,ty,TB_X,TB_Y,TB_W,TB_H)){ toggleTheme(); return; }   // header: light/dark
    for(int i=0;i<3;i++) if(inRect(tx,ty,CX[i],CY,CW,CH)){ openDetail(i); return; }
  }
  else{
    if(inRect(tx,ty,D_BKX,D_BKY,D_BKW,D_BKH)){ closeDetail(); return; }
    for(int b=0;b<3;b++){ int bx=D_MG+3+b*D_SGW;
      if(inRect(tx,ty,bx,D_SEGY,D_SGW,D_SEGH)){ gDetHours=D_HRS[b]; drawRangeBtns(); requestDetail(true); return; } }
  }
}
void loadTouchCal(){
  bool have=false;
  prefs.begin("disp",false);
  if(prefs.getBytesLength("tcal")==sizeof(touchCal)){
    prefs.getBytes("tcal",touchCal,sizeof(touchCal)); tft.setTouch(touchCal); have=true; }
  prefs.end();
  // Hold a finger on the screen during power-on to force a fresh calibration.
  bool held=false; { uint16_t tx,ty; for(int i=0;i<6;i++){ if(tft.getTouch(&tx,&ty,200)){ held=true; break; } delay(40); } }
  if(have && !held){ haveTouchCal=true; return; }     // good stored cal and no hold -> keep it
  tft.fillScreen(C_BG); tft.setFreeFont(&UI16); tft.setTextColor(C_TX,C_BG); tft.setTextDatum(MC_DATUM);
  tft.drawString("Calibrate touch",SCRW/2,SCRH/2-28);
  tft.setFreeFont(&UI11); tft.setTextColor(C_MUT,C_BG);
  tft.drawString("tap each corner precisely - a stylus is best",SCRW/2,SCRH/2+2);
  if(held){ uint16_t tx,ty; tft.drawString("release to start",SCRW/2,SCRH/2+28);
    while(tft.getTouch(&tx,&ty,200)) delay(20); }       // wait for the boot-hold finger to lift
  delay(700);
  tft.calibrateTouch(touchCal,C_TX,C_BG,16);
  prefs.begin("disp",false); prefs.putBytes("tcal",touchCal,sizeof(touchCal)); prefs.end();
  haveTouchCal=true;
}

void netTask(void*){
  static float lV[3]; static int lPct[3]; static bool lCh[3]; static time_t lCs[3];
  static float lDr[3]; static int lSt[3]; static float lCur[3];
  static float lAh[3], lWh[3];
  for(int i=0;i<3;i++){ lV[i]=gV[i]; lPct[i]=gPct[i]; lCh[i]=gCharging[i]; lCs[i]=gChargeStart[i]; lDr[i]=gDrainPph[i]; lSt[i]=gState[i]; lCur[i]=gCur[i];
                        lAh[i]=gAh[i]; lWh[i]=gWh[i]; }
  uint32_t lastHome = millis()-FETCH_PERIOD_MS;   // unsigned math -> first home poll fires immediately
  for(;;){
    // detail-view data request from the display core — serve it right away so the tap feels instant.
    // Gated on !gDetReady: we won't rewrite dv[] until the display core has painted the previous result.
    if(gDetReq && !gDetReady){
      int st=gDetReqStk, hr=gDetReqHours;
      gDetReq=false;
      fetchBuckets(st,hr);                      // writes dv[]; takes netMutex internally
      gDetGotStk=st; gDetGotHours=hr;           // record what dv[] now holds (for cache + match check)
      gDetReady=true;                           // display core paints on its next loop pass
    }
    // periodic home-screen poll (unchanged cadence)
    uint32_t now=millis();
    if(now-lastHome>=FETCH_PERIOD_MS){
      lastHome=now;
      if(xSemaphoreTake(netMutex,0)==pdTRUE){
        bool any=false;
        for(int i=0;i<3;i++){ float v,c,slope;
          time_t ts=0;
          if(fetchSeries(STK[i],v,c,slope,ts)){ any=true; gSeen[i]=ts;
            applyReading(i,v,c,slope,&lV[i],&lPct[i],&lCh[i],&lCs[i],&lDr[i],&lSt[i],&lCur[i]); } }
        fetchCapacity(lAh,lWh);               // remaining Ah/Wh for all three, one call
        xSemaphoreGive(netMutex);
        if(any){
          portENTER_CRITICAL(&dataMux);
          for(int i=0;i<3;i++){ sV[i]=lV[i]; sPct[i]=lPct[i]; sCharging[i]=lCh[i]; sChargeStart[i]=lCs[i]; sDrainPph[i]=lDr[i]; sState[i]=lSt[i]; sCur[i]=lCur[i];
                                sAh[i]=lAh[i]; sWh[i]=lWh[i]; }
          dataReady=true;
          portEXIT_CRITICAL(&dataMux);
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(100));   // responsive poll: detail requests served within ~100ms
  }
}

/* -------------------------------- colors -----------------------------------
   Values are the dashboard's CSS custom properties, copied verbatim so the two
   screens stay one design. 24-bit here; the panel is RGB565, so color565()
   quantises exactly the way the browser's colours land on this display.

                    dark (:root)      light ([data-theme="light"])
     --bg           #0c1016           #eef1f5
     --surface      #151b24           #ffffff
     --surface-2    #1b2330           #f4f6f9
     --line         #28333f           #d9dfe7
     --fg           #eef2f7           #101722
     --muted        #8a97a8           #5a6676
     --accent       #38bdf8           #0284c7     voltage
     --viol         #a78bfa           #7c3aed     current
     --ok           #3fb950           #1a7f37     capacity / Charged
     --warn         #e3a008           #bf8700     energy   / Charge soon
     --crit         #f85149           #d1242f     Low battery
   --------------------------------------------------------------------------- */
struct Pal { uint32_t bg,surface,surface2,line,fg,muted,accent,viol,ok,warn,crit,okDim,warnDim,critDim,energy; };
const Pal PAL[2] = {
  // dark
  {0x0c1016,0x151b24,0x1b2330,0x28333f,0xeef2f7,0x8a97a8,
   0x38bdf8,0xb78dff,0x3fb950,0xe3a008,0xf85149,0x13351f,0x3a2d07,0x3d1512,
   0xfb923c},                                   // --energy: kWh only
  // light
  {0xeef1f5,0xffffff,0xf4f6f9,0xd9dfe7,0x101722,0x5a6676,
   0x0284c7,0x7c3aed,0x1a7f37,0xbf8700,0xd1242f,0xdcf3e2,0xf6edcf,0xfbe3e2,
   0xb95c00},                                   // orange that still holds 5.3:1 on white
};
static uint16_t rgb(uint32_t c){ return tft.color565((c>>16)&0xff,(c>>8)&0xff,c&0xff); }
// CSS color-mix(in srgb, <c> <pct>%, transparent) over <bg> — the panel has no
// alpha, so the blend the browser does at paint time is pre-computed here.
static uint16_t mixOn(uint32_t c,uint32_t bg,float a){
  uint8_t r=(uint8_t)lroundf(a*((c>>16)&0xff)+(1-a)*((bg>>16)&0xff));
  uint8_t g=(uint8_t)lroundf(a*((c>>8)&0xff) +(1-a)*((bg>>8)&0xff));
  uint8_t b=(uint8_t)lroundf(a*(c&0xff)      +(1-a)*(bg&0xff));
  return tft.color565(r,g,b);
}
void setColors(){
  const Pal& p = PAL[gTheme&1];
  C_BG    =rgb(p.bg);
  C_CARD  =rgb(p.surface);
  C_SURF2 =rgb(p.surface2);
  C_LINE  =rgb(p.line);
  C_TX    =rgb(p.fg);
  C_MUT   =rgb(p.muted);
  C_TRACK =rgb(p.surface2);               // .bar track = --surface-2
  C_HEAD  =rgb(p.surface);                // header panel sits on the card colour
  C_HEADTX=rgb(p.fg);
  C_BATT  =rgb(p.ok);                     // battery glyph in the header
  C_AMP   =rgb(p.viol);                   // ampere line — --viol

  const uint32_t st[4]  = {p.ok,p.warn,p.crit,p.accent};        // 0 ok 1 warn 2 crit 3 charging
  const uint32_t dim[4] = {p.okDim,p.warnDim,p.critDim,0};      // --*-dim; charging mixes below
  for(int k=0;k<4;k++){
    TH_NUM[k]=rgb(st[k]);
    TH_LAB[k]=TH_NUM[k];                                        // .pill color = --st-color
    TH_PBG[k]=(k==3)?mixOn(p.accent,p.surface,0.16f):rgb(dim[k]);
    TH_PBD[k]=mixOn(st[k],p.surface,0.40f);                     // border: --st-color 40%
    TH_CARDBG[k]=TH_PBG[k];                                     // detail-view charge band
  }
  // metric colours (.m-volt / .m-current / .m-cap / .m-energy) + their 55% dividers
  // kWh has its own yellow; --warn stays amber because it also means "Charge soon"
  const uint32_t met[4]={p.accent,p.viol,p.ok,p.energy};
  for(int k=0;k<4;k++){ C_MET[k]=rgb(met[k]); C_MDIV[k]=mixOn(met[k],p.surface,0.55f); }
  // chart furniture. Gridlines are mixed from --line, NOT --surface-2: on the
  // light theme surface-2 (#f4f6f9) all but vanishes against the card.
  C_GRID =mixOn(p.line,p.surface,0.85f);
  // the rule between the two panes is a section boundary, so it carries more
  // weight than --line: mixed from --muted it darkens on the light theme and
  // lightens on the dark one, gaining contrast against the card either way
  C_DIV  =mixOn(p.muted,p.surface,0.40f);
  // the sun used to borrow C_MET[3], so it changed colour whenever kWh did
  C_SUN  =rgb(p.warn);
  C_DASH =mixOn(p.muted,p.surface,0.45f);
  C_VFILL=mixOn(p.ok,p.surface,0.14f);
  C_AFILL=mixOn(p.viol,p.surface,0.14f);
}

/* ------------------------------ OTA ---------------------------------------- */
void centerMsg(const char* m,uint16_t col){
  tft.fillScreen(C_BG); tft.setFreeFont(&UI16); tft.setTextColor(col);
  tft.setTextDatum(MC_DATUM); tft.drawString(m,SCRW/2,SCRH/2);
}
// ---- OTA progress screen: title + filling bar + % ----
#define OTA_BW 360
#define OTA_BH 24
static int otaBX, otaBY, otaFw, otaPct;
uint32_t gOtaBackoffUntil=0;     // after a failed download, don't retry until this millis() (anti freeze-loop)
void otaBegin(){
  tft.fillScreen(C_BG);
  otaBX=(SCRW-OTA_BW)/2; otaBY=SCRH/2+22; otaFw=0; otaPct=-1;
  tft.setFreeFont(&UI16); tft.setTextColor(C_TX,C_BG); tft.setTextDatum(MC_DATUM);
  tft.drawString("Updating firmware", SCRW/2, SCRH/2-48);
  char r[24]; snprintf(r,sizeof(r),"WiFi %d dBm",(int)WiFi.RSSI());   // signal, to diagnose slow/stalled downloads
  tft.setFreeFont(&UI11); tft.setTextColor(C_MUT,C_BG); tft.drawString(r, SCRW/2, SCRH/2-18);
  tft.fillSmoothRoundRect(otaBX,otaBY,OTA_BW,OTA_BH,OTA_BH/2, C_TRACK,C_BG);   // empty track
}
void otaProgress(unsigned int cur,unsigned int total){
  int pct = total ? (int)((uint64_t)cur*100/total) : 0;
  if(pct<0)pct=0; if(pct>100)pct=100;
  if(pct==otaPct) return;                                           // only on change
  otaPct=pct;
  int fw = OTA_BW*pct/100; if(fw<OTA_BH && pct>0) fw=OTA_BH;
  if(fw>otaFw){ tft.fillSmoothRoundRect(otaBX,otaBY,fw,OTA_BH,OTA_BH/2, TH_NUM[3],C_TRACK); otaFw=fw; }  // grow blue
  char b[8]; snprintf(b,sizeof(b),"%d%%",pct);
  tft.setFreeFont(&Num34); tft.setTextColor(C_TX,C_BG); tft.setTextDatum(MC_DATUM);
  tft.fillRect(SCRW/2-60, otaBY+OTA_BH+6, 120, 42, C_BG);
  tft.drawString(b, SCRW/2, otaBY+OTA_BH+28);
}
void setupOTA(){
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.onStart([](){ otaBegin(); });
  ArduinoOTA.onProgress([](unsigned int p,unsigned int t){ otaProgress(p,t); });
  ArduinoOTA.onEnd([](){ centerMsg("Done",C_TX); });
  ArduinoOTA.onError([](ota_error_t e){ centerMsg("OTA failed",TFT_RED); });
  ArduinoOTA.begin();
  Serial.printf("OTA ready as \"%s\" @ %s\n",OTA_HOSTNAME,WiFi.localIP().toString().c_str());
}

/* ------------------------- credentials + pull-OTA -------------------------- */
void loadCreds(){
  prefs.begin("batmon", true);                 // read-only
  WIFI_SSID = prefs.getString("ssid","");
  WIFI_PASS = prefs.getString("pass","");
  SB_URL    = prefs.getString("sburl","");
  SB_KEY    = prefs.getString("sbkey","");
  prefs.end();
  Serial.printf("creds: ssid='%s' url set=%d\n", WIFI_SSID.c_str(), SB_URL.length()>0);
}
// repaint whatever view we were on (used after a failed OTA, which filled the screen)
void repaintCurrentView(){
  if(gView==1){ drawDetailFrame(); requestDetail(true); return; }
  tft.fillScreen(C_BG); drawHeaderPanel();
  for(int i=0;i<3;i++){ cSig[i][0]=0; cKey[i]=-9; lastFw[i]=-1; } lastClk[0]=0;
  redrawChanged(); drawClockLine(); cycleStart=millis(); gFill=0;
}
// Header button: flip light/dark, remember it, repaint. Every colour comes from
// setColors(), so nothing else has to know which theme is active.
void toggleTheme(){
  gTheme ^= 1;
  prefs.begin("disp",false); prefs.putUChar("theme",gTheme); prefs.end();
  setColors();
  repaintCurrentView();
}
// returns true if it showed the OTA progress screen (so the caller repaints the view afterwards)
bool otaCheck(){
  if(WiFi.status()!=WL_CONNECTED) return false;
  WiFiClientSecure vc; vc.setInsecure(); vc.setTimeout(10000);   // 10000: ms->10s read timeout; seconds->harmless no-op
  HTTPClient http; http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  String vurl = String("https://github.com/")+FW_REPO+"/releases/latest/download/version.txt";
  if(!http.begin(vc, vurl)) return false;
  int code=http.GET(); long remote=-1;
  if(code==200) remote = http.getString().toInt();
  http.end();
  Serial.printf("OTA check: local=%d remote=%ld rssi=%d\n", FW_VERSION, remote, (int)WiFi.RSSI());
  if(remote <= FW_VERSION) return false;        // already up to date
  otaBegin();                                   // newer build -> show progress screen
  WiFiClientSecure uc; uc.setInsecure(); uc.setTimeout(20000); // abort a stalled read (~20s if ms; harmless if seconds)
  httpUpdate.onProgress(otaProgress);           // bar fills as the .bin downloads
  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  String burl = String("https://github.com/")+FW_REPO+"/releases/latest/download/firmware.bin";
  t_httpUpdate_return r = httpUpdate.update(uc, burl);   // reboots on success
  if(r==HTTP_UPDATE_FAILED){ Serial.printf("OTA fail %d: %s\n", httpUpdate.getLastError(), httpUpdate.getLastErrorString().c_str());
    gOtaBackoffUntil=millis()+1800000UL;         // 30-min backoff: a failing download won't re-freeze every minute
    centerMsg("OTA failed", TFT_RED); delay(1500); }
  return true;
}

/* ------------------------------ setup/loop --------------------------------- */
void setup(){
  Serial.begin(115200);
  pinMode(TFT_BL_PIN,OUTPUT); digitalWrite(TFT_BL_PIN,HIGH);
  tft.init(); tft.setRotation(1);
  prefs.begin("disp",true); gTheme=prefs.getUChar("theme",0); prefs.end();  // remembered light/dark
  setColors();
  loadTouchCal();                            // XPT2046: load stored calibration, or run it once
  centerMsg("connecting...",C_MUT);

  loadCreds();
  WiFi.mode(WIFI_STA); WiFi.begin(WIFI_SSID.c_str(),WIFI_PASS.c_str());
  uint32_t t0=millis();
  while(WiFi.status()!=WL_CONNECTED && millis()-t0<20000){ delay(300); Serial.print("."); }
  Serial.println(WiFi.status()==WL_CONNECTED?"\nWiFi ok":"\nWiFi failed");

  configTzTime(TZ_INFO,"pool.ntp.org","time.nist.gov");
  setupOTA();

  tft.fillScreen(C_BG); drawHeaderPanel();   // one full paint; afterwards only deltas
  poll();                                    // fetch + draw all cards (cSig empty)
  drawClockLine();
  cycleStart=millis();
  if(otaCheck()) repaintCurrentView();       // self-update check on boot (still on core 1)

  // Start the background network task on core 0. From here the Supabase fetch
  // runs off-core, so the animation and clock on core 1 never stall for it.
  netMutex = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(netTask, "net", 10240, nullptr, 1, nullptr, 0);
}

// The charging bar fills over FILL_RISE, then holds full until the cycle ends
// (FILL_MS). Fetching no longer happens here — the background task (core 0) does
// it; loop() only LATCHES the newest values at each cycle boundary, so the fill
// animation and the clock never stutter.
#define FILL_MS    7200      // full animation cycle
#define FILL_RISE  6200      // time to reach 100% (then holds full until cycle end)
void loop(){
  ArduinoOTA.handle();
  handleTouch();
  uint32_t now=millis();
  if(gView==1){                                    // detail view: async fetch on core 0, paint here
    if(latchLive()) drawDetailStats(false);                     // keep V/A/Ah/kWh live while the graph is open
    if(gDetReady){                                         // data arrived on core 0 (no freeze, BACK stayed live)
      cacheStore(gDetGotStk,gDetGotHours);                 // keep it for instant reopen
      if(gDetGotStk==STK[gDetStk].id && gDetGotHours==gDetHours) paintDetailData();  // still the viewed one -> paint
      gDetReady=false;
    }
    if(now-gDetFetchMs>=600000) requestDetail(false);      // silent 10-min refresh: old chart stays until new data
    static uint32_t lastOtaD=0;
    if(now-lastOtaD>=FW_CHECK_MS && (int32_t)(now-gOtaBackoffUntil)>=0){ lastOtaD=now;
      if(netMutex && xSemaphoreTake(netMutex,0)==pdTRUE){ bool drew=otaCheck(); xSemaphoreGive(netMutex); if(drew) repaintCurrentView(); } }
    return;
  }
  uint32_t el=now-cycleStart;
  if(el>=FILL_MS){                                   // cycle boundary: bar full
    gFill=1.0; for(int i=0;i<3;i++) if(gCharging[i]) drawBar(i);
    if(latchLive()) redrawChanged();                 // latch values fetched during this cycle
    cycleStart=millis();
  } else if(now-lastAnim>=60){                        // ~16fps smooth fill
    lastAnim=now; gFill=(el>=FILL_RISE)?1.0:(float)el/FILL_RISE;
    for(int i=0;i<3;i++) if(gCharging[i]) drawBar(i);
  }
  if(now-lastSec>=1000){ lastSec=now; drawClockLine(); redrawChanged(); }
  static uint32_t lastOta=0;
  if(now-lastOta>=FW_CHECK_MS && (int32_t)(now-gOtaBackoffUntil)>=0){ lastOta=now;
    // OTA also uses TLS; take netMutex without blocking so two TLS sessions never
    // run at once. If the fetch task holds it, skip and retry on the next check.
    if(netMutex && xSemaphoreTake(netMutex,0)==pdTRUE){ bool drew=otaCheck(); xSemaphoreGive(netMutex); if(drew) repaintCurrentView(); }
  }
}
