#include "phonesync.h"
#include "shotlog.h"
#include <NimBLEDevice.h>
#include <ArduinoJson.h>

namespace phonesync {

static const char* SVC_UUID   = "5f0e0001-8b4c-4e1a-9d2f-3c6a7b1e2d40";
static const char* SHOTS_UUID = "5f0e0002-8b4c-4e1a-9d2f-3c6a7b1e2d40";
static const char* ACK_UUID   = "5f0e0003-8b4c-4e1a-9d2f-3c6a7b1e2d40";
static const char* TARGET_UUID = "5f0e0004-8b4c-4e1a-9d2f-3c6a7b1e2d40";
static const char* CURVE_UUID  = "5f0e0005-8b4c-4e1a-9d2f-3c6a7b1e2d40";
static const char* GRIND_UUID  = "5f0e0006-8b4c-4e1a-9d2f-3c6a7b1e2d40";
static const char* BAGS_UUID   = "5f0e0007-8b4c-4e1a-9d2f-3c6a7b1e2d40";
static constexpr size_t PER_READ = 3;        // keeps the value under 512 bytes
static constexpr size_t CURVE_CHUNK = 480;

static NimBLECharacteristic* g_shots = nullptr;
static NimBLECharacteristic* g_bags  = nullptr;
static volatile uint32_t     g_curveId = 0, g_curveOff = 0;   // next curve read
static volatile int          g_peers = 0;

bool connected() { return g_peers > 0; }

static std::string render() {
  JsonDocument d;
  d["v"] = 1;
  d["pending"] = (uint32_t)shotlog::pendingCount();
  JsonArray a = d["shots"].to<JsonArray>();
  for (const auto& s : shotlog::pending(PER_READ)) {
    JsonObject o = a.add<JsonObject>();
    o["id"] = s.id;
    o["t"]  = s.startEpoch;
    o["s"]  = roundf(s.seconds * 10) / 10;
    o["y"]  = s.yield < 0 ? -1.0f : roundf(s.yield * 10) / 10;
    o["c"]  = roundf(s.tempC * 10) / 10;
    o["d"]  = s.dose < 0 ? -1.0f : roundf(s.dose * 10) / 10;
    o["g"]  = roundf(s.target * 10) / 10;
    o["k"]  = s.curveN;
    o["p"]  = s.preMode;
    if (s.grind >= 0) o["gs"] = roundf(s.grind * 10) / 10;
    if (s.bag) o["b"] = s.bag;
    if (s.preMode > 0) {
      o["pi"] = roundf(s.preIn * 10) / 10;
      o["po"] = roundf(s.preOut * 10) / 10;
    }
  }
  std::string out; serializeJson(d, out);
  return out;
}

class ShotsCb : public NimBLECharacteristicCallbacks {
  void onRead(NimBLECharacteristic* c) override { c->setValue(render()); }
};
class AckCb : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c) override {
    std::string v = c->getValue();
    uint32_t id = strtoul(v.c_str(), nullptr, 10);
    if (id) { shotlog::ack(id); publish(); }
  }
};
class ServerCb : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* s) override {
    ++g_peers;
    Serial.printf("[phone] connected (%u shots waiting)\n", (unsigned)shotlog::pendingCount());
    NimBLEDevice::startAdvertising();          // stay discoverable for a reconnect
  }
  void onDisconnect(NimBLEServer*) override {
    if (g_peers > 0) --g_peers;
    Serial.println("[phone] disconnected");
  }
};
// Target yield: the app writes grams ("50" / "50.5"; "0" = none) after tasting;
// reading returns what the Core2 holds.
class TargetCb : public NimBLECharacteristicCallbacks {
  void onRead(NimBLECharacteristic* c) override {
    char b[12]; snprintf(b, sizeof b, "%.1f", shotlog::target()); c->setValue(b);
  }
  void onWrite(NimBLECharacteristic* c) override {
    std::string v = c->getValue();
    shotlog::setTarget(strtof(v.c_str(), nullptr));
  }
};
// Curve: write "<id>:<offset>", then read up to CURVE_CHUNK bytes of that
// shot's curve file from there. A short (or empty) read is the end.
class CurveCb : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c) override {
    std::string v = c->getValue();
    char* end = nullptr;
    g_curveId  = strtoul(v.c_str(), &end, 10);
    g_curveOff = (end && *end == ':') ? strtoul(end + 1, nullptr, 10) : 0;
  }
  void onRead(NimBLECharacteristic* c) override {
    c->setValue(shotlog::curveChunk(g_curveId, g_curveOff, CURVE_CHUNK));
  }
};
// Grind base: the app writes the grind setting the next shot would otherwise
// copy ("2.9"); the Core2 offers picks around it after the beans are weighed.
class GrindCb : public NimBLECharacteristicCallbacks {
  void onRead(NimBLECharacteristic* c) override {
    char b[12]; snprintf(b, sizeof b, "%.1f", shotlog::grindBase()); c->setValue(b);
  }
  void onWrite(NimBLECharacteristic* c) override {
    std::string v = c->getValue();
    shotlog::setGrindBase(strtof(v.c_str(), nullptr));
  }
};
// Open bags: the app writes the list; reading (or the notify) gives the bag
// picked on the Core2 for the app to make active.
static void setBagValue(NimBLECharacteristic* c) {
  char b[12]; snprintf(b, sizeof b, "%u", (unsigned)shotlog::pickedBag()); c->setValue(b);
}
class BagsCb : public NimBLECharacteristicCallbacks {
  void onRead(NimBLECharacteristic* c) override { setBagValue(c); }
  void onWrite(NimBLECharacteristic* c) override {
    std::string v = c->getValue();
    shotlog::setBags(v.c_str());
  }
};
static BagsCb   g_bagsCb;
static GrindCb  g_grindCb;
static TargetCb g_targetCb;
static CurveCb  g_curveCb;
static ShotsCb  g_shotsCb;
static AckCb    g_ackCb;
static ServerCb g_serverCb;

void begin() {
  NimBLEServer* srv = NimBLEDevice::createServer();
  srv->setCallbacks(&g_serverCb);
  srv->advertiseOnDisconnect(true);
  NimBLEService* svc = srv->createService(SVC_UUID);
  g_shots = svc->createCharacteristic(SHOTS_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  g_shots->setCallbacks(&g_shotsCb);
  g_shots->setValue(render());
  NimBLECharacteristic* ack = svc->createCharacteristic(ACK_UUID, NIMBLE_PROPERTY::WRITE);
  ack->setCallbacks(&g_ackCb);
  NimBLECharacteristic* tgt = svc->createCharacteristic(TARGET_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE);
  tgt->setCallbacks(&g_targetCb);
  NimBLECharacteristic* crv = svc->createCharacteristic(CURVE_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE);
  crv->setCallbacks(&g_curveCb);
  NimBLECharacteristic* grd = svc->createCharacteristic(GRIND_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE);
  grd->setCallbacks(&g_grindCb);
  g_bags = svc->createCharacteristic(BAGS_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::NOTIFY);
  g_bags->setCallbacks(&g_bagsCb);
  shotlog::onBagPicked([]{ setBagValue(g_bags); g_bags->notify(); });
  svc->start();

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->addServiceUUID(SVC_UUID);       // iOS background scans filter on this
  adv->setScanResponse(true);          // name goes in the scan response
  adv->start();
  Serial.println("[phone] advertising for the Dial-In app");
}

void publish() {
  if (!g_shots) return;
  g_shots->setValue(render());
  g_shots->notify();
}

}  // namespace phonesync
