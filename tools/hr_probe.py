import asyncio, sys
from bleak import BleakScanner, BleakClient

HR_SVC = "0000180d-0000-1000-8000-00805f9b34fb"
HRM = "00002a37-0000-1000-8000-00805f9b34fb"
BSL = "00002a38-0000-1000-8000-00805f9b34fb"
BATT = "00002a19-0000-1000-8000-00805f9b34fb"
DEVINFO = {"mfg": "00002a29-0000-1000-8000-00805f9b34fb",
           "model": "00002a24-0000-1000-8000-00805f9b34fb",
           "fw": "00002a26-0000-1000-8000-00805f9b34fb"}

def decode(data: bytearray):
    flags = data[0]
    i = 1
    if flags & 1:
        bpm = int.from_bytes(data[i:i+2], "little"); i += 2
    else:
        bpm = data[i]; i += 1
    contact = "n/a" if not flags & 4 else ("on" if flags & 2 else "off")
    if flags & 8:
        i += 2
    rr = []
    if flags & 16:
        while i + 1 < len(data):
            rr.append(int.from_bytes(data[i:i+2], "little") / 1024 * 1000); i += 2
    return f"raw={data.hex()} bpm={bpm} contact={contact} rr_ms={[round(x) for x in rr]}"

async def main():
    print("scanning for 0x180D...")
    dev = await BleakScanner.find_device_by_filter(
        lambda d, ad: HR_SVC in [u.lower() for u in ad.service_uuids], timeout=15)
    if not dev:
        print("NOT FOUND (is something else connected to it?)"); return
    print("found", dev.name, dev.address)
    async with BleakClient(dev) as c:
        for s in c.services:
            print("svc", s.uuid[4:8], [f"{ch.uuid[4:8]}:{','.join(ch.properties)}" for ch in s.characteristics])
        print("body sensor location", (await c.read_gatt_char(BSL)).hex())
        print("battery", (await c.read_gatt_char(BATT))[0], "%")
        for k, u in DEVINFO.items():
            print(k, (await c.read_gatt_char(u)).decode(errors="replace"))
        n = 0
        def cb(_, data):
            nonlocal n; n += 1
            print("notify", decode(data))
        await c.start_notify(HRM, cb)
        await asyncio.sleep(8)
        await c.stop_notify(HRM)
        print(f"got {n} notifications in 8s")

asyncio.run(main())
