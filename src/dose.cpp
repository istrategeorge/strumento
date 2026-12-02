#include "dose.h"
#include "scale.h"
#include <math.h>

namespace dose {

static constexpr float    MIN_G      = 14.0f;   // basket doses 18–22 g, with room either side
static constexpr float    MAX_G      = 26.0f;
static constexpr float    ZERO_G     = 0.5f;    // |w| below this = tared
static constexpr float    STEADY_G   = 0.15f;   // packet-to-packet wobble while settled
static constexpr uint32_t STEADY_MS  = 1500;    // settled this long = a plateau
static constexpr float    LIFT_G     = -5.0f;   // reading after the cup comes off
static constexpr uint32_t LIFT_MS    = 4000;    // lift must follow the plateau within this
static constexpr uint32_t EXPIRE_MS  = 20 * 60 * 1000;

static uint32_t g_lastSeq = 0;
static bool     g_inShot = false;
static bool     g_zeroSeen = false;     // tared since the last shot
static float    g_prevW = NAN;
static uint32_t g_steadySince = 0;      // start of the current settled run
static float    g_plateauW = NAN;       // last qualifying plateau
static uint32_t g_plateauAt = 0;        // when it was last confirmed
static volatile bool  g_pending = false;
static volatile float g_value = 0;
static uint32_t g_capturedAt = 0;

bool pending() { return g_pending; }
float value()  { return g_value; }

float take() {
  if (!g_pending) return -1;
  g_pending = false;
  return g_value;
}

void shotStarted() {
  g_inShot = true;
  g_zeroSeen = false; g_plateauW = NAN; g_steadySince = 0; g_prevW = NAN;
}

void shotEnded() { g_inShot = false; }

void tick() {
  if (g_pending && millis() - g_capturedAt > EXPIRE_MS) {
    g_pending = false;
    Serial.println("[dose] expired");
  }
  uint32_t s = scale::seq();
  if (s == g_lastSeq) return;
  g_lastSeq = s;
  if (g_inShot || !scale::live()) return;

  float w = scale::weight();
  uint32_t now = millis();

  if (fabsf(w) < ZERO_G) g_zeroSeen = true;

  bool steady = !isnan(g_prevW) && fabsf(w - g_prevW) < STEADY_G;
  if (!steady) g_steadySince = now;
  g_prevW = w;

  if (g_zeroSeen && steady && w >= MIN_G && w <= MAX_G &&
      now - g_steadySince >= STEADY_MS) {
    g_plateauW = w;                 // the latest settled reading wins (beans topped up)
    g_plateauAt = now;
  }

  if (!isnan(g_plateauW) && w < LIFT_G) {
    if (now - g_plateauAt <= LIFT_MS) {
      g_value = roundf(g_plateauW * 10) / 10;
      g_pending = true;
      g_capturedAt = now;
      Serial.printf("[dose] %.1f g\n", g_value);
    }
    g_plateauW = NAN;
    g_zeroSeen = false;             // the next dose needs its own tare
  }
}

}  // namespace dose
