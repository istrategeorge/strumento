#include "phonesync.h"
#include "shotlog.h"
#include <NimBLEDevice.h>
#include <ArduinoJson.h>

namespace phonesync {

static const char* SVC_UUID   = "5f0e0001-8b4c-4e1a-9d2f-3c6a7b1e2d40";
static const char* SHOTS_UUID = "5f0e0002-8b4c-4e1a-9d2f-3c6a7b1e2d40";
static const char* ACK_UUID   = "5f0e0003-8b4c-4e1a-9d2f-3c6a7b1e2d40";
static constexpr size_t PER_READ = 6;        // keeps the value well under 512 bytes

static NimBLECharacteristic* g_shots = nullptr;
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
