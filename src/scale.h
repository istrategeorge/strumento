#pragma once
#include <Arduino.h>

// Bookoo Themis (Ultra / Mini) scale over Bluetooth — open protocol:
// https://github.com/BooKooCode/OpenSource/blob/main/bookoo_mini_scale/protocols.md
// Service 0x0FFE; characteristic 0xFF11 notifies 20-byte weight packets
// (weight in 0.01 g, big-endian, sign byte, XOR checksum) about 10× a second.
//
// Driven from the lmble task (shares its NimBLE stack); everything here is
// read-only for other tasks.
namespace scale {

// lmble task: find / connect / reconnect. mayScan=false while the pump runs —
// a scan blocks the task for seconds and would delay the shot timer.
void tick(bool mayScan);
bool live();                  // connected and streaming
float weight();               // grams (latest packet)
uint32_t weightAgeMs();       // ms since that packet; large = stale
int8_t battery();             // %, -1 unknown

// lmble task: mirror the shot on the scale's own display. Start = restart the
// timer from zero and tare (one command); stop = stop the timer. Returns false when the
// scale isn't connected (nothing sent).
bool shotStart();
void shotStop();

}  // namespace scale
