"""Elenca i file ECG1 di ECG-S3 oppure scarica via BLE un singolo BIN."""

import argparse
import asyncio
import io
import os
from pathlib import Path
import re
import struct
from tempfile import TemporaryDirectory

from bleak import BleakClient, BleakScanner
from bleak.exc import BleakError

from acquisisci_calibrazione import PERSONAL_OUTPUT_DIR, format_utc
from converti_sd import BLOCK, SOURCES, convert, read_block
from tools.verifica_ble import STATUS_UUID

SERVICE_UUID = "ec640001-7954-4941-9501-880b1371f5a2"
ARCHIVE_UUID = "ec640003-7954-4941-9501-880b1371f5a2"
INFO = struct.Struct("<IIqH")


async def receive(queue):
    try:
        packet = await asyncio.wait_for(queue.get(), 15)
    except TimeoutError:
        raise ValueError("Timeout BLE in attesa dei dati.") from None
    if not packet:
        raise ValueError("Connessione BLE interrotta.")
    if packet == b"E":
        raise ValueError("Errore di lettura microSD. Controlla il nome del file e la scheda.")
    return packet


def metadata(packet):
    if packet[:1] != b"F" or len(packet) != 1 + INFO.size:
        raise ValueError("Metadati BLE non validi.")
    uid, size, utc, source = INFO.unpack_from(packet, 1)
    if source >= len(SOURCES) or not 0 <= utc <= 253402300799999:
        raise ValueError(f"Intestazione non valida in {uid:08X}.BIN")
    return uid, size, utc, source


async def list_files(queue):
    count = 0
    while (packet := await receive(queue)) != b"Z":
        uid, size, utc, source = metadata(packet)
        print(f"{uid:08X}.BIN  {SOURCES[source]:12}  {size:10} byte  "
              f"{format_utc(utc) or 'ora non sincronizzata'}")
        count += 1
    print(f"Registrazioni trovate: {count}")


async def download(queue, path):
    uid, size, utc, source = metadata(await receive(queue))
    if uid != int(path.stem, 16) or not size or size % BLOCK:
        raise ValueError("Nome o dimensione del file non validi.")
    blocks = size // BLOCK
    pending = bytearray()
    session = None
    path.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=path.parent) as tmp:
        partial = Path(tmp) / "ricezione.part"
        with partial.open("xb") as file:
            for number in range(blocks):
                while len(pending) < BLOCK:
                    packet = await receive(queue)
                    if packet[:1] != b"D" or len(packet) < 2:
                        raise ValueError(f"Trasferimento interrotto al blocco {number}.")
                    pending.extend(packet[1:])
                data = pending[:BLOCK]
                del pending[:BLOCK]
                session, records = read_block(io.BytesIO(data), number, session)
                if session[0] != utc or session[2] != source:
                    raise ValueError("Metadati diversi da quelli del file.")
                if (records[-1][0] == 3) != (number + 1 == blocks):
                    raise ValueError("Fine sessione ECG1 assente o prematura.")
                file.write(data)
                print(f"\rBlocchi verificati: {number + 1}/{blocks}", end="", flush=True)
            if pending or await receive(queue) != b"Z":
                raise ValueError("Fine trasferimento non valida.")
        # Crea il nome definitivo solo a verifica completata, senza sovrascrivere.
        if os.name == "nt":
            partial.rename(path)
        else:
            path.hardlink_to(partial)
    print(f"\nBIN verificato: {path} ({size} byte)")


async def transfer(path):
    phase = "scansione Bluetooth"
    print("Ricerca di ECG-S3...", flush=True)
    try:
        device = await BleakScanner.find_device_by_name("ECG-S3", timeout=15)
        if device is None:
            raise ValueError("ECG-S3 non trovato. Controlla che la scheda sia accesa e disponibile.")
        print("ECG-S3 trovato. Apertura della connessione...", flush=True)
        # Usa le stesse impostazioni di verifica_ble.py. Aggiorna i servizi
        # solo se Windows potrebbe avere ancora la tabella del vecchio firmware.
        service_options = ({}, {"use_cached_services": False}) if os.name == "nt" else ({},)
        for winrt in service_options:
            phase = "aggiornamento dei servizi BLE" if winrt else "connessione e ricerca dei servizi"
            # WinRT può rileggere il solo servizio ECG, incluse le sue caratteristiche.
            if winrt:
                print("Aggiornamento del servizio ECG-S3...", flush=True)
            queue = asyncio.Queue()
            async with BleakClient(device, timeout=20, winrt=winrt,
                                   services=[SERVICE_UUID] if winrt else None,
                                   disconnected_callback=lambda _, inbox=queue: inbox.put_nowait(None)) as client:
                archive = client.services.get_characteristic(ARCHIVE_UUID)
                if archive is None:
                    continue
                phase = "lettura protetta BLE L4"
                if await client.read_gatt_char(STATUS_UUID, use_cached=False) != b"ECG-S3 L4":
                    raise ValueError("Stato BLE inatteso.")
                phase = "attivazione delle indicazioni BLE"
                await client.start_notify(archive, lambda _, data: queue.put_nowait(bytes(data)))
                phase = "richiesta alla microSD"
                command = b"G" + struct.pack("<I", int(path.stem, 16)) if path else b"L"
                await client.write_gatt_char(archive, command, response=True)
                if path:
                    await download(queue, path)
                else:
                    await list_files(queue)
                phase = "chiusura della connessione BLE"
                return
        raise ValueError("Caratteristica microSD assente. Verifica il flash del firmware aggiornato.")
    except (BleakError, OSError, TimeoutError) as error:
        detail = str(error) or "tempo di attesa esaurito"
        if phase == "scansione Bluetooth" and os.name == "nt":
            detail += "\nControlla che il Bluetooth sia attivo nelle impostazioni di Windows."
        elif phase == "aggiornamento dei servizi BLE":
            detail += "\nSe verifica_ble.py funziona, consulta «Cache GATT dopo il flash» in BLE.md."
        raise ValueError(f"{phase} fallita o interrotta. {detail}") from error


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", nargs="?", help="Esempio 1234ABCD.BIN. Ometti per vedere l'elenco.")
    parser.add_argument("--csv", action="store_true", help="Converti anche in CSV dopo il download.")
    args = parser.parse_args()
    path = None
    if args.file:
        if not re.fullmatch(r"[0-9A-Fa-f]{8}\.[Bb][Ii][Nn]", args.file):
            parser.error("Indica solo il nome del file, ad esempio 1234ABCD.BIN.")
        path = PERSONAL_OUTPUT_DIR / args.file.upper()
        if path.exists():
            parser.error(f"{path} esiste già. Per convertirlo usa converti_sd.py.")
    elif args.csv:
        parser.error("--csv richiede il nome del file BIN.")
    try:
        asyncio.run(transfer(path))
        if args.csv:
            convert(path)
    except (BleakError, OSError, ValueError) as error:
        parser.exit(1, f"\nErrore: {error}\n")
