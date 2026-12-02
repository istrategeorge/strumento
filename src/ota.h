#pragma once
#include <Arduino.h>
#include <functional>

// Firmware updates over WiFi from this fork's GitHub Pages site, which the
// deploy workflow fills on every push to main:
//   <cfg::OTA_BASE>version.txt   the build's version (YYMMDD-<sha>, as version.h)
//   <cfg::OTA_BASE>firmware.bin  the app image
// Checked once a day; Settings → UPDATE checks now, a second tap installs.
// Driven from the cloud task (it owns WiFi and the TLS budget).
namespace ota {

enum class Status : uint8_t { Idle, Checking, UpToDate, Available, Installing, Failed };

// cloud task, WiFi up. freeNetwork() drops the cloud WebSocket so the download
// has the memory for its own TLS session; changed() redraws the UI.
void tick(const std::function<void()>& freeNetwork, const std::function<void()>& changed);

// UI: check now; when an update is already known, install it.
void request();

Status status();
String available();     // version on offer (Available)
int progress();         // 0–100 while Installing

}  // namespace ota
