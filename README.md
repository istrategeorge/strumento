# Strumento

**The display I always wanted for La Marzocco espresso machines (Linea Mini,
Micra, GS3).** A beautiful little device that adds an analog boiler-temp dial,
shot timer, and easy-to-reach controls for all your machines settings (power,
steam, pre-brew, backflush). To make your own, you just need a ~$50 device and
a USB-C cable. You can then install this firmware directly
[from your browser](https://felixrieseberg.github.io/strumento/).

<p>
  <a href="https://felixrieseberg.github.io/strumento/"><img src="web/img/timer.jpg" alt="Strumento showing the shot timer" width="31%"></a>
  <a href="https://felixrieseberg.github.io/strumento/"><img src="web/img/ready.jpg" alt="Strumento showing the boiler dial" width="31%"></a>
  <a href="https://felixrieseberg.github.io/strumento/"><img src="web/img/settings.jpg" alt="Strumento showing machine settings" width="31%"></a>
</p>

## What this fork adds

This is a fork of [felixrieseberg/strumento](https://github.com/felixrieseberg/strumento).
It adds a direct Bluetooth link to the machine, a Bookoo scale, and automatic
shot logging. Tested on a Linea Micra.

> **The web installer flashes the original firmware, without any of this.**
> To get these features, build and flash from source; see
> [Building this fork](#building-this-fork) below.

**Direct Bluetooth to the machine**
- **Instant shot timer.** The timer starts the moment the paddle moves, from
  the machine's own Bluetooth shot counter instead of a cloud push a few
  seconds later.
- **Live boiler temperature.** The needle shows the actual coffee boiler
  temperature as it heats; a brass dot marks the target.
- **Works without internet.** Power, steam and temperature commands go over
  Bluetooth, and the clock is kept by the Core2's real-time clock. It needs the
  internet once, to fetch the machine's Bluetooth key from La Marzocco; after
  that the key is stored on the device.
- **Wakes on a flush.** Moving the paddle wakes the screen from standby.
- **BT SHOT TIMER** (Settings) turns the direct link off, freeing the
  machine's Bluetooth for the La Marzocco app; the cloud timer takes over.

**Bookoo Themis scale** (Ultra / Mini)
- Connects automatically when the scale is switched on; no pairing.
- During a shot the dial shows the weight in the cup instead of "SECONDS".
- Paddle up zeroes the scale and starts its timer; paddle down stops it.
  (A quick water flush also zeroes it: the machine only reports that a run
  was a flush once it ends.)
- Stats shows the scale's live weight and battery.

**Automatic shot log for the Dial-In app**
- Each shot is saved on the Core2 with its time (from the machine), its yield
  (weight gained in the cup, from the scale) and the boiler temperature.
- The Dial-In iPhone app picks the shots up over Bluetooth, in the background,
  and logs them tagged **Auto**. Shots wait on the Core2 (up to 32, kept
  through power-off) until the phone has them; the home screen shows
  "N TO SYNC" until then.
- Only paddle shots count: weighing beans, flushes and backflushes are never
  logged, and runs under 5 seconds are ignored.
- After the beans are weighed, a pop-up offers grind settings around the last
  one (drag sideways for more). With more than one bag open in Dial-In, it also
  shows the coffee: tap the name to switch to another open bag. Both go out with
  the next shot; the picked bag becomes the active one in the app.

**Fixes**
- La Marzocco's updated privacy policy blocks the cloud API until it's
  accepted, which left the dial blank until the first shot. The device now
  shows a notice and can accept it itself.
- A failed login renewal no longer retries every 4 seconds.

### Building this fork

The Bluetooth stack doesn't fit in the original Arduino build, so this fork
builds Arduino as an ESP-IDF component with a trimmed configuration
(`sdkconfig.defaults`). The first build downloads ESP-IDF 4.4 and takes a
while.

```sh
git clone https://github.com/istrategeorge/strumento.git
cd strumento
python3.11 -m venv .venv            # ESP-IDF 4.4 tooling: Python 3.11 works, 3.14 does not
.venv/bin/pip install platformio    # Windows: .venv\Scripts\pip
.venv/bin/pio run -e m5core2 -t upload --upload-port <port>
```

`<port>` is the Core2's serial port, e.g. `COM3` on Windows or
`/dev/cu.usbserial-…` on macOS. Your settings (WiFi, La Marzocco login) and the
saved Bluetooth key survive reflashing.

## Making your own

I built this on a $50
[M5Stack Core2](https://shop.m5stack.com/products/m5stack-core2-esp32-iot-development-kit)
because it's a tidy package, but the firmware isn't married to it. It's
written against [M5Unified](https://github.com/m5stack/M5Unified), so other
boards in that family (Core2 v1.1, CoreS3, Tough) should work with at most a
`platformio.ini` board swap. If you want to port it to something else
entirely, the actual requirements are:

- ESP32 with WiFi and PSRAM
- A 320×240 touch display that LovyanGFX can drive
- ~2 MB of flash for the firmware

The pre-built web installer image is Core2-only; anything else means building
from source ([BUILDING.md](BUILDING.md)).

You also need the **La Marzocco app account** you already have (the
email/password you use in the official app, with your machine paired) and a
desktop running **Chrome or Edge** for the web installer.

### Install

1. Plug the Core2 into your computer over USB-C.
2. Open the **[web installer](https://felixrieseberg.github.io/strumento/)** in
   Chrome or Edge.
3. Click **Connect**, pick the `USB Single Serial` / `CP2104` port, then
   **Install Strumento**. Takes about 90 seconds.

(Want to build it yourself? See [BUILDING.md](BUILDING.md).)

### First boot

The device will land on the Setup screen. Tap each row and type your WiFi name
+ password, then your La Marzocco email + password. Leave the serial blank to
auto-discover. Tap Reconnect and you're done — the boiler dial goes live within
a few seconds, and pulling the paddle flips to the shot timer.

Credentials are stored on the device and only used to log into your Wifi
network and La Marzocco's cloud.

## Supported machines

| Machine | Status |
|---|---|
| Linea Mini | Fully tested |
| Linea Mini R | Expected to work |
| Linea Micra | Expected to work |
| GS3 AV | Untested |
| GS3 MP | Untested |

Open an issue with your model if something's off.

## License

MIT — see [LICENSE](LICENSE). Not affiliated with or endorsed by La Marzocco
S.r.l.
