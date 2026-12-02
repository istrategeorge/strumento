#!/usr/bin/env python3
"""Regenerate sdkconfig.defaults: python tools/mksdkconfig.py sdkconfig.defaults"""
import re, sys, os
src = os.path.expanduser("~/.platformio/packages/framework-arduinoespressif32/tools/sdk/esp32/sdkconfig")
out = sys.argv[1]
override = {
  # Core2 ships ESP32-D0WDQ6-V3 (rev 3): the PSRAM cache bug is fixed in silicon,
  # so drop the workaround (moves ~13 KB of libc out of IRAM).
  "CONFIG_ESP32_REV_MIN_0": None, "CONFIG_ESP32_REV_MIN_3": "y",
  "CONFIG_SPIRAM_CACHE_WORKAROUND": None,
  # BLE controller only; NimBLE-Arduino brings its own host stack.
  "CONFIG_BTDM_CTRL_MODE_BTDM": None, "CONFIG_BTDM_CTRL_MODE_BLE_ONLY": "y",
  "CONFIG_BT_BLUEDROID_ENABLED": None, "CONFIG_BT_CONTROLLER_ONLY": "y",
  "CONFIG_BT_CLASSIC_ENABLED": None, "CONFIG_BT_SPP_ENABLED": None,
  "CONFIG_BLE_MESH": None,   # needs a built-in host stack; unused
  # 16 MB flash
  "CONFIG_ESPTOOLPY_FLASHSIZE_4MB": None, "CONFIG_ESPTOOLPY_FLASHSIZE_16MB": "y",
  "CONFIG_ESPTOOLPY_FLASHSIZE": '"16MB"',
  # TLS buffers in PSRAM: each session needs ~40 KB, and with the cloud
  # WebSocket plus three Bluetooth links internal RAM can't fit a second one
  # (REST polls and update checks failed with "SSL - Memory allocation failed").
  "CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC": None, "CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC": "y",
}
lines = []
for l in open(src, encoding="utf-8"):
    m = re.match(r'^(?:# )?(CONFIG_[A-Z0-9_]+)(?:=| is not set)', l)
    if m and m.group(1) in override: continue
    if l.startswith("# Automatically generated") or l.startswith("# Espressif IoT"): continue
    lines.append(l)
hdr = ("# Strumento - ESP-IDF config for the Arduino-as-component build.\n"
       "# Generated from arduino-esp32 2.0.17's own tools/sdk/esp32/sdkconfig, with the\n"
       "# overrides at the bottom (BLE + WiFi must fit in IRAM). Regenerate rather than hand-edit.\n\n")
tail = "\n# -- Strumento overrides --\n" + "".join(
    (f"{k}={v}\n" if v else f"# {k} is not set\n") for k, v in override.items())
open(out, "w", newline="\n").write(hdr + "".join(lines) + tail)
print("wrote", out, len(lines), "lines")
