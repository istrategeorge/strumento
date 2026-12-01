#!/usr/bin/env python3
"""Time a real shot over Bluetooth — does the machine's BLE shot counter beat the cloud?

Fetches the machine's Bluetooth key from your La Marzocco account, subscribes
to the shot-counter characteristic and prints every notification with a local
timestamp. Pull a shot while it runs; Ctrl+C to stop.

  pip install pylamarzocco==2.5.6
  python tools/ble_shot_probe.py              # prompts for email + password
  LM_USER=... LM_PASS=... python tools/ble_shot_probe.py

Close the La Marzocco app on your phone first — the machine may only accept
one Bluetooth connection at a time. Nothing is written to the machine; the
library only authenticates and subscribes. The Bluetooth key is never printed.
"""
import asyncio, getpass, json, os, sys, uuid
from datetime import datetime

from aiohttp import ClientSession
from pylamarzocco import LaMarzoccoBluetoothClient, LaMarzoccoCloudClient
from pylamarzocco.util import generate_installation_key

T0 = datetime.now()

def ts() -> str:
    now = datetime.now()
    return f"{now:%H:%M:%S}.{now.microsecond // 1000:03d}  (+{(now - T0).total_seconds():7.2f}s)"

def log(msg: str) -> None:
    print(f"{ts()}  {msg}", flush=True)

async def main() -> None:
    user = os.environ.get("LM_USER") or input("La Marzocco email: ")
    pwd = os.environ.get("LM_PASS") or getpass.getpass("La Marzocco password: ")
    want_sn = os.environ.get("LM_SN", "")

    # 1. Bluetooth key from the cloud (fresh throwaway installation key)
    async with ClientSession() as session:
        cloud = LaMarzoccoCloudClient(
            username=user, password=pwd,
            installation_key=generate_installation_key(str(uuid.uuid4()).lower()),
            client=session,
        )
        await cloud.async_register_client()
        things = await cloud.list_things()
    if not things:
        sys.exit("No machines on this account.")
    thing = next((t for t in things if t.serial_number == want_sn), things[0])
    token = thing.ble_auth_token
    if not token:
        sys.exit(f"The cloud returned no Bluetooth key for {thing.serial_number}.")
    log(f"got Bluetooth key for {thing.serial_number} from the cloud")

    # 2. Find the machine
    log("scanning for the machine over Bluetooth…")
    devices = await LaMarzoccoBluetoothClient.discover_devices()
    dev = next((d for d in devices if thing.serial_number in (d.name or "")),
               devices[0] if devices else None)
    if dev is None:
        sys.exit("Machine not found over Bluetooth — is it on and in range?")
    log(f"found {dev.name} ({dev.address})")

    client = LaMarzoccoBluetoothClient(ble_device=dev, ble_token=token)

    # Log every raw notification too, before the library's parsing — that's
    # what the firmware would have to decode.
    orig = client._handle_shot_counter_notification
    def raw_tap(ch, data: bytearray) -> None:
        text = bytes(data).strip(b"\x00").decode("utf-8", "replace")
        log(f"raw   {text}")
        orig(ch, data)
    client._handle_shot_counter_notification = raw_tap

    first_brew_seen = False
    def on_shot(u) -> None:
        nonlocal first_brew_seen
        state = getattr(u.state, "name", u.state)
        line = f"SHOT  state={state}"
        if u.timer_value is not None:    line += f"  timer={u.timer_value:.1f}s"
        if u.final_shot_time is not None: line += f"  final={u.final_shot_time:.1f}s"
        if u.stop_reason:                 line += f"  stop={u.stop_reason}"
        log(line)
        if state == "BREWING" and not first_brew_seen and u.timer_value is not None:
            first_brew_seen = True
            log(f">>> first BREWING notification arrived {u.timer_value:.2f}s after the pump "
                f"started (by the machine's own timer)")
        if state != "BREWING":
            first_brew_seen = False

    def on_telemetry(t) -> None:
        parts = []
        if t.coffee_boiler_temperature is not None:
            parts.append(f"coffee={t.coffee_boiler_temperature:.1f}°C")
        if t.steam_boiler_temperature is not None:
            parts.append(f"steam={t.steam_boiler_temperature:.1f}°C")
        if t.machine_mode is not None:
            parts.append(f"mode={getattr(t.machine_mode, 'value', t.machine_mode)}")
        if t.sleep is not None:
            parts.append(f"sleep={t.sleep}")
        if t.machine_statistics is not None:
            parts.append(f"stats={json.dumps(t.machine_statistics)}")
        if parts:
            log("TELE  " + "  ".join(parts))

    def on_conn(up: bool) -> None:
        log("Bluetooth " + ("connected + subscribed" if up else "DISCONNECTED (will retry)"))

    ok = await client.start_shot_counter(on_shot, connection_callback=on_conn,
                                         telemetry_callback=on_telemetry)
    if not ok:
        sys.exit("This machine doesn't expose the shot counter.")
    log("listening — pull a shot now. Ctrl+C to stop.")
    try:
        await asyncio.Event().wait()
    finally:
        await client.disconnect()

if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        print("\nstopped.")
