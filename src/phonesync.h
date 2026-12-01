#pragma once

// Bluetooth service the Dial-In iOS app reads finished shots from.
//
//   service  5f0e0001-8b4c-4e1a-9d2f-3c6a7b1e2d40   (advertised as "Strumento")
//   shots    …0002  read + notify   {"v":1,"pending":N,"shots":[
//                                     {"id":7,"t":<utc s|0>,"s":28.4,"y":36.2|-1,"c":93.0}, …]}
//                                   up to 6 oldest; notify fires when one is queued
//   ack      …0003  write           "<id>" — app saved every shot ≤ id
//
// iOS keeps a pending connection to this service and is woken in the
// background by the notify, so shots reach the phone right after the paddle
// goes down. Undelivered shots stay queued in flash (shotlog) until acked.
namespace phonesync {

void begin();       // lmble task, after NimBLEDevice::init()
void publish();     // queue changed: refresh value + notify
bool connected();   // a phone is connected

}  // namespace phonesync
