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
static volatile float    g_flow    = 0;
static volatile uint32_t g_at      = 0;      // millis() of the last good packet
static volatile uint32_t g_seq     = 0;
static volatile int8_t   g_batt    = -1;
static NimBLEAddress     g_addr;
static volatile bool     g_found    = false; // set by the scan callback
static bool              g_scanning = false;
static uint32_t          g_nextTry  = 0;

bool live()             { return g_live; }
float weight()          { return g_weight; }
float flow()            { return g_flow; }
uint32_t weightAgeMs()  { return g_at ? millis() - g_at : UINT32_MAX; }
uint32_t seq()          { return g_seq; }
int8_t battery()        { return g_batt; }

// 0-based: 0 03 | 1 0B | 2..4 timer ms | 5 unit | 6 weight sign | 7..9 weight×100 |
// 10 flow sign | 11..12 flow×100 | 13 battery | 14..15 standby | 16 buzzer |
// 17 flow smoothing | 18 reserved | 19 XOR of 0..18
static void onNotify(NimBLERemoteCharacteristic*, uint8_t* p, size_t n, bool) {
  if (n != 20 || p[0] != 0x03 || p[1] != 0x0B) return;
  uint8_t x = 0;
  for (size_t i = 0; i < 19; ++i) x ^= p[i];
  if (x != p[19]) return;
  float w = ((p[7] << 16) | (p[8] << 8) | p[9]) / 100.0f;
  if (p[6] == '-') w = -w;
  float f = ((p[11] << 8) | p[12]) / 100.0f;
  if (p[10] == '-') f = -f;
  g_weight = w;
  g_flow   = f;
  g_batt   = (int8_t)p[13];
  g_at     = millis();
  g_seq    = g_seq + 1;
}

class Cb : public NimBLEClientCallbacks {
  void onDisconnect(NimBLEClient*) override { g_dropped = true; }
};
static Cb g_cb;

// Runs in the NimBLE host task for every advertisement while scanning.
class AdvCb : public NimBLEAdvertisedDeviceCallbacks {
  void onResult(NimBLEAdvertisedDevice* d) override {
    if (g_found || !d->haveName()) return;
    if (strncmp(d->getName().c_str(), "BOOKOO", 6) != 0) return;
    g_addr  = d->getAddress();
    g_found = true;
    Serial.printf("[scale] found %s (%s) rssi %d\n", d->getName().c_str(),
                  g_addr.toString().c_str(), d->getRSSI());
    NimBLEDevice::getScan()->stop();
  }
};
static AdvCb g_advCb;

static void onScanEnd(NimBLEScanResults) { g_scanning = false; }

static void startScan() {
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setAdvertisedDeviceCallbacks(&g_advCb, false);
  scan->setActiveScan(true);                 // the name may be in the scan response
  scan->setMaxResults(0);                    // callback only; keep nothing in RAM
  // 30 ms of every 150 ms: leaves the radio to WiFi and the live connections.
  scan->setInterval(240); scan->setWindow(48);
  // Short runs, cleared in between: during an active scan NimBLE keeps every
  // device whose scan response hasn't arrived, and phones rotate their
  // addresses, so one endless scan slowly ate the heap (~1 KB / 5 min).
  scan->clearResults();
  g_scanning = scan->start(30, onScanEnd, false);
}

void pauseScan() {
  if (!g_scanning) return;
  NimBLEDevice::getScan()->stop();
  g_scanning = false;
  NimBLEDevice::getScan()->setMaxResults(0xFF);   // blocking scans need results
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

void tick(bool mayScan) {
  if (g_live && (g_dropped || !g_client->isConnected())) {
    g_live = false; g_at = 0; g_cmd = nullptr; g_found = false;
    Serial.println("[scale] disconnected");
    g_nextTry = millis() + 1000;
  }
  if (g_live) return;
  if (!mayScan) { pauseScan(); return; }     // no connect attempts mid-shot
  if (millis() < g_nextTry) return;
  if (!g_found) {
    if (!g_scanning) startScan();
    return;
  }
  pauseScan();
  if (connect()) {
    g_live = true;
    Serial.println("[scale] LIVE");
  } else {
    g_found = false;                         // off again, or another app holds it
    g_nextTry = millis() + 3000;
  }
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

}  // namespace scale
