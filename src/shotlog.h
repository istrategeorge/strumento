#pragma once
#include <Arduino.h>
#include <functional>
#include <vector>

// Finished espresso shots waiting to be picked up by the Dial-In app.
//
// Shot boundaries come only from the machine (Bluetooth shot counter): paddle
// up → start, paddle down → stop. The scale is only *read* inside that window,
// so weighing beans, flushes and backflush never become shots.
//   yield = (highest weight from start until 3 s after stop) − weight at start
// At paddle up the scale is also tared and its timer started (paddle down stops
// it); the starting weight is then read once the tare has landed (~1 s).
// which also works when the cup wasn't tared, and survives lifting the cup
// right after the shot. Queue lives in NVS, so it survives power-off.
namespace shotlog {

struct Shot {
  uint32_t id;          // monotonic, never reused on this device
  uint32_t startEpoch;  // UTC seconds; 0 = clock wasn't set
  float    seconds;     // machine's own shot time
  float    yield;       // grams; < 0 = no usable weight
  float    tempC;       // coffee boiler target at the time
};

void begin();                         // load the queue (after settings.load())
// lmble task:
void start();                         // brewing began (not backflush)
void stop(float machineSeconds);      // brewing stopped (shot, not flush)
void cancel();                        // flush / backflush / link lost
void tick();                          // sample the scale, finalize after the settle window
// any task:
std::vector<Shot> pending(size_t max);   // oldest first
void ack(uint32_t upToId);            // app stored everything ≤ id
size_t pendingCount();
bool recording();                     // between start and finalize
void onQueued(std::function<void()> cb);   // new shot appended

}  // namespace shotlog
