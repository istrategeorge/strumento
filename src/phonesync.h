#pragma once

// Bluetooth service the Dial-In iOS app reads finished shots from.
//
//   service  5f0e0001-8b4c-4e1a-9d2f-3c6a7b1e2d40   (advertised as "Strumento")
//   shots    …0002  read + notify   {"v":1,"pending":N,"shots":[
//                                     {"id":7,"t":<utc s|0>,"s":28.4,"y":36.2|-1,"c":93.0,
//                                      "d":20.0|-1,"g":50.0|0,"k":<curve samples>}, …]}
//                                   up to 3 oldest; notify fires when one is queued
//                                   d dose weighed before, g target in force, k > 0:
//                                   a curve is available on …0005
//                                   gs grind and b bag key, only when picked here
//   ack      …0003  write           "<id>" — app saved every shot ≤ id (fetch the
//                                   curve first: acking deletes it)
//   target   …0004  read + write    target yield in grams, "50.0"; "0" = none
//   curve    …0005  write, then read  write "<id>:<offset>", read ≤480 bytes of
//                                   {uint16 n, uint16 ms} + n × {int16 g×10,
//                                   int16 g/s×100}, little-endian; short read = end
//   grind    …0006  read + write    grind the next shot would copy, "2.9"
//   bags     …0007  read + write + notify
//                                   write the open bags: "<active key>\n" then
//                                   "<key> <grind> <name>\n" for up to 4;
//                                   read / notify the key of a bag picked here that
//                                   the app hasn't made active yet, "0" = none
//
// iOS keeps a pending connection to this service and is woken in the
// background by the notify, so shots reach the phone right after the paddle
// goes down. Undelivered shots stay queued in flash (shotlog) until acked.
namespace phonesync {

void begin();       // lmble task, after NimBLEDevice::init()
void publish();     // queue changed: refresh value + notify
bool connected();   // a phone is connected

}  // namespace phonesync
