#include "ota.h"
#include "config.h"
#include "ota_ca.h"
#include "version.h"
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>

namespace ota {

static constexpr uint32_t FIRST_CHECK_MS = 2 * 60 * 1000;     // after boot settles
static constexpr uint32_t CHECK_EVERY_MS = 24UL * 60 * 60 * 1000;

static volatile Status g_status = Status::Idle;
static volatile bool   g_wantCheck = false, g_wantInstall = false;
static volatile int    g_progress = 0;
static String          g_avail;
static uint32_t        g_nextCheck = FIRST_CHECK_MS;

Status status()     { return g_status; }
String available()  { return g_avail; }
int progress()      { return g_progress; }

void request() {
  if (g_status == Status::Available) g_wantInstall = true;
  else if (g_status != Status::Checking && g_status != Status::Installing) g_wantCheck = true;
}

// Newer = different build whose commit date isn't older than ours, so a local
// development build is never "updated" back to an older published one.
static bool isNewer(const String& remote) {
  String local = STRUMENTO_VERSION;
  if (remote.length() < 8 || remote == local) return false;
  return remote.substring(0, 6) >= local.substring(0, 6);
}

static bool check(const std::function<void()>& freeNetwork, const std::function<void()>& changed) {
  g_status = Status::Checking; changed();
  (void)freeNetwork;   // TLS lives in PSRAM: a check fits next to the cloud WebSocket
  WiFiClientSecure tls; tls.setCACert(OTA_ROOT_CAS);
  HTTPClient http; http.setTimeout(10000);
  String url = String(cfg::OTA_BASE) + "version.txt";
  bool ok = false;
  if (http.begin(tls, url)) {
    int code = http.GET();
    if (code == 200) {
      String v = http.getString(); v.trim();
      ok = true;
      if (isNewer(v)) { g_avail = v; g_status = Status::Available; }
      else            { g_avail = "";  g_status = Status::UpToDate; }
      Serial.printf("[ota] published %s, running %s\n", v.c_str(), STRUMENTO_VERSION);
    } else {
      Serial.printf("[ota] version check -> %d\n", code);
    }
    http.end();
  }
  if (!ok) g_status = Status::Failed;
  changed();
  return ok;
}

static void install(const std::function<void()>& freeNetwork, const std::function<void()>& changed) {
  g_status = Status::Installing; g_progress = 0; changed();
  freeNetwork();
  delay(200);
  Serial.printf("[ota] installing %s (heap %u)\n", g_avail.c_str(), ESP.getFreeHeap());
  WiFiClientSecure tls; tls.setCACert(OTA_ROOT_CAS);
  httpUpdate.rebootOnUpdate(true);
  httpUpdate.onProgress([&changed](int cur, int total) {
    int p = total > 0 ? (int)(100LL * cur / total) : 0;
    if (p != g_progress) { g_progress = p; changed(); }
  });
  // The download + flash loop keeps core 0 busy for its whole length (~20 s), so
  // the idle task there can't feed the task watchdog, which then aborts after
  // 5 s mid-update. Watch the other core only while it runs.
  disableCore0WDT();
  t_httpUpdate_return r = httpUpdate.update(tls, String(cfg::OTA_BASE) + "firmware.bin");
  enableCore0WDT();
  // Success reboots inside update(); getting here means it didn't happen.
  Serial.printf("[ota] update failed (%d): %s\n", (int)r, httpUpdate.getLastErrorString().c_str());
  g_status = r == HTTP_UPDATE_NO_UPDATES ? Status::UpToDate : Status::Failed;
  changed();
}

void tick(const std::function<void()>& freeNetwork, const std::function<void()>& changed) {
  if (g_wantInstall) {
    g_wantInstall = false;
    install(freeNetwork, changed);
    return;
  }
  if (g_wantCheck || millis() >= g_nextCheck) {
    g_wantCheck = false;
    g_nextCheck = millis() + (check(freeNetwork, changed) ? CHECK_EVERY_MS : 30UL * 60 * 1000);
  }
}

}  // namespace ota
