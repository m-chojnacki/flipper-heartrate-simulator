# HR Simulator (Flipper Zero)

Makes a Flipper look like a BLE heart rate strap (standard Heart Rate Service `0x180D`), for testing iOS/Android apps without wearing one.

Advertises as `HR <flipper name>` with:

- Heart Rate Service `0x180D`
  - Heart Rate Measurement `0x2A37` (notify, 1 Hz): uint8 BPM, sensor contact bits, optional RR intervals
  - Body Sensor Location `0x2A38` (read): chest
- Battery Service `0x180F` (real Flipper battery level, notifies on change)
- Device Information `0x180A` (manufacturer, model, firmware revision)

No pairing or bonding, same as most real straps. Every characteristic is readable without encryption.
The stock Flipper battery/device info services are deliberately not used: they require an
authenticated read, which makes iOS show a pairing prompt.

## Build / install

Built against the Unleashed SDK (`ufbt update --index-url=https://up.unleashedflip.com/directory.json`).
Rebuild after every firmware update, since the FAP API version must match.

```sh
ufbt            # build -> dist/hr_sim.fap
ufbt launch     # install over USB and start it on the Flipper
```

## Controls

| Button | Action |
|---|---|
| Up / Down | target BPM +1 (hold: +5 repeating). Manual and Wander only |
| Left / Right | switch mode: Manual, Wander, Workout |
| OK | pause / resume notifications (simulates a stalled stream; link stays up) |
| hold OK | sensor contact: n/a, off, on |
| hold Left | RR intervals on / off |
| Back | exit and restore the Flipper's normal Bluetooth |

Modes:

- **Manual** - sends exactly the set BPM
- **Wander** - random walk around the set BPM
- **Workout** - 12 min loop: warmup 75 to 130, 4x (1 min at 165 / 1 min at 125), cooldown to 80

Screen header shows the link state: **Advertising**, **Connected**, or **Subscribed** (the client
enabled notifications on `0x2A37`). The `#` counter counts measurements sent while subscribed.

## Notes

- `ufbt launch` can't close a running copy of the app. Press Back on the Flipper first.
- This firmware only reports "Connected" through the bt service after *pairing*, so the app
  tracks the link itself from raw HCI events instead.
- While the app runs, the Flipper's normal BLE serial profile is down (the Flipper mobile app disconnects).
- The app uses its own BLE address, so iOS keeps its GATT cache separate from the normal Flipper. If you change the GATT layout, forget the device in iOS or toggle Bluetooth.

## Testing from a Mac

`tools/hr_probe.py` connects, reads everything and prints 8 s of decoded notifications:

```sh
uv run --with bleak python tools/hr_probe.py
```

Only one central can be connected at a time, so disconnect the phone first.
