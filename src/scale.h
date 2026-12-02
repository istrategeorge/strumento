#pragma once
#include <Arduino.h>

// Bookoo Themis (Ultra / Mini) scale over Bluetooth — open protocol:
// https://github.com/BooKooCode/OpenSource/blob/main/bookoo_mini_scale/protocols.md
// Service 0x0FFE; characteristic 0xFF11 notifies 20-byte packets about 10× a
// second: timer, weight (0.01 g), flow rate (0.01 g/s, the number the scale
// shows), battery. Commands go to 0xFF12.
//
// Driven from the lmble task (shares its NimBLE stack); everything here is
// read-only for other tasks.
namespace scale {

// lmble task: find / connect / reconnect. mayScan=false while the pump runs.
// Discovery is a light background scan, so the scale is picked up a few
// seconds after it's switched on without blocking the task.
void tick(bool mayScan);
// lmble task: stop the background scan before a blocking scan of our own.
void pauseScan();
bool live();                  // connected and streaming
float weight();               // grams (latest packet)
float flow();                 // g/s as shown on the scale (latest packet)
uint32_t weightAgeMs();       // ms since that packet; large = stale
uint32_t seq();               // increments with every good packet
int8_t battery();             // %, -1 unknown

// lmble task: mirror the shot on the scale's own display. Start = restart the
// timer from zero and tare (one command); stop = stop the timer. Returns false
// when the scale isn't connected (nothing sent).
bool shotStart();
void shotStop();

}  // namespace scale
