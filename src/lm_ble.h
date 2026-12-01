#pragma once
#include <Arduino.h>

// Direct Bluetooth link to the machine's shot counter — sub-second shot
// start/stop, vs. a few seconds via the cloud. Same protocol the official app
// and pylamarzocco use: write the machine's bleAuthToken (from cloud /things)
// to the auth characteristic, expect 0x01 back, then subscribe to the
// shot-counter characteristic, which pushes small JSON objects.
//
// Runs in its own FreeRTOS task. The cloud stays the fallback: whenever this
// link is down, brewing state comes from the cloud as before.
namespace lmble {

void begin();                                         // once, after settings.load()
void setTarget(const String& serial, const String& token);   // from cloud /things
void setEnabled(bool on);                             // Setup toggle
bool live();                                          // subscribed + authenticated
const char* status();                                 // short word for the Stats screen
// Send one machine command, e.g. {"name":"MachineChangeMode","parameter":{...}}.
// Blocks the caller (not the BLE task) until the machine answers or ~4 s pass;
// true only if the machine reported success. Call from the cloud task.
bool command(const char* json);

}  // namespace lmble
