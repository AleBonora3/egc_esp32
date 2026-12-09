"""Dopo l'associazione da Windows, prova una lettura GATT senza usare la COM."""

import asyncio

from bleak import BleakClient, BleakScanner
from bleak.exc import BleakError

STATUS_UUID = "ec640002-7954-4941-9501-880b1371f5a2"


async def main():
    device = await BleakScanner.find_device_by_name("ECG-S3", timeout=15)
    if device is None:
        raise SystemExit("ECG-S3 non trovato. Controlla l'advertising e le altre connessioni.")
    async with BleakClient(device, timeout=20) as client:
        value = await client.read_gatt_char(STATUS_UUID, use_cached=False)
        if value != b"ECG-S3 L4":
            raise SystemExit(f"Risposta inattesa: {value!r}")
        print("Lettura protetta riuscita. Verifica anche '# BLE L4 OK' sul monitor.")


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except (BleakError, OSError) as exc:
        raise SystemExit(f"Verifica BLE fallita: {exc}") from exc
