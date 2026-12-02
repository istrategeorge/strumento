#pragma once
#include <Arduino.h>

// Bean dose from the bean-weighing routine on the same Bookoo scale:
//
//   tare (≈0 g) → beans poured in → steady 14–26 g for ≥1.5 s → cup lifted
//   off (reading drops below zero) ⇒ dose = that steady weight
//
// Only readings outside a shot count, and the tare must come after the last
// shot, so lifting a small yield off the scale after a shot is never taken for
// a dose. The dose is used by the next shot within 20 minutes, then cleared.
// lmble task only, except pending()/value() which any task may read.
namespace dose {

void tick();               // feed new scale packets (call often)
void shotStarted();        // a shot began: stop watching until it ends
void shotEnded();          // the shot is over (finalized or cancelled)
bool pending();            // a fresh dose is waiting for the next shot
float value();             // grams (valid when pending())
float take();              // the waiting dose for this shot, then clear; <0 = none

}  // namespace dose
