#include "shotlog.h"
#include "scale.h"
#include "dose.h"
#include "storage.h"
#include "lm_cloud.h"
#include <Preferences.h>
#include <SPIFFS.h>
#include <time.h>
#include <math.h>
#include <algorithm>

namespace shotlog {

static constexpr size_t   MAX_QUEUE   = 32;     // oldest dropped beyond this
static constexpr uint32_t SETTLE_MS   = 3000;   // keep reading the scale after paddle down
static constexpr uint32_t FRESH_MS    = 1500;   // a weight older than this is stale
static constexpr float    MIN_SECONDS = 5.0f;   // shorter = paddle blip, not a shot
static constexpr float    MIN_YIELD   = 1.0f;   // less = no cup / scale not in use
static constexpr uint32_t TARE_MS     = 1000;   // after a tare, earlier readings are pre-tare
static constexpr uint32_t BASE_MS     = 3000;   // starting weight must be read within this
static constexpr float    DRIP_DEFAULT = 2.5f;  // after-drip before anything is learned
static constexpr float    REACT_DEFAULT = 0.8f; // buzz -> paddle down, seconds, before learned
static constexpr float    REACT_MIN = 0.2f, REACT_MAX = 2.5f;
static constexpr float    FLOW_MAX  = 8.0f;     // g/s; above this the reading is noise
static constexpr size_t   CURVE_MAX   = 120 * 1000 / CURVE_INTERVAL_MS;   // 2 minutes

static SemaphoreHandle_t   g_mtx;
static std::vector<Shot>   g_q;
static uint32_t            g_nextId = 1;
static std::function<void()> g_cb;
static bool                g_fsOk = false;

// persistent extras
static volatile float      g_target = 0;
static volatile float      g_drip   = DRIP_DEFAULT;
static volatile float      g_react  = REACT_DEFAULT;
static volatile float      g_grindBase = 0;
static volatile float      g_grindPick = NAN;
static std::vector<Bag>    g_bags;                // under Lock
static volatile uint32_t   g_bagActive = 0;       // as the app last said
static volatile uint32_t   g_bagPick   = 0;       // picked here, not confirmed yet
static std::function<void()> g_bagCb;
static volatile uint16_t   g_bfCount = 0;
static uint64_t            g_bfSeenCleanMs = 0;

// current shot (lmble task only, read by the UI)
static volatile bool  g_active = false;
static uint32_t g_startEpoch = 0, g_finalizeAt = 0;
static volatile float g_startW = NAN, g_maxW = NAN;
static float    g_seconds = 0, g_wAtStop = NAN, g_shotTarget = 0;
static int8_t   g_preMode = -1;
static float    g_preIn = 0, g_preOut = 0;
static uint32_t g_startMs = 0, g_baseFrom = 0, g_alertMs = 0;
static volatile uint32_t g_alertSeq = 0;
static bool     g_alerted = false;
static int16_t  g_curve[CURVE_MAX][2];
static size_t   g_curveN = 0;
static uint32_t g_nextSample = 0;

struct Lock { Lock(){ xSemaphoreTake(g_mtx, portMAX_DELAY); } ~Lock(){ xSemaphoreGive(g_mtx); } };

static String curvePath(uint32_t id) { return "/c" + String(id); }

static void persist() {   // call under Lock
  Preferences p; p.begin("shots", false);
  p.putUInt("next", g_nextId);
  if (g_q.empty()) p.remove("q5");
  else p.putBytes("q5", g_q.data(), g_q.size() * sizeof(Shot));
  p.end();
}

// Earlier queue layouts: before pre-brew was recorded ("q2"), before grind ("q3"),
// before the bag ("q4").
struct ShotV2 {
  uint32_t id, startEpoch;
  float    seconds, yield, tempC, dose, target;
  uint16_t curveN, _pad;
};
struct ShotV3 {
  uint32_t id, startEpoch;
  float    seconds, yield, tempC, dose, target;
  uint16_t curveN;
  int8_t   preMode;
  uint8_t  _pad;
  float    preIn, preOut;
};
struct ShotV4 : ShotV3 { float grind; };

static void persistBags() {   // call under Lock
  Preferences p; p.begin("shots", false);
  p.putUInt("bagA", g_bagActive);
  p.putUInt("bagP", g_bagPick);
  if (g_bags.empty()) p.remove("bags");
  else p.putBytes("bags", g_bags.data(), g_bags.size() * sizeof(Bag));
  p.end();
}

static void persistExtras() {
  Preferences p; p.begin("shots", false);
  p.putFloat("tgt", g_target);
  p.putFloat("drip", g_drip);
  p.putFloat("rct", g_react);
  p.putUShort("bfn", g_bfCount);
  p.putULong64("bfa", g_bfSeenCleanMs);
  p.end();
}

void begin() {
  g_mtx = xSemaphoreCreateMutex();
  Preferences p; p.begin("shots", false);
  g_nextId = p.getUInt("next", 1);
  p.remove("q");                      // pre-dose layout; never left non-empty in practice
  size_t n = p.getBytesLength("q5") / sizeof(Shot);
  if (n) { g_q.resize(n); p.getBytes("q5", g_q.data(), n * sizeof(Shot)); }
  // Shots still waiting in an older layout: keep them, with what they lack unknown.
  size_t old = p.getBytesLength("q2") / sizeof(ShotV2);
  if (old) {
    std::vector<ShotV2> v(old);
    p.getBytes("q2", v.data(), old * sizeof(ShotV2));
    for (auto& o : v)
      g_q.push_back({ o.id, o.startEpoch, o.seconds, o.yield, o.tempC, o.dose, o.target,
                      o.curveN, -1, 0, 0, 0, -1, 0 });
  }
  old = p.getBytesLength("q3") / sizeof(ShotV3);
  if (old) {
    std::vector<ShotV3> v(old);
    p.getBytes("q3", v.data(), old * sizeof(ShotV3));
    for (auto& o : v)
      g_q.push_back({ o.id, o.startEpoch, o.seconds, o.yield, o.tempC, o.dose, o.target,
                      o.curveN, o.preMode, 0, o.preIn, o.preOut, -1, 0 });
  }
  old = p.getBytesLength("q4") / sizeof(ShotV4);
  if (old) {
    std::vector<ShotV4> v(old);
    p.getBytes("q4", v.data(), old * sizeof(ShotV4));
    for (auto& o : v)
      g_q.push_back({ o.id, o.startEpoch, o.seconds, o.yield, o.tempC, o.dose, o.target,
                      o.curveN, o.preMode, 0, o.preIn, o.preOut, o.grind, 0 });
  }
  std::sort(g_q.begin(), g_q.end(), [](const Shot& a, const Shot& b){ return a.id < b.id; });
  if (old || p.isKey("q2") || p.isKey("q3")) {   // rewrite in the current layout first
    p.putBytes("q5", g_q.data(), g_q.size() * sizeof(Shot));
    p.remove("q2"); p.remove("q3"); p.remove("q4");
  }
  n = std::min(p.getBytesLength("bags") / sizeof(Bag), MAX_BAGS);
  if (n) { g_bags.resize(n); p.getBytes("bags", g_bags.data(), n * sizeof(Bag)); }
  g_bagActive = p.getUInt("bagA", 0);
  g_bagPick   = p.getUInt("bagP", 0);
  g_grindBase = p.getFloat("grd", 0);
  g_target = p.getFloat("tgt", 0);
  g_drip   = p.getFloat("drip", DRIP_DEFAULT);
  g_react  = p.getFloat("rct", REACT_DEFAULT);
  g_bfCount = p.getUShort("bfn", 0);
  g_bfSeenCleanMs = p.getULong64("bfa", 0);
  p.end();
  Serial.printf("[shots] %u waiting for the phone; target %.1f g, after-drip %.1f g, "
                "reaction %.2f s, %u shots since backflush\n", (unsigned)g_q.size(), g_target,
                g_drip, g_react, g_bfCount);
}

void fsBegin() {
  uint32_t t0 = millis();
  // formats the partition once, on first use; two open files is all we need
  g_fsOk = SPIFFS.begin(true, "/spiffs", 2);
  Serial.printf("[shots] curve storage %s (%lu ms)\n", g_fsOk ? "ready" : "FAILED",
                (unsigned long)(millis() - t0));
  if (!g_fsOk) return;
  // Drop curves whose shot the phone already has (or that were never queued).
  std::vector<uint32_t> keep;
  { Lock _l; for (auto& s : g_q) keep.push_back(s.id); }
  File root = SPIFFS.open("/");
  std::vector<String> drop;
  for (File f = root.openNextFile(); f; f = root.openNextFile()) {
    String name = f.name();
    if (name.startsWith("/")) name = name.substring(1);
    uint32_t id = name.startsWith("c") ? strtoul(name.c_str() + 1, nullptr, 10) : 0;
    if (!id || std::find(keep.begin(), keep.end(), id) == keep.end()) drop.push_back("/" + name);
  }
  for (auto& d : drop) SPIFFS.remove(d);
}

static bool freshWeight(float& w) {
  if (!scale::live() || scale::weightAgeMs() > FRESH_MS) return false;
  w = scale::weight(); return true;
}

void start() {
  g_active = true; g_finalizeAt = 0; g_seconds = 0;
  g_startMs = millis();
  time_t now = time(nullptr);
  g_startEpoch = now > 1700000000 ? (uint32_t)now : 0;
  g_shotTarget = g_target;
  // Pre-brew in force for this shot. Only the cloud reports it; until it has
  // (offline since boot) it's unknown and the phone keeps the previous shot's.
  lmcloud::lockState();
  const auto& st = lmcloud::state();
  g_preMode = st.preModesAvail ? (int8_t)st.preMode : -1;
  g_preIn = st.preBrewIn; g_preOut = st.preBrewOut;
  lmcloud::unlockState();
  g_alerted = false;
  g_wAtStop = NAN;
  g_curveN = 0; g_nextSample = g_startMs;
  dose::shotStarted();
  // Tare the scale and start its timer (display only). The weight drops to zero
  // a moment later, so the starting weight is read after the tare has landed,
  // still well before the first drops reach the cup.
  bool tared = scale::shotStart();
  g_baseFrom = g_startMs + (tared ? TARE_MS : 0);
  float w;
  g_startW = (!tared && freshWeight(w)) ? w : NAN;
  g_maxW   = g_startW;
  if (tared) Serial.println("[shots] start, scale tared");
  else Serial.printf("[shots] start, scale %s%.1f g\n", isnan(g_startW) ? "n/a " : "", isnan(g_startW) ? 0 : g_startW);
}

void stop(float sec) {
  if (!g_active || g_finalizeAt) return;
  g_seconds = sec;
  g_finalizeAt = millis() + SETTLE_MS;
  float w;
  if (!isnan(g_startW) && freshWeight(w)) g_wAtStop = w - g_startW;
  // Reaction: buzz to paddle down (as the machine reports it). Learned so the
  // next buzz comes that much earlier; a stop long after the buzz isn't a reaction.
  if (g_alerted) {
    float rt = (millis() - g_alertMs) / 1000.0f;
    if (rt >= REACT_MIN && rt <= REACT_MAX) {
      g_react = 0.6f * g_react + 0.4f * rt;
      Serial.printf("[shots] reaction %.2f s (learned %.2f s)\n", rt, g_react);
    }
  }
  scale::shotStop();
}

void cancel() {
  if (g_active) {
    float most = (!isnan(g_startW) && !isnan(g_maxW)) ? g_maxW - g_startW : NAN;
    Serial.printf("[shots] cancelled (flush / backflush / link lost) after %.1f s, "
                  "%s%.1f g in the cup, target %.1f g\n", (millis() - g_startMs) / 1000.0f,
                  isnan(most) ? "no weight " : "", isnan(most) ? 0 : most, g_shotTarget);
    if (!g_finalizeAt) scale::shotStop();   // stop() already did
    dose::shotEnded();
  }
  g_active = false; g_finalizeAt = 0;
}

bool recording() { return g_active; }

static void saveCurve(uint32_t id) {
  if (!g_fsOk || g_curveN == 0) return;
  File f = SPIFFS.open(curvePath(id), FILE_WRITE);
  if (!f) return;
  uint16_t hdr[2] = { (uint16_t)g_curveN, CURVE_INTERVAL_MS };
  f.write((const uint8_t*)hdr, sizeof hdr);
  f.write((const uint8_t*)g_curve, g_curveN * sizeof g_curve[0]);
  f.close();
}

static void finalize() {
  g_active = false; g_finalizeAt = 0;
  dose::shotEnded();
  if (g_seconds < MIN_SECONDS) { Serial.printf("[shots] %.1fs — too short, ignored\n", g_seconds); return; }
  float y = (!isnan(g_startW) && !isnan(g_maxW)) ? g_maxW - g_startW : -1;
  if (y < MIN_YIELD) y = -1;

  // After-drip: what still lands once the paddle is down. Learned slowly, so
  // one late reaction doesn't swing the next alert.
  if (y > 0 && !isnan(g_wAtStop)) {
    float d = y - g_wAtStop;
    if (d >= 0 && d < 10) {
      g_drip = 0.7f * g_drip + 0.3f * d;
      Serial.printf("[shots] after-drip %.1f g (learned %.1f g)\n", d, g_drip);
    }
  }
  ++g_bfCount;
  persistExtras();

  float d = dose::take();
  Shot s{};
  {
    Lock _l;
    s = { g_nextId++, g_startEpoch, g_seconds, y, lmcloud::state().coffeeTarget,
          d, g_shotTarget, (uint16_t)(y > 0 && g_fsOk ? g_curveN : 0),
          g_preMode, 0, g_preIn, g_preOut, isnan(g_grindPick) ? -1.0f : (float)g_grindPick,
          g_bagPick };
    g_q.push_back(s);
    if (g_q.size() > MAX_QUEUE) {
      if (g_fsOk) SPIFFS.remove(curvePath(g_q.front().id));
      g_q.erase(g_q.begin());
    }
    persist();
  }
  if (s.curveN) saveCurve(s.id);
  // The picked grind is now the one in use: the next prompt centres on it,
  // even before the phone sends its own base.
  if (!isnan(g_grindPick)) {
    float g = g_grindPick;
    g_grindPick = NAN;
    setGrindBase(g);
    Lock _l;
    for (auto& b : g_bags) if (b.key == currentBag()) { b.grind = g; persistBags(); }
  }
  Serial.printf("[shots] #%u queued: %.1fs, %s%.1f g out, %s%.1f g in, target %.1f g, "
                "curve %u (%u waiting)\n", (unsigned)s.id, s.seconds,
                y < 0 ? "no weight " : "", y < 0 ? 0 : y, d < 0 ? "no dose " : "", d < 0 ? 0 : d,
                s.target, s.curveN, (unsigned)pendingCount());
  if (g_cb) g_cb();
}

// Machine backflushes aren't always seen over Bluetooth (the Core2 may be off),
// so the cloud's last-cleaning time also resets the count.
static void checkCloudClean() {
  static uint32_t next = 0;
  if (millis() < next) return;
  next = millis() + 10000;
  lmcloud::lockState();
  uint64_t c = (uint64_t)lmcloud::state().lastCleanMs;
  lmcloud::unlockState();
  if (!c || c == g_bfSeenCleanMs) return;
  if (g_bfSeenCleanMs && c > g_bfSeenCleanMs) {
    g_bfCount = 0;
    Serial.println("[shots] backflush reported by the cloud — shot count reset");
  }
  g_bfSeenCleanMs = c;
  persistExtras();
}

void tick() {
  dose::tick();
  checkCloudClean();
  if (!g_active) return;
  float w;
  uint32_t now = millis();
  bool fresh = freshWeight(w);
  if ((int32_t)(now - g_baseFrom) >= 0 && fresh) {
    // first reading after the tare (or after a late scale connect) is the baseline
    if (isnan(g_startW) && now - g_startMs < BASE_MS) g_startW = w;
    if (!isnan(g_startW) && (isnan(g_maxW) || w > g_maxW)) g_maxW = w;
  }
  // curve: weight in the cup + the scale's own flow, 4× a second
  if ((int32_t)(now - g_nextSample) >= 0 && g_curveN < CURVE_MAX) {
    g_nextSample += CURVE_INTERVAL_MS;
    float cw = (fresh && !isnan(g_startW)) ? w - g_startW : 0;
    float cf = fresh ? scale::flow() : 0;
    g_curve[g_curveN][0] = (int16_t)constrain(lroundf(cw * 10), -32000L, 32000L);
    g_curve[g_curveN][1] = (int16_t)constrain(lroundf(cf * 100), -32000L, 32000L);
    ++g_curveN;
  }
  // Time to lower the paddle: the target minus what still lands after the buzz,
  // i.e. what flows in while you react plus what drips in once the paddle is down.
  if (!g_alerted && !g_finalizeAt && g_shotTarget > 0 && settings.yieldAlert &&
      fresh && !isnan(g_startW)) {
    float flow = constrain(scale::flow(), 0.0f, FLOW_MAX);
    float lead = flow * g_react + g_drip;
    if (w - g_startW >= g_shotTarget - lead) {
      g_alerted = true;
      g_alertMs = now;
      g_alertSeq = g_alertSeq + 1;
      Serial.printf("[shots] target alert at %.1f g (target %.1f; %.1f g/s x %.2f s reaction "
                    "+ %.1f g after-drip)\n", w - g_startW, g_shotTarget, flow, g_react, g_drip);
    }
  }
  if (g_finalizeAt && (int32_t)(now - g_finalizeAt) >= 0) finalize();
}

void backflushed() {
  if (!g_bfCount) return;
  g_bfCount = 0;
  persistExtras();
  Serial.println("[shots] backflush — shot count reset");
}

std::vector<Shot> pending(size_t max) {
  Lock _l;
  size_t n = std::min(max, g_q.size());
  return std::vector<Shot>(g_q.begin(), g_q.begin() + n);
}

void ack(uint32_t upTo) {
  std::vector<uint32_t> gone;
  {
    Lock _l;
    size_t before = g_q.size();
    for (auto& s : g_q) if (s.id <= upTo) gone.push_back(s.id);
    g_q.erase(std::remove_if(g_q.begin(), g_q.end(),
                             [&](const Shot& s){ return s.id <= upTo; }), g_q.end());
    if (g_q.size() == before) return;
    persist();
    Serial.printf("[shots] phone stored up to #%u (%u still waiting)\n", (unsigned)upTo, (unsigned)g_q.size());
  }
  if (g_fsOk) for (uint32_t id : gone) SPIFFS.remove(curvePath(id));
}

std::string curveChunk(uint32_t id, size_t offset, size_t len) {
  if (!g_fsOk) return {};
  File f = SPIFFS.open(curvePath(id), FILE_READ);
  if (!f || offset >= f.size()) return {};
  f.seek(offset);
  std::string out(std::min(len, (size_t)(f.size() - offset)), '\0');
  size_t n = f.read((uint8_t*)&out[0], out.size());
  out.resize(n);
  return out;
}

void setTarget(float g) {
  if (!(g >= 0 && g < 200)) return;
  g_target = roundf(g * 10) / 10;
  persistExtras();
  Serial.printf("[shots] target yield %.1f g\n", g_target);
}
float target() { return g_target; }
float drip()   { return g_drip; }
float reaction() { return g_react; }

void setGrindBase(float g) {
  if (!(g >= 0 && g < 100)) return;
  g = roundf(g * 10) / 10;
  if (g == g_grindBase) return;
  g_grindBase = g;
  Preferences p; p.begin("shots", false); p.putFloat("grd", g); p.end();
  Serial.printf("[shots] grind base %.1f\n", g);
}
float grindBase() { return g_grindBase; }
void pickGrind(float g) {
  g_grindPick = isnan(g) ? NAN : roundf(g * 10) / 10;
  if (isnan(g_grindPick)) Serial.println("[shots] grind: keep");
  else Serial.printf("[shots] grind picked %.1f\n", (float)g_grindPick);
}
float pickedGrind() { return g_grindPick; }

void setBags(const char* text) {
  char* p = nullptr;
  uint32_t active = strtoul(text, &p, 10);
  std::vector<Bag> list;
  while (list.size() < MAX_BAGS && (p = strchr(p, '\n')) && *++p) {
    Bag b{};
    b.key = strtoul(p, &p, 10);
    if (*p == ' ') b.grind = strtof(p + 1, &p);
    if (*p == ' ') ++p;
    size_t n = 0;
    for (; *p && *p != '\n'; ++p)
      if (*p >= ' ' && *p <= '~' && n < sizeof b.name - 1) b.name[n++] = *p;
    if (b.key && n) list.push_back(b);
  }
  Lock _l;
  g_bags = std::move(list);
  g_bagActive = active;
  // The app has taken the pick over, or no longer has that bag open. Otherwise
  // it hasn't seen the pick yet: keep it.
  bool known = false;
  for (auto& b : g_bags) known |= b.key == g_bagPick;
  if (g_bagPick == active || !known) g_bagPick = 0;
  persistBags();
  Serial.printf("[shots] %u open bags, active %u%s\n", (unsigned)g_bags.size(),
                (unsigned)active, g_bagPick ? ", another one picked here" : "");
}
std::vector<Bag> bags() { Lock _l; return g_bags; }
uint32_t pickedBag()  { return g_bagPick; }
uint32_t currentBag() { return g_bagPick ? g_bagPick : g_bagActive; }
void onBagPicked(std::function<void()> cb) { g_bagCb = std::move(cb); }

void pickBag(uint32_t key) {
  if (!key || key == currentBag()) return;
  float grind = 0;
  {
    Lock _l;
    auto it = std::find_if(g_bags.begin(), g_bags.end(), [&](const Bag& b){ return b.key == key; });
    if (it == g_bags.end()) return;
    grind = it->grind;
    g_bagPick = key;       // also when it's the app's active one: a switch may be on its way
    persistBags();
    Serial.printf("[shots] bag picked: %s\n", it->name);
  }
  g_grindPick = NAN;       // that was for the other coffee
  if (grind > 0) setGrindBase(grind);
  if (g_bagCb) g_bagCb();
}

float yieldNow() {
  float w;
  if (!g_active || isnan(g_startW) || !freshWeight(w)) return NAN;
  return w - g_startW;
}
float flowNow() {
  float w;
  return (g_active && freshWeight(w)) ? scale::flow() : NAN;
}
bool alerted() { return g_active && g_alerted; }
uint32_t alertSeq() { return g_alertSeq; }
uint16_t shotsSinceBackflush() { return g_bfCount; }

size_t pendingCount() { Lock _l; return g_q.size(); }
void onQueued(std::function<void()> cb) { g_cb = std::move(cb); }

}  // namespace shotlog
