#include "storage.h"
#include <string.h>

Settings settings;
static SemaphoreHandle_t s_mtx = nullptr;
static inline void take(){ if(!s_mtx) s_mtx=xSemaphoreCreateMutex();
                           xSemaphoreTake(s_mtx,portMAX_DELAY); }
static inline void give(){ xSemaphoreGive(s_mtx); }

void Settings::load() {
  take();
  p_.begin("lm", false);
  wifiSsid = p_.getString("ws", cfg::DEF_WIFI_SSID);
  wifiPass = p_.getString("wp", cfg::DEF_WIFI_PASS);
  lmUser   = p_.getString("lu", cfg::DEF_LM_USER);
  lmPass   = p_.getString("lp", cfg::DEF_LM_PASS);
  lmSerial = p_.getString("ls", cfg::DEF_LM_SERIAL);
  bleToken = p_.getString("bk", "");
  darkMode   = p_.getBool("dm", false);
  fahrenheit = p_.getBool("fh", false);
  timeZoneIndex = p_.getUChar("tz", cfg::DEF_TIME_ZONE_INDEX);
  if (timeZoneIndex >= cfg::TIME_ZONE_COUNT) timeZoneIndex = cfg::DEF_TIME_ZONE_INDEX;
  shotHoldIndex = p_.getUChar("sh", cfg::DEF_SHOT_HOLD_INDEX);
  if (shotHoldIndex >= cfg::SHOT_HOLD_COUNT) shotHoldIndex = cfg::DEF_SHOT_HOLD_INDEX;
  dimSec     = p_.getUChar("ds", 30);
  sleepMin   = p_.getUChar("sm", 2);
  bleTimer   = p_.getBool("bt", true);
  yieldAlert = p_.getBool("ya", true);
  bfEvery    = p_.getUChar("be", 40);
  flipScreen = p_.getBool("fs", false);
  instId   = p_.getString("iid", "");
  size_t n = p_.getBytes("epk", ecPriv, sizeof ecPriv);
  ecPrivValid = (n == sizeof ecPriv);
  p_.end();
  give();
}

void Settings::save() {
  take();
  p_.begin("lm", false);
  p_.putString("ws", wifiSsid);
  p_.putString("wp", wifiPass);
  p_.putString("lu", lmUser);
  p_.putString("lp", lmPass);
  p_.putString("ls", lmSerial);
  p_.putString("bk", bleToken);
  p_.putBool  ("dm", darkMode);
  p_.putBool  ("fh", fahrenheit);
  p_.putUChar ("tz", timeZoneIndex);
  p_.putUChar ("sh", shotHoldIndex);
  p_.putUChar ("ds", dimSec);
  p_.putUChar ("sm", sleepMin);
  p_.putBool  ("bt", bleTimer);
  p_.putBool  ("ya", yieldAlert);
  p_.putUChar ("be", bfEvery);
  p_.putBool  ("fs", flipScreen);
  p_.putString("iid", instId);
  if (ecPrivValid) p_.putBytes("epk", ecPriv, sizeof ecPriv);
  p_.end();
  give();
}

void Settings::factoryReset() {
  p_.begin("lm", false);
  p_.clear();
  p_.end();
  memset(ecPriv, 0, sizeof ecPriv);
  ecPrivValid = false;
  instId = "";
  load();
}
