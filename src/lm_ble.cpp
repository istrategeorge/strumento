#include "lm_ble.h"
#include "lm_cloud.h"
#include "storage.h"
#include "scale.h"
#include "shotlog.h"
#include "phonesync.h"

#include <NimBLEDevice.h>
#include <ArduinoJson.h>

namespace lmble {

static const char* SVC_UUID  = "d30a7847-e12b-09a8-b04b-8e0922a9abab";
static const char* AUTH_UUID = "0d0b7847-e12b-09a8-b04b-8e0922a9abab";
static const char* SHOT_UUID = "0e0b7847-e12b-09a8-b04b-8e0922a9abab";
static const char* CMD_UUID  = "0b0b7847-e12b-09a8-b04b-8e0922a9abab";   // write cmd, read status
static const char* READ_UUID = "0a0b7847-e12b-09a8-b04b-8e0922a9abab";   // write name, read value
static const char* KEY_UUID  = "0c0b7847-e12b-09a8-b04b-8e0922a9abab";   // only in pairing mode
static volatile const char* g_status = "off";             // for the Stats screen
static NimBLERemoteCharacteristic* g_readChr = nullptr;  // valid while live

// One command in flight at a time (only the cloud task sends them).
struct Cmd { char json[160]; };
static QueueHandle_t     g_cmds;
static SemaphoreHandle_t g_cmdDone;
static volatile bool     g_cmdOk = false;
static NimBLERemoteCharacteristic* g_cmdChr = nullptr;   // valid while live

// Target + flags, written by the cloud/UI tasks, read by the BLE task.
static SemaphoreHandle_t g_mtx;
static String            g_serial, g_token;
static volatile bool     g_enabled = true;
static volatile bool     g_live    = false;
static volatile bool     g_dropped = false;   // set by the disconnect callback

// Notifications arrive on the NimBLE host task; copy them into a queue and
// parse on our own task so the host is never blocked on the state lock.
struct Note { uint16_t len; char buf[600]; };
static QueueHandle_t g_notes;
static volatile bool g_skipReplay = false;   // machine replays its last message on subscribe

bool live() { return g_live; }
const char* status() { return (const char*)g_status; }

bool command(const char* json) {
  if (!g_live || !g_cmds) return false;
  Cmd c{}; strlcpy(c.json, json, sizeof c.json);
  xSemaphoreTake(g_cmdDone, 0);                 // clear a stale completion
  if (xQueueSend(g_cmds, &c, 0) != pdTRUE) return false;
  if (xSemaphoreTake(g_cmdDone, pdMS_TO_TICKS(4000)) != pdTRUE) return false;
  return g_cmdOk;
}

// BLE task: write the command (NUL-terminated, like the official app), then
// read the status object back from the same characteristic.
static bool runCommand(const Cmd& c) {
  if (!g_cmdChr) return false;
  size_t n = strlen(c.json) + 1;                // include the trailing \0
  if (!g_cmdChr->writeValue((const uint8_t*)c.json, n, true)) return false;
  std::string r = g_cmdChr->readValue();
  JsonDocument d;
  if (deserializeJson(d, r.data(), r.size())) {
    Serial.printf("[ble] cmd status unreadable: %.80s\n", r.c_str());
    return false;
  }
  const char* st = d["status"] | "";
  if (strcasecmp(st, "success") != 0)
    Serial.printf("[ble] cmd status %s: %s\n", st, (const char*)(d["message"] | ""));
  return strcasecmp(st, "success") == 0;
}
void setEnabled(bool on) { g_enabled = on; }
void setTarget(const String& serial, const String& token) {
  xSemaphoreTake(g_mtx, portMAX_DELAY);
  g_serial = serial; g_token = token;
  xSemaphoreGive(g_mtx);
}

static void setLive(bool on) {
  if (g_live == on) return;
  g_live = on;
  Serial.printf("[ble] %s\n", on ? "LIVE — shot timer over Bluetooth" : "down — cloud timer");
  lmcloud::bleLink(on);
}

static void onNotify(NimBLERemoteCharacteristic*, uint8_t* data, size_t len, bool) {
  if (g_skipReplay) { g_skipReplay = false; return; }
  static Note n;                          // host task only — single writer
  if (len >= sizeof n.buf) { Serial.printf("[ble] drop %u-byte note\n", (unsigned)len); return; }
  memcpy(n.buf, data, len); n.buf[len] = 0; n.len = len;
  xQueueSend(g_notes, &n, 0);
}

class ClientCb : public NimBLEClientCallbacks {
  void onDisconnect(NimBLEClient*) override { g_dropped = true; }
};
static ClientCb g_clientCb;

static void handle(const Note& n) {
  JsonDocument d;
  if (deserializeJson(d, n.buf, n.len)) return;
  if (!d["BrewingStartedGroup1DoseIndex"].isNull()) {
    Serial.println("[ble] brew start");
    shotlog::start();                     // flush / backflush cancel it below
    lmcloud::bleBrewUpdate(0, false);
  }
  if (!d["BrewingUpdateGroup1Time"].isNull()) {
    bool backflush = d["BrewingUpdateGroup1Backflush"] | false;
    if (backflush) { shotlog::cancel(); shotlog::backflushed(); }
    lmcloud::bleBrewUpdate(d["BrewingUpdateGroup1Time"].as<float>(), backflush);
  }
  if (!d["BrewingStoppedGroup1Time"].isNull()) {
    float t = d["BrewingStoppedGroup1Time"].as<float>();
    Serial.printf("[ble] brew stop %.2fs (%s)\n", t,
                  (const char*)(d["BrewingStoppedGroup1StopReason"] | "?"));
    shotlog::stop(t);
    lmcloud::bleBrewStop(t, false);
  }
  if (!d["FlushStoppedGroup1Time"].isNull()) {
    float t = d["FlushStoppedGroup1Time"].as<float>();
    Serial.printf("[ble] flush stop %.2fs\n", t);
    shotlog::cancel();
    lmcloud::bleBrewStop(t, true);
  }
  if (d["MachineMode"].is<const char*>()) {
    Serial.printf("[ble] mode %s\n", d["MachineMode"].as<const char*>());
    lmcloud::bleMachineMode(d["MachineMode"].as<const char*>());
  }
  if (!d["CoffeeBoiler1UpdateTemperature"].isNull()) {
    float c = d["CoffeeBoiler1UpdateTemperature"].as<float>();
    Serial.printf("[ble] coffee boiler %.1f C\n", c);
    lmcloud::bleCoffeeTemp(c);
  }
}

// Read one machine setting: write its name (NUL-terminated) to the read
// characteristic, read back NUL-terminated JSON.
static bool readSetting(const char* name, JsonDocument& out) {
  if (!g_readChr) return false;
  if (!g_readChr->writeValue((const uint8_t*)name, strlen(name) + 1, true)) return false;
  std::string r = g_readChr->readValue();
  size_t n = strnlen(r.data(), r.size());
  return !deserializeJson(out, r.data(), n);
}

// Pull power mode + boilers so the screen is right without the cloud.
static void syncState() {
  JsonDocument m;
  if (readSetting("machineMode", m) && m.is<const char*>())
    lmcloud::bleMachineMode(m.as<const char*>());
  JsonDocument b;
  if (readSetting("boilers", b)) {
    float target = 0, current = 0; int steam = -1;
    for (JsonObjectConst o : b.as<JsonArrayConst>()) {
      const char* id = o["id"] | "";
      if (!strcmp(id, "CoffeeBoiler1")) { target = o["target"] | 0.f; current = o["current"] | 0.f; }
      if (!strcmp(id, "SteamBoiler"))   steam = (o["isEnabled"] | false) ? 1 : 0;
    }
    lmcloud::bleBoilers(target, current, steam);
  }
}

// Scan for "<MODEL>_<serial>", e.g. MICRA_MR040378. Cached once found.
static bool findMachine(const String& serial, NimBLEAddress& out) {
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  scan->setInterval(97); scan->setWindow(37);   // leave airtime for WiFi
  scan->setMaxResults(0xFF);                    // the scale's background scan keeps none
  NimBLEScanResults r = scan->start(6, false);
  String suffix = "_" + serial;
  bool found = false;
  for (int i = 0; i < r.getCount(); ++i) {
    NimBLEAdvertisedDevice d = r.getDevice(i);
    String name = d.getName().c_str();
    if (name.endsWith(suffix)) {
      out = d.getAddress(); found = true;
      Serial.printf("[ble] found %s (%s) rssi %d\n", name.c_str(),
                    out.toString().c_str(), d.getRSSI());
      break;
    }
  }
  scan->clearResults();
  return found;
}

// No key yet and no internet: a machine in Bluetooth pairing mode exposes its
// key on KEY_UUID (pylamarzocco read_token). Grab it and cache it.
static bool tryReadKey(NimBLEClient* c, const NimBLEAddress& addr, const String& serial) {
  if (!c->connect(addr)) return false;
  NimBLERemoteService* svc = c->getService(SVC_UUID);
  NimBLERemoteCharacteristic* k = svc ? svc->getCharacteristic(KEY_UUID) : nullptr;
  String tok;
  if (k) { std::string v = k->readValue(); tok = String(v.c_str()); tok.trim(); }
  c->disconnect();
  if (tok.isEmpty()) return false;
  Serial.println("[ble] read the Bluetooth key from the machine (pairing mode) — saved");
  settings.bleToken = tok; settings.save();
  setTarget(serial, tok);
  return true;
}

static bool connectAndSubscribe(NimBLEClient* c, const NimBLEAddress& addr, const String& token) {
  if (!c->connect(addr)) { Serial.println("[ble] connect failed"); return false; }
  NimBLERemoteService* svc = c->getService(SVC_UUID);
  NimBLERemoteCharacteristic* auth = svc ? svc->getCharacteristic(AUTH_UUID) : nullptr;
  NimBLERemoteCharacteristic* shot = svc ? svc->getCharacteristic(SHOT_UUID) : nullptr;
  if (!auth || !shot) { Serial.println("[ble] shot counter not offered by this machine"); return false; }
  g_cmdChr  = svc->getCharacteristic(CMD_UUID);   // optional: commands fall back to cloud
  g_readChr = svc->getCharacteristic(READ_UUID);  // optional: state then comes from cloud
  if (!auth->writeValue((const uint8_t*)token.c_str(), token.length(), true)) {
    Serial.println("[ble] auth write failed"); return false;
  }
  bool ok = false;
  for (int i = 0; i < 10 && !ok; ++i) {           // machine answers 0x01 when accepted
    if (i) vTaskDelay(pdMS_TO_TICKS(50));
    std::string v = auth->readValue();
    ok = (v.size() == 1 && (uint8_t)v[0] == 0x01);
  }
  if (!ok) { Serial.println("[ble] auth rejected"); return false; }
  g_skipReplay = true;
  if (!shot->subscribe(true, onNotify, true)) { Serial.println("[ble] subscribe failed"); return false; }
  return true;
}

static void task(void*) {
  NimBLEDevice::init("Strumento");        // the name the Dial-In app sees
  NimBLEDevice::setMTU(512);
  shotlog::fsBegin();
  phonesync::begin();
  shotlog::onQueued([]{ phonesync::publish(); });
  NimBLEClient* c = NimBLEDevice::createClient();
  c->setClientCallbacks(&g_clientCb, false);
  c->setConnectTimeout(8);

  NimBLEAddress addr; bool haveAddr = false;
  uint32_t backoff = 5000, nextTry = 0, nextSync = 0;
  for (;;) {
    if (g_live && millis() >= nextSync) { syncState(); nextSync = millis() + 60000; }

    Note n;
    while (xQueueReceive(g_notes, &n, 0) == pdTRUE) handle(n);

    Cmd cmd;
    if (xQueueReceive(g_cmds, &cmd, 0) == pdTRUE) {
      g_cmdOk = g_live && c->isConnected() && runCommand(cmd);
      xSemaphoreGive(g_cmdDone);
    }

    shotlog::tick();
    {  // memory trend: TLS needs ~40 KB in one block, so a slow drain breaks the cloud first
      static uint32_t nextMem = 0;
      if (millis() > nextMem) {
        nextMem = millis() + 5 * 60 * 1000;
        Serial.printf("[mem] heap %u, largest block %u, min ever %u, psram %u\n",
                      ESP.getFreeHeap(), ESP.getMaxAllocHeap(), ESP.getMinFreeHeap(),
                      ESP.getFreePsram());
      }
    }
    bool pumpOn = shotlog::recording() ||
                  lmcloud::state().machine == lmcloud::MachineStatus::Brewing;
    scale::tick(!pumpOn);

    if (g_live && (g_dropped || !c->isConnected() || !g_enabled)) {
      shotlog::cancel();                   // won't hear the stop — don't log a half shot
      if (c->isConnected()) c->disconnect();
      g_cmdChr = nullptr; g_readChr = nullptr;
      setLive(false);
      nextTry = millis() + 1000;           // reconnect fast after a drop
    }

    if (!g_enabled) g_status = "off";
    else if (g_live) g_status = "live";
    if (!g_live && g_enabled && millis() >= nextTry) {
      xSemaphoreTake(g_mtx, portMAX_DELAY);
      String serial = g_serial, token = g_token;
      xSemaphoreGive(g_mtx);
      if (serial.isEmpty()) serial = settings.lmSerial;
      if (serial.isEmpty()) {
        g_status = "no machine";           // first cloud login discovers the serial
        nextTry = millis() + 2000;
      } else {
        scale::pauseScan();                // the machine scan/connect needs the radio
        if (!haveAddr) { g_status = "searching"; haveAddr = findMachine(serial, addr); }
        if (!haveAddr) {
          Serial.println("[ble] machine not in range");
          nextTry = millis() + 15000;
        } else if (token.isEmpty()) {
          // No key: the cloud hands it over on login; offline, the machine
          // gives it out while in Bluetooth pairing mode.
          g_status = "no key";
          if (!tryReadKey(c, addr, serial)) {
            Serial.println("[ble] no Bluetooth key yet — connect to the internet once, "
                           "or put the machine in Bluetooth pairing mode");
            nextTry = millis() + 15000;
          }
        } else {
          g_status = "connecting";
          g_dropped = false;
          if (connectAndSubscribe(c, addr, token)) {
            setLive(true); backoff = 5000;
            nextSync = 0;                  // read mode + boilers right away
          } else {
            g_status = "retrying";
            if (c->isConnected()) c->disconnect();
            nextTry = millis() + backoff;
            backoff = min<uint32_t>(backoff * 2, 60000);
            if (backoff >= 40000) haveAddr = false;   // rescan in case the address moved
          }
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(g_live ? 20 : 100));
  }
}

void begin() {
  g_mtx   = xSemaphoreCreateMutex();
  g_notes = xQueueCreate(6, sizeof(Note));
  g_cmds    = xQueueCreate(1, sizeof(Cmd));
  g_cmdDone = xSemaphoreCreateBinary();
  g_enabled = settings.bleTimer;
  shotlog::begin();
  // Cached key from a previous cloud login: connect straight away, internet or not.
  if (!settings.lmSerial.isEmpty() && !settings.bleToken.isEmpty()) {
    g_serial = settings.lmSerial; g_token = settings.bleToken;
  }
  xTaskCreatePinnedToCore(task, "lmble", 8 * 1024, nullptr, 1, nullptr, 0);
}

}  // namespace lmble
