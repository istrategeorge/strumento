#include "shotlog.h"
#include "scale.h"
#include "lm_cloud.h"
#include <Preferences.h>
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

static SemaphoreHandle_t   g_mtx;
static std::vector<Shot>   g_q;
static uint32_t            g_nextId = 1;
static std::function<void()> g_cb;

// current shot (lmble task only)
static bool     g_active = false;
static uint32_t g_startEpoch = 0, g_finalizeAt = 0;
static float    g_startW = NAN, g_maxW = NAN, g_seconds = 0;
static uint32_t g_startMs = 0, g_baseFrom = 0;

struct Lock { Lock(){ xSemaphoreTake(g_mtx, portMAX_DELAY); } ~Lock(){ xSemaphoreGive(g_mtx); } };

static void persist() {   // call under Lock
  Preferences p; p.begin("shots", false);
  p.putUInt("next", g_nextId);
  if (g_q.empty()) p.remove("q");
  else p.putBytes("q", g_q.data(), g_q.size() * sizeof(Shot));
  p.end();
}

void begin() {
  g_mtx = xSemaphoreCreateMutex();
  Preferences p; p.begin("shots", true);
  g_nextId = p.getUInt("next", 1);
  size_t n = p.getBytesLength("q") / sizeof(Shot);
  if (n) { g_q.resize(n); p.getBytes("q", g_q.data(), n * sizeof(Shot)); }
  p.end();
  Serial.printf("[shots] %u waiting for the phone\n", (unsigned)g_q.size());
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
  scale::shotStop();
}

void cancel() {
  if (g_active) {
    Serial.println("[shots] cancelled (flush / backflush / link lost)");
    if (!g_finalizeAt) scale::shotStop();   // stop() already did
  }
  g_active = false; g_finalizeAt = 0;
}

bool recording() { return g_active; }

static void finalize() {
  g_active = false; g_finalizeAt = 0;
  if (g_seconds < MIN_SECONDS) { Serial.printf("[shots] %.1fs — too short, ignored\n", g_seconds); return; }
  float y = (!isnan(g_startW) && !isnan(g_maxW)) ? g_maxW - g_startW : -1;
  if (y < MIN_YIELD) y = -1;
  Shot s{};
  {
    Lock _l;
    s = { g_nextId++, g_startEpoch, g_seconds, y, lmcloud::state().coffeeTarget };
    g_q.push_back(s);
    if (g_q.size() > MAX_QUEUE) g_q.erase(g_q.begin());
    persist();
  }
  Serial.printf("[shots] #%u queued: %.1fs, %s%.1f g (%u waiting)\n", (unsigned)s.id, s.seconds,
                y < 0 ? "no weight " : "", y < 0 ? 0 : y, (unsigned)pendingCount());
  if (g_cb) g_cb();
}

void tick() {
  if (!g_active) return;
  float w;
  uint32_t now = millis();
  if ((int32_t)(now - g_baseFrom) >= 0 && freshWeight(w)) {
    // first reading after the tare (or after a late scale connect) is the baseline
    if (isnan(g_startW) && now - g_startMs < BASE_MS) g_startW = w;
    if (!isnan(g_startW) && (isnan(g_maxW) || w > g_maxW)) g_maxW = w;
  }
  if (g_finalizeAt && (int32_t)(millis() - g_finalizeAt) >= 0) finalize();
}

std::vector<Shot> pending(size_t max) {
  Lock _l;
  size_t n = std::min(max, g_q.size());
  return std::vector<Shot>(g_q.begin(), g_q.begin() + n);
}

void ack(uint32_t upTo) {
  Lock _l;
  size_t before = g_q.size();
  g_q.erase(std::remove_if(g_q.begin(), g_q.end(),
                           [&](const Shot& s){ return s.id <= upTo; }), g_q.end());
  if (g_q.size() != before) {
    persist();
    Serial.printf("[shots] phone stored up to #%u (%u still waiting)\n", (unsigned)upTo, (unsigned)g_q.size());
  }
}

size_t pendingCount() { Lock _l; return g_q.size(); }
void onQueued(std::function<void()> cb) { g_cb = std::move(cb); }

}  // namespace shotlog
