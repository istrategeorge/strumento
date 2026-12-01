#include "scale.h"
#include <NimBLEDevice.h>

namespace scale {

static const NimBLEUUID SVC   ((uint16_t)0x0FFE);
static const NimBLEUUID WEIGHT((uint16_t)0xFF11);
static const NimBLEUUID CMD   ((uint16_t)0xFF12);

static NimBLEClient*     g_client  = nullptr;
static NimBLERemoteCharacteristic* g_cmd = nullptr;
static volatile bool     g_live    = false;
static volatile bool     g_dropped = false;
static volatile float    g_weight  = 0;
static volatile uint32_t g_at      = 0;      // millis() of the last good packet
static volatile int8_t   g_batt    = -1;
static NimBLEAddress     g_addr;
static bool              g_haveAddr = false;
static uint32_t          g_nextTry  = 0;

bool live()             { return g_live; }
float weight()          { return g_weight; }
uint32_t weightAgeMs()  { return g_at ? millis() - g_at : UINT32_MAX; }
int8_t battery()        { return g_batt; }

// 03 0B | timer ms (3..4) | unit | sign | ? | weight×100 (8..9) | flow sign | ? |
// flow | battery (13) | … | XOR checksum (19)
static void onNotify(NimBLERemoteCharacteristic*, uint8_t* p, size_t n, bool) {
  if (n != 20 || p[0] != 0x03 || p[1] != 0x0B) return;
  uint8_t x = 0;
  for (size_t i = 0; i < 19; ++i) x ^= p[i];
  if (x != p[19]) return;
  float w = ((p[8] << 8) | p[9]) / 100.0f;
  if (p[6] == '-') w = -w;
  g_weight = w;
  g_batt   = (int8_t)p[13];
  g_at     = millis();
}

class Cb : public NimBLEClientCallbacks {
  void onDisconnect(NimBLEClient*) override { g_dropped = true; }
};
static Cb g_cb;

static bool find() {
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  scan->setInterval(97); scan->setWindow(37);
  NimBLEScanResults r = scan->start(3, false);
  bool found = false;
  for (int i = 0; i < r.getCount(); ++i) {
    NimBLEAdvertisedDevice d = r.getDevice(i);
    String name = d.getName().c_str();
    if (name.startsWith("BOOKOO")) {
      g_addr = d.getAddress(); found = true;
      Serial.printf("[scale] found %s (%s) rssi %d\n", name.c_str(),
                    g_addr.toString().c_str(), d.getRSSI());
      break;
    }
  }
  scan->clearResults();
  return found;
}

static bool connect() {
  if (!g_client) {
    g_client = NimBLEDevice::createClient();
    g_client->setClientCallbacks(&g_cb, false);
    g_client->setConnectTimeout(6);
  }
  g_dropped = false;
  if (!g_client->connect(g_addr)) return false;
  NimBLERemoteService* s = g_client->getService(SVC);
  NimBLERemoteCharacteristic* w = s ? s->getCharacteristic(WEIGHT) : nullptr;
  if (!w || !w->subscribe(true, onNotify, false)) { g_client->disconnect(); return false; }
  g_cmd = s->getCharacteristic(CMD);       // optional: weight still works without it
  return true;
}

// 03 0A | command | 00 00 | XOR of the first five bytes
static bool send(uint8_t op) {
  if (!g_live || !g_cmd) return false;
  uint8_t m[6] = {0x03, 0x0A, op, 0x00, 0x00, 0};
  for (int i = 0; i < 5; ++i) m[5] ^= m[i];
  // The scale only takes acknowledged writes: one round trip, ~50 ms.
  return g_cmd->writeValue(m, sizeof m, true);
}

// 0x07 "tare and start timer" also restarts the timer from zero (checked on a
// Themis Ultra), so one write covers the whole paddle-up sequence.
static constexpr uint8_t OP_TARE_AND_START = 0x07, OP_TIMER_STOP = 0x05;

bool shotStart() {
  bool ok = send(OP_TARE_AND_START);
  if (ok) Serial.println("[scale] tare + timer start");
  return ok;
}

void shotStop() {
  if (send(OP_TIMER_STOP)) Serial.println("[scale] timer stopped");
}

void tick(bool mayScan) {
  if (g_live && (g_dropped || !g_client->isConnected())) {
    g_live = false; g_at = 0; g_cmd = nullptr;
    Serial.println("[scale] disconnected");
    g_nextTry = millis() + 3000;
  }
  if (g_live || !mayScan || millis() < g_nextTry) return;
  // The scale is off most of the day: a short scan every 20 s is enough to
  // pick it up within a few seconds of switching it on.
  if (!g_haveAddr) g_haveAddr = find();
  if (!g_haveAddr) { g_nextTry = millis() + 20000; return; }
  if (connect()) {
    g_live = true;
    Serial.println("[scale] LIVE");
  } else {
    g_haveAddr = false;                      // off again, or another app holds it
    g_nextTry = millis() + 20000;
  }
}

}  // namespace scale
