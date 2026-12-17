#pragma once
#include <Preferences.h>
#include "config.h"

// Thin NVS wrapper holding all user-editable + crypto-persistent state.
struct Settings {
  String wifiSsid, wifiPass;
  String lmUser, lmPass, lmSerial;
  String bleToken;           // machine's Bluetooth key (cloud /things) — cached so
                             // the BLE link works with no internet at boot
  bool   darkMode   = false;
  bool   fahrenheit = false;
  uint8_t timeZoneIndex = cfg::DEF_TIME_ZONE_INDEX;
  uint8_t shotHoldIndex = cfg::DEF_SHOT_HOLD_INDEX;
  uint8_t dimSec    = 30;    // backlight dim after N s idle (0 = never)
  uint8_t sleepMin  = 2;     // AXP power-off after N min idle (0 = never)
  bool   bleTimer   = true;  // shot timer over a direct Bluetooth link
  bool   yieldAlert = true;  // buzz before the target yield (set in Dial-In)
  uint8_t bfEvery   = 40;    // backflush reminder after N shots (0 = off)
  bool   flipScreen = false; // screen (and touch) turned 180°
  // crypto material — generated once, never shown
  String  instId;          // lowercase uuid
  uint8_t ecPriv[32];      // P-256 private scalar (raw big-endian)
  bool    ecPrivValid = false;

  void load();
  void save();
  void factoryReset();

private:
  Preferences p_;
};

extern Settings settings;
