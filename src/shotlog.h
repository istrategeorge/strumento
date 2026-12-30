#pragma once
#include <Arduino.h>
#include <functional>
#include <string>
#include <vector>

// Finished espresso shots waiting to be picked up by the Dial-In app.
//
// Shot boundaries come only from the machine (Bluetooth shot counter): paddle
// up → start, paddle down → stop. The scale is only *read* inside that window,
// so weighing beans, flushes and backflush never become shots.
//   yield = (highest weight from start until 3 s after stop) − weight at start
// At paddle up the scale is also tared and its timer started (paddle down stops
// it); the starting weight is then read once the tare has landed (~1 s). This
// also works when the cup wasn't tared, and survives lifting the cup right
// after the shot.
//
// Each shot also carries the dose weighed beforehand (dose.h), the target
// yield set in the Dial-In app, and a weight/flow curve (4 samples a second,
// kept in SPIFFS until the app has it). The queue lives in NVS, so it
// survives power-off.
namespace shotlog {

struct Shot {
  uint32_t id;          // monotonic, never reused on this device
  uint32_t startEpoch;  // UTC seconds; 0 = clock wasn't set
  float    seconds;     // machine's own shot time
  float    yield;       // grams; < 0 = no usable weight
  float    tempC;       // coffee boiler target at the time
  float    dose;        // grams weighed before the shot; < 0 = none
  float    target;      // target yield in force; 0 = none
  uint16_t curveN;      // samples in the stored curve; 0 = none
  int8_t   preMode;     // pre-brew in force: 0 off, 1 pre-brewing, 2 pre-infusion; -1 = unknown
  uint8_t  _pad;
  float    preIn;       // pre-brew seconds In / Out, as the machine's settings name them
  float    preOut;
  float    grind;       // grind setting picked on the Core2 for this shot; < 0 = none
  uint32_t bag;         // key of the coffee bag picked on the Core2; 0 = the app's active bag
};

static constexpr uint16_t CURVE_INTERVAL_MS = 250;

void begin();                         // load the queue (after settings.load())
void fsBegin();                       // lmble task: mount SPIFFS (formats on first boot)
// lmble task:
void start();                         // brewing began (not backflush)
void stop(float machineSeconds);      // brewing stopped (shot, not flush)
void cancel();                        // flush / backflush / link lost
void tick();                          // sample the scale, finalize after the settle window
void backflushed();                   // a backflush ran: restart the shot count
// any task:
std::vector<Shot> pending(size_t max);   // oldest first
void ack(uint32_t upToId);            // app stored everything ≤ id
size_t pendingCount();
bool recording();                     // between start and finalize
void onQueued(std::function<void()> cb);   // new shot appended

// Curve file of a queued shot: n × {int16 weight 0.1 g, int16 flow 0.01 g/s},
// after a 4-byte header {uint16 n, uint16 interval ms}. Empty = none.
std::string curveChunk(uint32_t id, size_t offset, size_t len);

// Target yield (set by the app) and the alert that fires before it.
void setTarget(float grams);          // 0 = none
float target();
float drip();                         // learned after-drip, grams
float reaction();                     // learned buzz -> paddle-down time, seconds
float yieldNow();                     // grams in the cup during a shot; NAN = unknown
float flowNow();                      // scale's flow during a shot; NAN = unknown
bool alerted();                       // this shot's alert has fired
uint32_t alertSeq();                  // bumps once per shot when it's time to stop

uint16_t shotsSinceBackflush();

// Grind: the app sends the setting the next shot would copy (the base); after
// the beans are weighed the Core2 offers up to 15 steps of 0.1 either side, and the pick goes
// out with the next real shot (flushes don't use it up).
void  setGrindBase(float g);          // from the app; 0 = unknown
float grindBase();                    // 0 = unknown
void  pickGrind(float g);             // NAN = keep the base (clears a pick)
float pickedGrind();                  // NAN = none

// Coffee bags: the app sends its open bags (most recent first) and which one is
// active. Picking another here is told to the app, which makes it the active bag;
// until the app confirms, shots carry the picked bag's key.
struct Bag {
  uint32_t key;                       // the app's identifier, never 0
  float    grind;                     // what the bag's next shot would copy; 0 = unknown
  char     name[24];                  // printable ASCII
};
static constexpr size_t MAX_BAGS = 4;
void setBags(const char* text);       // "<active key>\n" then "<key> <grind> <name>\n" each
std::vector<Bag> bags();
uint32_t currentBag();                // the pick, else the app's active bag; 0 = unknown
uint32_t pickedBag();                 // not confirmed by the app yet; 0 = none
void pickBag(uint32_t key);
void onBagPicked(std::function<void()> cb);

}  // namespace shotlog
