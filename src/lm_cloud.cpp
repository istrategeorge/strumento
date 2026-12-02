#include "lm_cloud.h"
#include "ota.h"
#include "lm_crypto.h"
#include "storage.h"
#include "config.h"
#include "lm_ca.h"
#include "lm_ble.h"

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <sys/time.h>
#include <esp_sntp.h>
#include <M5Unified.h>        // M5.Rtc — keep the hardware clock in sync

namespace lmcloud {

static State                 g_state;
static std::function<void()> g_cb;
static WebSocketsClient      g_ws;
static String                g_access, g_refresh;
static time_t                g_tokenExpiry = 0;
static bool                  g_registered  = false;
static bool                  g_wsSubscribed = false;
static String                g_wsHdr;             // keep alive while WS holds the c_str
static uint32_t              g_nextPoll = 0, g_nextSlowPoll = 0,
                             g_nextWifiTry = 0, g_nextWsTry = 0,
                             g_nextAuthTry = 0;
static uint32_t              g_wifiBeganAt = 0, g_wifiUpAt = 0;   // non-blocking WiFi
static bool                  g_rtcWritten  = false;               // RTC set from NTP once
static bool                  g_timeSynced  = false;               // SNTP completed (latched)

// cross-task command queue (UI → cloud task)
enum class Cmd : uint8_t { None, Power, Steam, SteamLevel, CoffeeTemp, PreMode,
                           PreBrewTimes, SmartStandby, Backflush, Reconnect,
                           AcceptPolicy, _Count };
struct QItem { Cmd c; float f, f2; bool b; };
static QueueHandle_t g_q;
static volatile bool g_wantReconnect = false;

// g_state is read by UI (core 1) and mutated by cloud (core 0). Guard every
// mutation; UI takes the lock for the duration of one render frame.
static SemaphoreHandle_t g_stateMtx;
struct StateLock {
  StateLock()  { if (g_stateMtx) xSemaphoreTakeRecursive(g_stateMtx, portMAX_DELAY); }
  ~StateLock() { if (g_stateMtx) xSemaphoreGiveRecursive(g_stateMtx); }
};
const State& state() { return g_state; }
void lockState()   { if (g_stateMtx) xSemaphoreTakeRecursive(g_stateMtx, portMAX_DELAY); }
void unlockState() { if (g_stateMtx) xSemaphoreGiveRecursive(g_stateMtx); }
void onChange(std::function<void()> cb) { g_cb = std::move(cb); }
static void changed() { g_state.lastUpdateMs = millis(); if (g_cb) g_cb(); }

// ── helpers ──────────────────────────────────────────────────────────────────
static void setNet(Net n, const String& msg = "") {
  if (g_state.net != n || g_state.netMsg != msg) { g_state.net = n; g_state.netMsg = msg; changed(); }
}

static MachineStatus parseMachine(const char* s) {
  if (!s) return MachineStatus::Unknown;
  if (!strcmp(s,"Brewing"))   return MachineStatus::Brewing;
  if (!strcmp(s,"PoweredOn")) return MachineStatus::PoweredOn;
  if (!strcmp(s,"StandBy"))   return MachineStatus::StandBy;
  if (!strcmp(s,"Off"))       return MachineStatus::Off;
  return MachineStatus::Unknown;
}
static BoilerStatus parseBoiler(const char* s) {
  if (!s) return BoilerStatus::Unknown;
  if (!strcmp(s,"Ready"))     return BoilerStatus::Ready;
  if (!strcmp(s,"HeatingUp")) return BoilerStatus::HeatingUp;
  if (!strcmp(s,"StandBy"))   return BoilerStatus::StandBy;
  if (!strcmp(s,"NoWater"))   return BoilerStatus::NoWater;
  if (!strcmp(s,"Off"))       return BoilerStatus::Off;
  return BoilerStatus::Unknown;
}
static PreMode parsePreMode(const char* s) {
  if (!s) return PreMode::Disabled;
  if (!strcmp(s,"PreBrewing"))  return PreMode::PreBrewing;
  if (!strcmp(s,"PreInfusion")) return PreMode::PreInfusion;
  return PreMode::Disabled;
}
static const char* preModeStr(PreMode m) {
  switch (m) { case PreMode::PreBrewing:  return "PreBrewing";
               case PreMode::PreInfusion: return "PreInfusion";
               default:                   return "Disabled"; }
}
static BackflushStatus parseBackflush(const char* s) {
  if (!s) return BackflushStatus::Off;
  if (!strcmp(s,"Requested")) return BackflushStatus::Requested;
  if (!strcmp(s,"Cleaning"))  return BackflushStatus::Cleaning;
  return BackflushStatus::Off;
}
// Next fast REST poll while Arming — WS pushes can be late or missing, and the
// user must not be told to move the paddle until the machine is really armed.
static uint32_t g_bfNextConfirmPoll = 0;
// Set when the local arm-window expiry fires, so a stale dashboard frame still
// reporting "Requested" can't re-arm the countdown in a loop. Cleared by a
// fresh user arm (UI thread, 32-bit atomic).
static volatile uint32_t g_bfReqIgnoreUntil = 0;
// One forced dashboard poll after a local expiry — WS pushes are exactly what
// went missing, so resync over REST even while subscribed.
static volatile bool g_bfResync = false;

// Single writer for the backflush pair: stamp the phase clock on transitions,
// clear it when idle. Call under StateLock.
static void bfSet(BackflushStatus bs) {
  if (bs != g_state.backflush)
    g_state.bfPhaseAtMs = (bs == BackflushStatus::Off) ? 0 : millis();
  g_state.backflush = bs;
}

static bool pending(Cmd c);   // fwd — defined in debounce section

// Bluetooth shot counter (lm_ble). While the link is live it owns brewing
// start/stop: cloud frames lag by seconds and would otherwise re-enter or
// stretch a shot that BLE already ended.
static volatile bool g_bleLive    = false;
static bool          g_bleBrewing = false;     // under StateLock
static volatile bool g_forcePoll  = false;     // one REST dashboard refresh asap

static int64_t nowEpochMs() {
  struct timeval tv; gettimeofday(&tv, nullptr);
  return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void applyWidgets(JsonArrayConst widgets) {
  for (JsonObjectConst w : widgets) {
    const char* code = w["code"] | "";
    JsonObjectConst o = w["output"];
    if (!strcmp(code, "CMMachineStatus")) {
      MachineStatus m = parseMachine(o["status"] | "");
      if (g_bleLive) {
        // power/standby still come from the cloud; brewing only from BLE
        if (m == MachineStatus::Brewing)                       m = MachineStatus::PoweredOn;
        if (g_bleBrewing && m == MachineStatus::PoweredOn)     m = MachineStatus::Brewing;
      } else {
        g_state.brewingStartMs = o["brewingStartTime"].isNull() ? 0
                                 : (int64_t)(o["brewingStartTime"].as<double>());
      }
      g_state.machine = m;
      JsonObjectConst lc = o["lastCoffee"];
      if (!lc.isNull()) {
        g_state.lastShotSec  = lc["extractionSeconds"] | g_state.lastShotSec;
        if (!g_bleLive) g_state.lastBrewSec = g_state.lastShotSec;   // BLE sets its own
        g_state.lastShotAtMs = lc["time"].isNull() ? g_state.lastShotAtMs
                               : (int64_t)(lc["time"].as<double>());
      }
      JsonObjectConst ns = o["nextStatus"];
      g_state.nextStandbyMs = (!ns.isNull() && !ns["startTime"].isNull())
                              ? (uint64_t)(ns["startTime"].as<double>()) : 0;
    } else if (!strcmp(code, "CMCoffeeBoiler")) {
      g_state.coffeeStatus   = parseBoiler(o["status"] | "");
      if (!pending(Cmd::CoffeeTemp))
        g_state.coffeeTarget = o["targetTemperature"]     | g_state.coffeeTarget;
      g_state.coffeeTempMin  = o["targetTemperatureMin"]  | g_state.coffeeTempMin;
      g_state.coffeeTempMax  = o["targetTemperatureMax"]  | g_state.coffeeTempMax;
      g_state.coffeeTempStep = o["targetTemperatureStep"] | g_state.coffeeTempStep;
    } else if (!strcmp(code, "CMSteamBoilerTemperature")) {
      g_state.steamStatus        = parseBoiler(o["status"] | "");
      g_state.steamEnabled       = o["enabled"] | g_state.steamEnabled;
      g_state.steamTempSupported = o["targetTemperatureSupported"] | g_state.steamTempSupported;
      g_state.steamTarget        = o["targetTemperature"] | g_state.steamTarget;
    } else if (!strcmp(code, "CMSteamBoilerLevel")) {
      g_state.steamStatus         = parseBoiler(o["status"] | "");
      g_state.steamEnabled        = o["enabled"] | g_state.steamEnabled;
      g_state.steamLevelSupported = true;
      const char* lv = o["targetLevel"] | "";
      if (!pending(Cmd::SteamLevel) &&
          !strncmp(lv,"Level",5) && lv[5]>='1' && lv[5]<='3') g_state.steamLevel = lv[5]-'0';
    } else if (!strcmp(code, "CMBackFlush")) {
      if (!o["lastCleaningStartTime"].isNull())
        g_state.lastCleanMs = (int64_t)(o["lastCleaningStartTime"].as<double>());
      BackflushStatus bs = parseBackflush(o["status"] | "Off");
      // While Arming, "Off" just means the command hasn't reached the machine
      // yet (loop() times Arming out). Don't let a stale "Requested" re-arm
      // right after a local expiry either.
      if (!(bs == BackflushStatus::Off &&
            g_state.backflush == BackflushStatus::Arming) &&
          !(bs == BackflushStatus::Requested && g_bfReqIgnoreUntil &&
            (int32_t)(millis() - g_bfReqIgnoreUntil) < 0))
        bfSet(bs);
    } else if (!strcmp(code, "CMPreBrewing")) {
      if (!pending(Cmd::PreMode))
        g_state.preMode = parsePreMode(o["mode"] | "Disabled");
      g_state.preBrewOn = (g_state.preMode != PreMode::Disabled);
      JsonArrayConst am = o["availableModes"];
      if (!am.isNull()) g_state.preModesAvail = 0;      // only reset if key present
      for (JsonVariantConst v : am) {
        const char* ms = v | "";
        if (!strcmp(ms,"PreBrewing"))  g_state.preModesAvail |= 1;
        if (!strcmp(ms,"PreInfusion")) g_state.preModesAvail |= 2;
      }
      // times: prefer the array keyed by the active mode, else whichever exists
      const char* key = (g_state.preMode==PreMode::PreInfusion) ? "PreInfusion" : "PreBrewing";
      JsonArrayConst t = o["times"][key];
      if (t.isNull()) t = o["times"]["PreBrewing"];
      if (t.isNull()) t = o["times"]["PreInfusion"];
      if (!t.isNull() && t.size() > 0 && !pending(Cmd::PreBrewTimes)) {
        g_state.preBrewIn    = t[0]["seconds"]["In"]  | g_state.preBrewIn;
        g_state.preBrewOut   = t[0]["seconds"]["Out"] | g_state.preBrewOut;
        g_state.preDoseIndex = t[0]["doseIndex"] | g_state.preDoseIndex.c_str();
      }
    }
  }
}

static void applyDashboard(JsonDocument& doc) {
  StateLock _l;
  auto prevM = g_state.machine;
  g_state.modelName = doc["modelName"] | g_state.modelName;
  g_state.serial    = doc["serialNumber"] | g_state.serial;
  if (!doc["widgets"].isNull()) applyWidgets(doc["widgets"].as<JsonArrayConst>());
  if (g_state.machine != prevM)
    Serial.printf("[lm] machine %d -> %d (brewStart=%lld)\n",
                  (int)prevM, (int)g_state.machine, (long long)g_state.brewingStartMs);
  changed();
}

// ── REST ─────────────────────────────────────────────────────────────────────
static int httpJson(const char* method, const String& path, const String& body,
                    JsonDocument* out, bool auth) {
  WiFiClientSecure tls; tls.setCACert(LM_ROOT_CA);      // LM rotates certs; pinning is brittle
  HTTPClient http; http.setReuse(false); http.setTimeout(12000);
  String url = String(cfg::LM_API) + path;
  if (!http.begin(tls, url)) return -1;
  tls.setHandshakeTimeout(12);
  auto h = lmcrypto::sign();
  http.addHeader("X-App-Installation-Id", h.instId);
  http.addHeader("X-Timestamp",           h.timestamp);
  http.addHeader("X-Nonce",               h.nonce);
  http.addHeader("X-Request-Signature",   h.signature);
  if (auth) http.addHeader("Authorization", "Bearer " + g_access);
  http.addHeader("Content-Type", "application/json");
  int code = body.isEmpty() ? http.sendRequest(method)
                            : http.sendRequest(method, (uint8_t*)body.c_str(), body.length());
  if (code < 0) {
    char tlsErr[96] = "";
    tls.lastError(tlsErr, sizeof tlsErr);
    Serial.printf("[lm] %s %s failed: %s | tls: %s | wifi rssi %d | heap %u, largest block %u\n",
                  method, path.c_str(), http.errorToString(code).c_str(), tlsErr,
                  WiFi.RSSI(), ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  }
  if (out && code > 0 && code < 400) {
    String payload = http.getString();
    auto err = deserializeJson(*out, payload);
    if (err) Serial.printf("[lm] json err %s (%u bytes)\n", err.c_str(), payload.length());
  } else if (code >= 400) {
    String err = http.getString();
    Serial.printf("[lm] %s %s -> %d %s\n", method, path.c_str(), code,
                  err.substring(0,200).c_str());
    // LM gates the REST API behind a (re)accepted privacy policy. WS pushes
    // still flow, so without this the device looks half-connected: no temp or
    // counters until a shot triggers a push.
    if (code == 403 && err.indexOf("USER_MUST_ACCEPT_POLICY") >= 0 &&
        !g_state.policyBlocked) {
      Serial.println("[lm] policy acceptance required — accept it in the La Marzocco app");
      StateLock _l; g_state.policyBlocked = true; changed();
    }
  }
  if (auth && code == 200 && !strcmp(method, "GET") && g_state.policyBlocked) {
    StateLock _l; g_state.policyBlocked = false; changed();
  }
  http.end();
  return code;
}

static bool registerInstall() {
  WiFiClientSecure tls; tls.setCACert(LM_ROOT_CA);
  HTTPClient http; http.setTimeout(12000);
  if (!http.begin(tls, String(cfg::LM_API) + "/auth/init")) return false;
  http.addHeader("X-App-Installation-Id", lmcrypto::installationId());
  http.addHeader("X-Request-Proof",       lmcrypto::initProof());
  http.addHeader("Content-Type", "application/json");
  String body = String("{\"pk\":\"") + lmcrypto::publicKeyB64() + "\"}";
  int code = http.POST(body);
  Serial.printf("[lm] /auth/init -> %d\n", code);
  http.end();
  return code >= 200 && code < 300;
}

static bool signIn() {
  JsonDocument body, resp;
  body["username"] = settings.lmUser;
  body["password"] = settings.lmPass;
  String s; serializeJson(body, s);
  int code = httpJson("POST", "/auth/signin", s, &resp, false);
  Serial.printf("[lm] /auth/signin -> %d\n", code);
  if (code != 200) { setNet(Net::WifiUp, "auth " + String(code)); return false; }
  g_access  = resp["accessToken"]  | "";
  g_refresh = resp["refreshToken"] | "";
  g_tokenExpiry = time(nullptr) + 50*60;   // tokens are ~1h; refresh at 50m
  return !g_access.isEmpty();
}

static bool refreshTok() {
  JsonDocument body, resp;
  body["username"]     = settings.lmUser;
  body["refreshToken"] = g_refresh;
  String s; serializeJson(body, s);
  int code = httpJson("POST", "/auth/refreshtoken", s, &resp, false);
  if (code != 200) return signIn();
  g_access  = resp["accessToken"]  | g_access;
  g_refresh = resp["refreshToken"] | g_refresh;
  g_tokenExpiry = time(nullptr) + 50*60;
  return true;
}

// False until a REST dashboard fetch succeeds. While false we keep polling
// every POLL_DASHBOARD_MS even with the WS live — WS only pushes on change, so
// a failed initial fetch would otherwise leave the screen empty until a shot.
static bool g_dashOk = false;

static void pollDashboard() {
  JsonDocument resp;
  int code = httpJson("GET", "/things/" + settings.lmSerial + "/dashboard", "", &resp, true);
  Serial.printf("[lm] /dashboard -> %d (heap=%u)\n", code, ESP.getFreeHeap());
  g_dashOk = (code == 200);
  if (g_dashOk) applyDashboard(resp);
}

// GET /things: auto-discovers the serial on first run, and hands the machine's
// Bluetooth key (bleAuthToken) to the BLE shot-counter client.
static void fetchThings() {
  JsonDocument resp;
  int code = httpJson("GET", "/things", "", &resp, true);
  Serial.printf("[lm] /things -> %d\n", code);
  if (code != 200) return;
  JsonArrayConst arr = resp.as<JsonArrayConst>();
  if (arr.isNull() || arr.size() == 0) return;
  if (settings.lmSerial.isEmpty()) {
    const char* sn = arr[0]["serialNumber"] | "";
    if (!*sn) return;
    settings.lmSerial = sn; settings.save();
    { StateLock _l; g_state.serial = sn; }
    Serial.printf("[lm] auto-discovered serial %s\n", sn);
  }
  for (JsonObjectConst t : arr) {
    if (settings.lmSerial != (t["serialNumber"] | "")) continue;
    const char* tok = t["bleAuthToken"] | "";
    Serial.printf("[lm] bluetooth key %s\n", *tok ? "received" : "missing");
    if (*tok) {
      lmble::setTarget(settings.lmSerial, tok);
      if (settings.bleToken != tok) { settings.bleToken = tok; settings.save(); }   // for offline boots
    }
    break;
  }
}

static uint8_t dayBit(const char* d) {
  static const char* D[] = {"Monday","Tuesday","Wednesday","Thursday",
                            "Friday","Saturday","Sunday"};
  for (int i=0;i<7;++i) if (!strcmp(d,D[i])) return 1<<i;
  return 0;
}

// Returns false if any of the reads failed, so the caller can retry sooner.
static bool pollSlowState() {
  String base = "/things/" + settings.lmSerial;
  // Fetch into locals first; lock only around the swap into g_state.
  std::vector<WakeSched> sched; std::vector<Firmware> fws;
  bool gotSched=false, gotFw=false, gotStats=false;
  { JsonDocument r;
    if (httpJson("GET", base+"/scheduling", "", &r, true) == 200) {
      StateLock _l;
      JsonObjectConst sb = r["smartStandBy"];
      if (!sb.isNull() && !pending(Cmd::SmartStandby)) {
        g_state.sbEnabled   = sb["enabled"] | g_state.sbEnabled;
        g_state.sbMinutes   = sb["minutes"] | g_state.sbMinutes;
        const char* a = sb["after"] | "LastBrewing";
        g_state.sbAfterBrew = !strcmp(a, "LastBrewing");
      }
      for (JsonObjectConst s : r["smartWakeUpSleep"]["schedules"].as<JsonArrayConst>()) {
        WakeSched w;
        w.id      = s["id"] | "";
        w.enabled = s["enabled"] | false;
        w.steam   = s["steamBoiler"] | false;
        w.onMin   = s["onTimeMinutes"]  | 0;
        w.offMin  = s["offTimeMinutes"] | 0;
        for (JsonVariantConst d : s["days"].as<JsonArrayConst>())
          w.dayMask |= dayBit(d | "");
        sched.push_back(std::move(w));
      }
      gotSched=true;
    }
  }
  { JsonDocument r;
    if (httpJson("GET", base+"/settings", "", &r, true) == 200) {
      StateLock _l;
      g_state.plumbedIn = r["isPlumbedIn"] | g_state.plumbedIn;
      g_state.wifiRssi  = r["wifiRssi"]    | g_state.wifiRssi;
      for (JsonObjectConst f : r["actualFirmwares"].as<JsonArrayConst>())
        fws.push_back({ f["type"]|"", f["buildVersion"]|"", f["status"]|"" });
      gotFw=true;
    }
  }
  { JsonDocument r;
    if (httpJson("GET", base+"/stats/COFFEE_AND_FLUSH_COUNTER/1", "", &r, true) == 200) {
      StateLock _l;
      JsonObjectConst o = r["output"];
      g_state.totalCoffee = o["totalCoffee"] | g_state.totalCoffee;
      g_state.totalFlush  = o["totalFlush"]  | g_state.totalFlush;
      gotStats=true;
    }
  }
  { StateLock _l;
    if (gotSched) g_state.schedules = std::move(sched);
    if (gotFw)    g_state.firmwares = std::move(fws);
  }
  Serial.printf("[lm] slow poll: sched=%u fw=%u coffee=%d\n",
                g_state.schedules.size(), g_state.firmwares.size(), g_state.totalCoffee);
  changed();
  return gotSched && gotFw && gotStats;
}

static bool sendCommand(const char* cmd, JsonDocument& body) {
  String s; serializeJson(body, s);
  int code = httpJson("POST", "/things/" + settings.lmSerial + "/command/" + cmd, s, nullptr, true);
  return code >= 200 && code < 300;
}

// ── public commands (UI thread → optimistic state + enqueue; cloud confirms) ─
static void enq(Cmd c, bool b=false, float f=0, float f2=0){
  QItem i{c,f,f2,b}; if(g_q) xQueueSend(g_q,&i,0);
}
// Debounced enqueue: rapid stepper taps coalesce; the cloud only sees the
// final value once taps stop for DEBOUNCE_MS. One pending slot per Cmd kind.
static constexpr uint32_t DEBOUNCE_MS = 600;
static constexpr int      PEND_N      = (int)Cmd::_Count;
static QItem    g_pend   [PEND_N];
static uint32_t g_pendDue[PEND_N] = {0};
static void enqDebounced(Cmd c, bool b=false, float f=0, float f2=0){
  int k=(int)c; if(k<0||k>=PEND_N) return;
  g_pend[k]={c,f,f2,b}; g_pendDue[k]=millis()+DEBOUNCE_MS;
}
static bool pending(Cmd c){ return g_pendDue[(int)c]!=0; }
static void flushDebounced(){
  uint32_t now=millis();
  for(int k=0;k<PEND_N;++k)
    if(g_pendDue[k] && now>=g_pendDue[k]){
      g_pendDue[k]=0; if(g_q) xQueueSend(g_q,&g_pend[k],0);
    }
}
bool setPower(bool on) {
  StateLock _l;
  g_state.machine = on?MachineStatus::PoweredOn:MachineStatus::StandBy;
  if(on && g_state.coffeeStatus==BoilerStatus::Off) g_state.coffeeStatus=BoilerStatus::HeatingUp;
  changed(); enq(Cmd::Power,on); return true;
}
bool setSteam(bool on) {
  g_state.steamEnabled=on;
  g_state.steamStatus=on?BoilerStatus::HeatingUp:BoilerStatus::Off;
  changed(); enq(Cmd::Steam,on); return true;
}
bool setCoffeeTemp(float c) {
  g_state.coffeeTarget=roundf(c*10)/10; changed();
  enqDebounced(Cmd::CoffeeTemp,0,c); return true;
}
bool setSteamLevel(uint8_t lvl) {
  lvl = constrain(lvl,(uint8_t)1,(uint8_t)3);
  g_state.steamLevel=lvl; changed();
  enqDebounced(Cmd::SteamLevel,false,(float)lvl); return true;
}
bool setPreMode(PreMode m) {
  g_state.preMode=m; g_state.preBrewOn=(m!=PreMode::Disabled);
  changed(); enq(Cmd::PreMode,false,(float)(uint8_t)m); return true;
}
bool setPreBrew(bool on) {
  return setPreMode(on?PreMode::PreBrewing:PreMode::Disabled);
}
bool setPreBrewTimes(float in,float out){
  in =constrain(roundf(in *10)/10, 1.f,9.f);
  out=constrain(roundf(out*10)/10, 1.f,9.f);
  g_state.preBrewIn=in; g_state.preBrewOut=out; changed();
  enqDebounced(Cmd::PreBrewTimes,false,in,out); return true;
}
bool setSmartStandby(bool en,int min,bool afterBrew){
  min = constrain(min,5,120);
  g_state.sbEnabled=en; g_state.sbMinutes=min; g_state.sbAfterBrew=afterBrew;
  changed(); enqDebounced(Cmd::SmartStandby,en,(float)min,afterBrew?1.f:0.f); return true;
}
bool startBackflush() {
  // Not optimistic "Requested": the machine only runs the pulsed clean if the
  // paddle is lifted *after* it's armed. Showing MOVE PADDLE on tap had people
  // lift it before the command landed, which just pulls a normal shot.
  { StateLock _l; bfSet(BackflushStatus::Arming); }
  g_bfReqIgnoreUntil = 0;            // fresh arm — accept cloud confirms again
  changed(); enq(Cmd::Backflush); return true;
}
void acceptPolicy() {
  { StateLock _l; g_state.policyAccept = State::PolicyAccept::Sending; }
  changed(); enq(Cmd::AcceptPolicy);
}
void reconnect()            { g_wantReconnect = true; }

// ── BLE shot counter → state (called from the lm_ble task) ─────────────────
void bleLink(bool live) {
  StateLock _l;
  g_bleLive = live;
  if (!live) g_state.coffeeTempLive = 0;  // only trust it while the link is up
  if (!live && g_bleBrewing) {
    // lost the link mid-shot: hand back to the cloud and resync now
    g_bleBrewing = false;
    g_state.brewingStartMs = 0;
    if (g_state.machine == MachineStatus::Brewing) g_state.machine = MachineStatus::PoweredOn;
    g_forcePoll = true;
  }
  changed();
}
// Without the cloud nobody reports boiler status words — derive READY /
// HEATING from the live temperature. Call under StateLock.
static void deriveCoffeeStatus() {
  if (g_state.net >= Net::AuthOk) return;          // cloud's own status wins
  if (g_state.machine == MachineStatus::StandBy) { g_state.coffeeStatus = BoilerStatus::StandBy; return; }
  if (g_state.coffeeTempLive > 0 && g_state.coffeeTarget > 0)
    g_state.coffeeStatus = (g_state.coffeeTempLive >= g_state.coffeeTarget - 1.5f)
                           ? BoilerStatus::Ready : BoilerStatus::HeatingUp;
}
void bleCoffeeTemp(float c) {
  StateLock _l;
  if (g_bleLive && c > 0) { g_state.coffeeTempLive = c; deriveCoffeeStatus(); changed(); }
}
void bleMachineMode(const char* mode) {
  StateLock _l;
  if (!strcmp(mode, "StandBy")) {
    g_state.machine = MachineStatus::StandBy;
  } else if (!strcmp(mode, "BrewingMode") || !strcmp(mode, "EcoMode")) {
    if (g_state.machine != MachineStatus::Brewing) g_state.machine = MachineStatus::PoweredOn;
  } else return;
  deriveCoffeeStatus();
  changed();
}
void bleBoilers(float target, float current, int steam) {
  StateLock _l;
  if (target > 0 && !pending(Cmd::CoffeeTemp)) g_state.coffeeTarget = target;
  if (current > 0) g_state.coffeeTempLive = current;
  if (steam >= 0) {
    g_state.steamEnabled = steam;
    if (g_state.net < Net::AuthOk)
      g_state.steamStatus = steam ? BoilerStatus::Ready : BoilerStatus::Off;
  }
  deriveCoffeeStatus();
  changed();
}
void bleBrewUpdate(float sec, bool backflush) {
  if (backflush) return;                  // cleaning pulses aren't shots
  StateLock _l;
  // The machine's own timer: start = now − elapsed. Keep the earliest
  // estimate — later ones only carry more radio/queue latency.
  int64_t start = nowEpochMs() - (int64_t)(sec * 1000.f);
  bool first = !g_bleBrewing;
  if (first || start < g_state.brewingStartMs) g_state.brewingStartMs = start;
  g_bleBrewing    = true;
  g_state.machine = MachineStatus::Brewing;
  if (first) Serial.printf("[ble] brewing (machine timer %.2fs)\n", sec);
  changed();
}
void bleBrewStop(float sec, bool flush) {
  StateLock _l;
  if (!g_bleBrewing && g_state.machine != MachineStatus::Brewing) return;
  g_bleBrewing           = false;
  g_state.brewingStartMs = 0;
  g_state.lastBrewSec    = sec;           // the machine's exact time — UI freezes on it
  if (!flush) {                           // a rinse isn't "the last shot"
    g_state.lastShotSec  = sec;
    g_state.lastShotAtMs = nowEpochMs();
  }
  if (g_state.machine == MachineStatus::Brewing) g_state.machine = MachineStatus::PoweredOn;
  changed();
}
void uiTick()               { flushDebounced(); }

// Same command over the direct Bluetooth link — no cloud round trip. False
// (link down, timeout, machine refused) means: fall back to the cloud.
static bool viaBle(const char* json) {
  if (!lmble::live()) return false;
  uint32_t t0 = millis();
  bool ok = lmble::command(json);
  Serial.printf("[ble] cmd %s -> %s (%u ms)\n", json, ok ? "ok" : "FAILED, using cloud",
                (unsigned)(millis() - t0));
  return ok;
}

// The Bluetooth form of a command, if the machine accepts it over BLE
// (power, steam on/off, coffee temp). False: cloud-only command.
static bool bleJson(const QItem& i, char* bj, size_t n) {
  switch (i.c) {
    case Cmd::Power:
      snprintf(bj, n, R"({"name":"MachineChangeMode","parameter":{"mode":"%s"}})",
               i.b ? "BrewingMode" : "StandBy");
      return true;
    case Cmd::Steam:
      snprintf(bj, n,
               R"({"name":"SettingBoilerEnable","parameter":{"identifier":"SteamBoiler","state":%s}})",
               i.b ? "true" : "false");
      return true;
    case Cmd::CoffeeTemp:
      snprintf(bj, n,
               R"({"name":"SettingBoilerTarget","parameter":{"identifier":"CoffeeBoiler1","value":%.1f}})",
               roundf(i.f*10)/10);
      return true;
    default: return false;
  }
}

// No cloud (no WiFi / no internet / not signed in yet): send what Bluetooth
// can carry now; keep cloud-only commands queued for when the cloud is back.
static void drainOffline() {
  if (!g_q || g_state.net >= Net::AuthOk || !lmble::live()) return;
  char bj[160];
  for (UBaseType_t n = uxQueueMessagesWaiting(g_q); n > 0; --n) {
    QItem qi;
    if (xQueueReceive(g_q, &qi, 0) != pdTRUE) break;
    if (bleJson(qi, bj, sizeof bj)) {
      if (!viaBle(bj)) Serial.println("[ble] offline command failed; dropped");
    } else {
      xQueueSend(g_q, &qi, 0);              // cloud-only: wait for the cloud
    }
  }
}

static void execCmd(const QItem& i){
  JsonDocument b;
  char bj[160];
  if (bleJson(i, bj, sizeof bj) && viaBle(bj)) return;   // fast path, no cloud round trip
  switch(i.c){
    case Cmd::Power:
      b["mode"]=i.b?"BrewingMode":"StandBy";
      sendCommand("CoffeeMachineChangeMode",b); break;
    case Cmd::Steam:
      b["boilerIndex"]=1; b["enabled"]=i.b;
      sendCommand("CoffeeMachineSettingSteamBoilerEnabled",b); break;
    case Cmd::SteamLevel:{
      char lv[8]; snprintf(lv,sizeof lv,"Level%d",(int)i.f);
      b["boilerIndex"]=1; b["targetLevel"]=lv;
      sendCommand("CoffeeMachineSettingSteamBoilerTargetLevel",b); break;
    }
    case Cmd::CoffeeTemp:
      b["boilerIndex"]=1; b["targetTemperature"]=roundf(i.f*10)/10;
      sendCommand("CoffeeMachineSettingCoffeeBoilerTargetTemperature",b); break;
    case Cmd::PreMode:    b["mode"]=preModeStr((PreMode)(uint8_t)i.f);
                          sendCommand("CoffeeMachinePreBrewingChangeMode",b); break;
    case Cmd::PreBrewTimes:{
      auto t=b["times"].to<JsonObject>(); t["In"]=i.f; t["Out"]=i.f2;
      b["groupIndex"]=1; b["doseIndex"]=g_state.preDoseIndex;
      sendCommand("CoffeeMachinePreBrewingSettingTimes",b); break;
    }
    case Cmd::SmartStandby:
      b["enabled"]=i.b; b["minutes"]=(int)i.f;
      b["after"]=(i.f2>0.5f)?"LastBrewing":"PowerOn";
      sendCommand("CoffeeMachineSettingSmartStandBy",b); break;
    case Cmd::Backflush:  b["enabled"]=true;
                          if (!sendCommand("CoffeeMachineBackFlushStartCleaning",b)) {
                            StateLock _l;      // rejected — don't leave UI arming
                            if (g_state.backflush == BackflushStatus::Arming) {
                              bfSet(BackflushStatus::Off); changed();
                            }
                          } else g_bfNextConfirmPoll = millis() + 1000;
                          break;
    case Cmd::AcceptPolicy: {
      b["profilePolicy"]    = false;
      b["commercialPolicy"] = false;
      String s; serializeJson(b, s);
      int code = httpJson("PUT", "/users/policy", s, nullptr, true);
      Serial.printf("[lm] PUT /users/policy -> %d\n", code);
      bool ok = code >= 200 && code < 300;
      { StateLock _l;
        g_state.policyAccept = ok ? State::PolicyAccept::Idle : State::PolicyAccept::Failed; }
      changed();
      if (ok) { g_dashOk = false; g_nextPoll = 0; g_nextSlowPoll = 0; }   // refetch now
      break;
    }
    case Cmd::Reconnect:
      g_ws.disconnect(); WiFi.disconnect(true,false);
      g_access=""; g_refresh=""; g_registered=false; g_wsSubscribed=false;
      g_dashOk=false; g_wifiBeganAt=0; g_wifiUpAt=0;
      g_nextWifiTry=0; g_nextPoll=0; g_nextSlowPoll=0; g_nextWsTry=0;
      setNet(Net::Down,"reconnect");
      break;
    default: break;
  }
}

// ── STOMP over WS ────────────────────────────────────────────────────────────
static void stompSend(const char* verb, std::initializer_list<std::pair<const char*,String>> hdrs) {
  String f = verb; f += '\n';
  for (auto& kv : hdrs) { f += kv.first; f += ':'; f += kv.second; f += '\n'; }
  f += '\n'; f += '\x00';
  g_ws.sendTXT((uint8_t*)f.c_str(), f.length());
}

static const char* memfind(const char* hay, size_t hn, const char* needle, size_t nn) {
  if (nn > hn) return nullptr;
  for (size_t i = 0; i + nn <= hn; ++i)
    if (memcmp(hay + i, needle, nn) == 0) return hay + i;
  return nullptr;
}

static void onWsEvent(WStype_t t, uint8_t* p, size_t n) {
  switch (t) {
    case WStype_CONNECTED: {
      Serial.printf("[ws] WS upgrade ok (%.*s)\n", (int)min(n,(size_t)80), (char*)p);
      g_wsSubscribed = false;
      stompSend("CONNECT", {
        {"host", cfg::LM_HOST},
        {"accept-version", "1.2,1.1,1.0"},
        {"heart-beat", "0,0"},
        {"Authorization", "Bearer " + g_access},
      });
      break;
    }
    case WStype_TEXT: {
      const char* frame = (const char*)p;
      const char* nl = (const char*)memchr(frame, '\n', n);
      if (!nl) return;
      size_t verbLen = nl - frame;
      if (verbLen == 9 && !memcmp(frame, "CONNECTED", 9)) {
        Serial.println("[ws] STOMP CONNECTED, subscribing");
        stompSend("SUBSCRIBE", {
          {"destination", "/ws/sn/" + settings.lmSerial + "/dashboard"},
          {"ack", "auto"},
          {"id", lmcrypto::uuid4()},
          {"content-length", "0"},
        });
        g_wsSubscribed = true;
        setNet(Net::WsLive, "");
      } else if (verbLen == 7 && !memcmp(frame, "MESSAGE", 7)) {
        const char* body = memfind(frame, n, "\n\n", 2);
        if (!body) return;
        body += 2;
        size_t bodyLen = n - (body - frame);
        while (bodyLen && body[bodyLen-1] == '\0') --bodyLen;
        Serial.printf("[ws] MESSAGE %u bytes\n", (unsigned)bodyLen);
        JsonDocument doc;
        if (deserializeJson(doc, body, bodyLen) == DeserializationError::Ok)
          applyDashboard(doc);
      } else if (verbLen == 5 && !memcmp(frame, "ERROR", 5)) {
        Serial.printf("[ws] STOMP ERROR: %.*s\n", (int)min(n,(size_t)300), frame);
      } else {
        Serial.printf("[ws] STOMP %.*s (%u bytes)\n", (int)verbLen, frame, (unsigned)n);
      }
      break;
    }
    case WStype_DISCONNECTED: {
      Serial.printf("[ws] disconnected (was %s)\n", g_wsSubscribed?"live":"pending");
      g_wsSubscribed = false;
      if (g_state.net == Net::WsLive) setNet(Net::AuthOk, "ws lost");
      // library will auto-retry; give it fresh signed headers so the upgrade
      // isn't rejected on a stale X-Timestamp.
      auto h = lmcrypto::sign();
      g_wsHdr = h.asHeaderBlock();
      g_ws.setExtraHeaders(g_wsHdr.c_str());
      break;
    }
    case WStype_ERROR:
      Serial.printf("[ws] WS error: %.*s\n", (int)min(n,(size_t)120), (char*)p);
      break;
    default: break;
  }
}

static void wsStart() {
  g_ws.disconnect();
  auto h = lmcrypto::sign();
  g_wsHdr = h.asHeaderBlock();
  g_ws.setExtraHeaders(g_wsHdr.c_str());
  g_ws.onEvent(onWsEvent);
  g_ws.setReconnectInterval(5000);
  g_ws.enableHeartbeat(15000, 5000, 2);   // matches aiohttp heartbeat=15
  g_ws.beginSslWithCA(cfg::LM_HOST, 443, "/ws/connect", LM_ROOT_CA);
  Serial.println("[ws] beginSSL");
}

// ── lifecycle ────────────────────────────────────────────────────────────────
// Non-blocking: the cloud task keeps looping (and draining Bluetooth commands)
// while WiFi associates and SNTP syncs.
static bool ensureWifi() {
  if (WiFi.status() == WL_CONNECTED) {
    g_wifiBeganAt = 0;
    if (!g_wifiUpAt) {
      g_wifiUpAt = millis();
      Serial.printf("[wifi] up %s\n", WiFi.localIP().toString().c_str());
      configTzTime(cfg::timeZoneChoice(settings.timeZoneIndex).posix, cfg::NTP_POOL);
      setNet(Net::WifiUp, WiFi.localIP().toString());
    }
    // Request signing needs the real time: wait for SNTP (or 15 s, then try
    // with whatever clock we have — the hardware RTC is usually close).
    // COMPLETED is reported once, then the status resets — latch it.
    if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) g_timeSynced = true;
    bool synced = g_timeSynced;
    if (synced && !g_rtcWritten) {          // keep the RTC right for offline boots
      g_rtcWritten = true;
      time_t now = time(nullptr); struct tm utc; gmtime_r(&now, &utc);
      if (M5.Rtc.isEnabled()) { M5.Rtc.setDateTime(&utc); Serial.println("[time] RTC updated from NTP"); }
    }
    return synced || millis() - g_wifiUpAt > 15000;
  }
  g_wifiUpAt = 0;
  if (g_wifiBeganAt) {                      // still associating?
    if (millis() - g_wifiBeganAt < 12000) return false;
    g_wifiBeganAt = 0; g_nextWifiTry = millis() + 8000;     // timed out
    return false;
  }
  if (millis() < g_nextWifiTry) return false;
  Serial.printf("[wifi] connecting %s …\n", settings.wifiSsid.c_str());
  WiFi.mode(WIFI_STA);
  WiFi.begin(settings.wifiSsid.c_str(), settings.wifiPass.c_str());
  g_wifiBeganAt = millis();
  return false;
}

static bool ensureAuth() {
  if (!g_registered) { if (!registerInstall()) return false; g_registered = true; }
  if (g_access.isEmpty()) { if (!signIn()) return false; }
  else if (time(nullptr) + (time_t)cfg::TOKEN_REFRESH_SLOP_S > g_tokenExpiry) {
    // A failed refresh must count as failed auth, or the loop re-runs the whole
    // connect sequence (things, dashboard, WS restart) every pass with no back-off.
    if (!refreshTok()) { g_access = ""; return false; }
  }
  return true;
}

void begin() {
  g_state.serial = settings.lmSerial;
  g_q        = xQueueCreate(8, sizeof(QItem));
  g_stateMtx = xSemaphoreCreateRecursiveMutex();
}

void loop() {
  // Mirror the machine's own arm window: if the paddle isn't moved in time the
  // machine silently disarms, and the cloud doesn't always push that change —
  // expire the armed state locally so the UI can't stick on "MOVE PADDLE".
  // Grace covers command + status latency so a paddle lift near the end of the
  // window isn't cut off before the cloud reports Cleaning. A stuck "Cleaning"
  // gets a generous safety net of its own.
  if (g_state.backflush != BackflushStatus::Off) {   // dirty pre-check; lock below
    StateLock _l;
    uint32_t ph = g_state.bfPhaseAtMs, el = millis() - ph;
    if (ph &&
        ((g_state.backflush == BackflushStatus::Arming &&
          el > cfg::BACKFLUSH_CONFIRM_MS) ||
         (g_state.backflush == BackflushStatus::Requested &&
          el > cfg::BACKFLUSH_ARM_MS + cfg::BACKFLUSH_ARM_GRACE_MS) ||
         (g_state.backflush == BackflushStatus::Cleaning &&
          el > cfg::BACKFLUSH_CLEAN_MAX_MS))) {
      if (g_state.backflush == BackflushStatus::Requested)
        g_bfReqIgnoreUntil = millis() + 65000;   // outlive stale polls/frames
      bfSet(BackflushStatus::Off);
      g_bfResync = true;                         // resync with the cloud's truth
      changed();
    }
  }
  if (g_wantReconnect) { g_wantReconnect=false; g_nextAuthTry=0; execCmd({Cmd::Reconnect,0,0,false}); }
  drainOffline();                         // Bluetooth commands don't wait for the cloud
  if (!ensureWifi()) { setNet(Net::Down, "wifi"); return; }
  // Firmware updates don't need the La Marzocco cloud, only WiFi.
  ota::tick([]{ g_ws.disconnect(); g_wsSubscribed = false; },
            []{ changed(); });
  if (g_state.net < Net::AuthOk) {
    // WiFi without internet makes every TLS attempt block for seconds — back off.
    if (millis() < g_nextAuthTry) return;
    if (!ensureAuth()) { g_nextAuthTry = millis() + 15000; return; }
  } else if (!ensureAuth()) return;
  // Drain commands only once we can actually send them.
  QItem qi;
  while (g_q && xQueueReceive(g_q,&qi,0)==pdTRUE) execCmd(qi);
  if (g_state.net < Net::AuthOk) {
    setNet(Net::AuthOk, "");
    fetchThings();
    pollDashboard();
    bool slowOk = pollSlowState();
    g_nextPoll     = millis() + cfg::POLL_DASHBOARD_MS;
    g_nextSlowPoll = millis() + (slowOk ? cfg::POLL_SLOW_MS : cfg::POLL_DASHBOARD_MS);
    wsStart();
  }

  g_ws.loop();

  if (g_state.backflush == BackflushStatus::Arming && g_bfNextConfirmPoll &&
      (int32_t)(millis() - g_bfNextConfirmPoll) >= 0) {
    g_bfNextConfirmPoll = millis() + cfg::BACKFLUSH_CONFIRM_POLL_MS;
    g_bfResync = true;                  // confirm the arm fast, WS or not
  }
  if (g_bfResync || g_forcePoll || millis() > g_nextPoll) {
    g_nextPoll = millis() + cfg::POLL_DASHBOARD_MS;
    // REST fallback: when the WS is down, or until a dashboard fetch has
    // succeeded at least once (WS only pushes on change).
    if (g_bfResync || g_forcePoll || !g_wsSubscribed || !g_dashOk) pollDashboard();
    g_bfResync = false; g_forcePoll = false;
  }
  if (millis() > g_nextSlowPoll) {
    bool slowOk = pollSlowState();
    g_nextSlowPoll = millis() + (slowOk ? cfg::POLL_SLOW_MS : cfg::POLL_DASHBOARD_MS);
  }
}

}  // namespace lmcloud
