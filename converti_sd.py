"""Verifica un archivio ECG1 e converte i blocchi integri nel CSV del visualizzatore."""

import argparse
from pathlib import Path
import struct
from zlib import crc32

from acquisisci_calibrazione import PERSONAL_OUTPUT_DIR, SAMPLE_RATE, Result, write_csv

SOURCES = ("calibrazione", "ecg", "sintetica")
STATUSES = ("complete", "timeout", "stopped", "clock_error")
BLOCK = 4096


def read_block(file, number, session):
    data = file.read(BLOCK)
    if len(data) != BLOCK:
        raise ValueError("file interrotto")
    rate, crc = struct.unpack_from("<II", data, BLOCK - 8)
    if crc32(data[:-4]) != crc:
        raise ValueError("CRC errato")
    magic, seq, utc, uid, source, count = struct.unpack_from("<4sIqIHH", data)
    if (magic != b"ECG1" or seq != number or not 1 <= count <= 254 or rate != SAMPLE_RATE
            or source >= len(SOURCES) or not 0 <= utc <= 253402300799999
            or session and session != (utc, uid, source)):
        raise ValueError("intestazione ECG1 non valida")
    records = [(key >> 56, key & ((1 << 56) - 1), value)
               for key, value in struct.iter_unpack("<Qq", data[24:24 + count * 16])]
    if any(kind > 3 or (kind == 0 and not -131072 <= value <= 131071)
           or (kind != 0 and value < 0) or (kind == 3 and (i != count - 1 or (index & 255) >= 4))
           for i, (kind, index, value) in enumerate(records)):
        raise ValueError("record ECG1 non valido")
    return (utc, uid, source), records


def convert(path, output=None):
    # I picchi arrivano dopo i campioni. Due letture evitano di tenere ore di ECG in RAM.
    peaks = {}
    session = None
    status = "incomplete"
    blocks = samples = gaps = unknown = invalid = drops = elapsed = last_index = 0
    with path.open("rb") as file:
        while status == "incomplete":
            try:
                session, records = read_block(file, blocks, session)
            except ValueError as error:
                print(f"Blocco {blocks}: {error}. Recupero dei primi {blocks} blocchi validi.")
                elapsed = (last_index + 1) * 1_000_000 // SAMPLE_RATE
                break
            blocks += 1
            for kind, index, value in records:
                if kind == 0:
                    samples += 1
                    last_index = index
                    invalid += value in (-131072, 131071)
                elif kind == 1:
                    peaks[index] = value
                elif kind == 2:
                    gaps += 1
                    unknown += value
                else:
                    status, drops, elapsed = STATUSES[index & 255], index >> 8, value
                    if file.read(1):
                        raise ValueError("Dati inattesi dopo la fine della sessione.")
        if not samples:
            raise ValueError("Nessun campione recuperabile.")
        utc, uid, source = session
        rr_sum = sum(peaks.values())
        rr_count = sum(rr > 0 for rr in peaks.values())
        bpm = (600_000_000 * rr_count + rr_sum // 2) // rr_sum if rr_sum else 0
        result = Result(utc, elapsed, samples, len(peaks), bpm, gaps, unknown, invalid, drops, status)

        def waveform():
            file.seek(0)
            for number in range(blocks):
                _, records = read_block(file, number, session)
                for kind, index, value in records:
                    if kind == 0:
                        yield index, value

        print(f"SD: {SOURCES[source]}, sessione {uid:08X}, blocchi validi: {blocks}")
        output = output or PERSONAL_OUTPUT_DIR / f"{SOURCES[source]}_sd_{path.stem}.csv"
        output.parent.mkdir(parents=True, exist_ok=True)
        write_csv(output, waveform(), samples, peaks, result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=Path)
    parser.add_argument("--out", type=Path, help="Nuovo file CSV di destinazione")
    args = parser.parse_args()
    try:
        convert(args.file, args.out)
    except (OSError, ValueError) as error:
        parser.exit(1, f"Errore: {error}\n")
