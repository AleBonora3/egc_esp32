"""Riceve dall’ESP32 campioni, picchi e riepilogo della sessione e salva un CSV."""

import argparse
import csv
from dataclasses import dataclass, field
from datetime import datetime, timedelta, timezone
from pathlib import Path
import re
from secrets import randbits
from time import monotonic, time_ns

import serial


BAUD_RATE = 115200
SAMPLE_RATE = 256
SAMPLE_LINE = re.compile(rb"([0-9]{1,20}),(-?[0-9]{1,6})")
SOURCE_PREFIX = b"# SORGENTE: "
READY_PREFIX = b"# ECG READY 1 "
END_PREFIX = b"# ECG END "
BEAT_LINE = re.compile(rb"R,([0-9]{1,20}),([0-9]{1,20})")
MAX_SECONDS = 2**32 - 1
MAX_LINE_BYTES = 512
OUTPUT_DIR = Path(__file__).resolve().parent / "acquisizioni"
PERSONAL_OUTPUT_DIR = OUTPUT_DIR.parent / "acquisizioni_ecg_locali"
SOURCE_LABELS = {
    "calibrazione": "Calibrazione interna",
    "simulatore": "Simulatore ECG da banco",
    "ecg": "Ingresso ECG esterno",
    "sintetica": "ECG sintetico generato dall’ESP32",
}


@dataclass
class Result:
    utc_ms: int
    elapsed_us: int
    samples: int
    beats: int
    bpm_tenths: int
    gaps: int
    unknown_gaps: int
    invalid: int
    export_drops: int
    status: str


@dataclass
class Capture:
    samples: list[tuple[int, int]] = field(default_factory=list)
    peaks: dict[int, int] = field(default_factory=dict)
    result: Result | None = None
    sd_messages: list[bytes] = field(default_factory=list)


class SerialLines:
    def __init__(self, port):
        self.port = port
        self.pending = b""
        self.discard_partial = False

    def read(self):
        chunk = self.port.read(min(self.port.in_waiting or 1, 4096))
        *lines, self.pending = (self.pending + chunk).split(b"\n")
        if lines and self.discard_partial:
            lines = lines[1:]
            self.discard_partial = False
        if len(self.pending) > MAX_LINE_BYTES:
            self.pending = b""
            self.discard_partial = True
        return [line.rstrip(b"\r") for line in lines if len(line) <= MAX_LINE_BYTES]


def expected_marker(source):
    if source in ("simulatore", "ecg"):
        return b"esterna"
    return source.encode("ascii")


def identify_firmware(reader, source):
    expected = expected_marker(source)
    deadline = monotonic() + 5.0
    next_query = 0.0
    while monotonic() < deadline:
        # La scheda resta silenziosa durante il pairing. Riprova se si sta avviando.
        now = monotonic()
        if now >= next_query:
            reader.port.write(b"ECG STATUS\n")
            next_query = now + 1.0
        lines = reader.read()
        for position, line in enumerate(lines):
            if line.startswith(READY_PREFIX):
                reported = line[len(READY_PREFIX):]
                session_supported = True
            elif line.startswith(SOURCE_PREFIX):
                reported = line[len(SOURCE_PREFIX):]
                session_supported = False
            else:
                continue
            if reported != expected:
                actual = reported.decode("ascii", errors="replace")
                raise ValueError(f"Sorgente della scheda '{actual}', attesa '{expected.decode()}'. "
                                 "Controlla la configurazione del firmware.")
            print(f"Sorgente verificata dalla scheda: {reported.decode()}", flush=True)
            return session_supported, lines[position + 1:]
    raise ValueError("La scheda non risponde sulla seriale entro 5 s. Controlla porta e firmware.")


def sample_from_line(line):
    match = SAMPLE_LINE.fullmatch(line)
    if match is None:
        return None
    index, counts = map(int, match.groups())
    if -131072 <= counts <= 131071:
        return index, counts
    return None


def show_elapsed(started_at, duration, last_elapsed):
    if started_at is not None:
        elapsed = min(duration, int(monotonic() - started_at))
        if elapsed > last_elapsed:
            print(f"Tempo trascorso: {elapsed} / {duration} s", flush=True)
            return elapsed
    return last_elapsed


def acquire_legacy(reader, duration, source, first_lines, live=None):
    print("Firmware precedente: cattura CSV con la durata controllata dal PC.")
    capture = Capture()
    started_at = None
    last_elapsed = -1
    deadline = monotonic() + 5.0
    expected_source = SOURCE_PREFIX + expected_marker(source)
    while monotonic() < deadline:
        lines = first_lines or reader.read()
        first_lines = []
        for line in lines:
            if line.startswith((b"# FIFO:", b"# IRQ:", b"# CODA:")):
                print(line.decode("ascii", errors="replace"))
            if line.startswith(SOURCE_PREFIX) and line != expected_source:
                raise ValueError("La sorgente è cambiata durante l’acquisizione.")
            sample = sample_from_line(line)
            if sample is not None:
                if started_at is None:
                    started_at = monotonic()
                    deadline = started_at + duration
                capture.samples.append(sample)
                if live is not None:
                    live.sample(sample[0] - capture.samples[0][0], sample[1])
        last_elapsed = show_elapsed(started_at, duration, last_elapsed)
        if live is not None and live.stop_requested.is_set():
            return capture
    return capture


def acquire_session(reader, duration, source, live=None):
    port = reader.port
    capture = Capture()
    session_id = str(randbits(32) or 1).encode("ascii")
    utc_ms = str(time_ns() // 1_000_000).encode("ascii")
    command = b" ".join((b"ECG START", session_id, str(duration).encode("ascii"), utc_ms))
    started_at = None
    last_elapsed = -1
    begun = False
    deadline = monotonic() + duration + 10.0
    stop = b"ECG STOP " + session_id + b"\n"
    stop_sent = False
    try:
        port.write(command + b"\n")
        while monotonic() < deadline:
            for line in reader.read():
                if line == b"# ECG BEGIN " + session_id:
                    begun = True
                elif line.startswith(b"# ECG BUSY ") and not begun:
                    raise ValueError("La scheda sta già esportando un’altra sessione.")
                elif line.startswith(b"# ECG ERROR ") and not begun:
                    raise ValueError(f"Comando rifiutato dalla scheda ({line.decode('ascii')}).")
                elif begun and line.startswith(END_PREFIX + session_id + b" "):
                    fields = line[len(END_PREFIX + session_id + b" "):].split()
                    if len(fields) != 10 or not all(value.isdigit() for value in fields[:-1]):
                        raise ValueError("Riepilogo della scheda incompleto o non valido.")
                    status = fields[-1].decode("ascii", errors="replace")
                    if status == "clock_error":
                        raise ValueError("La scheda ha rifiutato la sincronizzazione dell’ora UTC.")
                    if status not in ("complete", "timeout", "stopped"):
                        raise ValueError(f"Esito sconosciuto della registrazione: {status}.")
                    result = Result(*map(int, fields[:-1]), status)
                    if not 0 <= result.utc_ms <= 253402300799999:
                        raise ValueError("Ora UTC della registrazione fuori intervallo.")
                    capture.result = result
                    if status == "complete" and last_elapsed < duration:
                        print(f"Tempo trascorso: {duration} / {duration} s", flush=True)
                    return capture
                elif begun and line.startswith(b"S,"):
                    sample = sample_from_line(line[2:])
                    if sample is not None and sample[0] < duration * SAMPLE_RATE:
                        if started_at is None:
                            started_at = monotonic()
                        capture.samples.append(sample)
                        if live is not None:
                            live.sample(*sample)
                elif begun and (beat := BEAT_LINE.fullmatch(line)):
                    index, rr_us = map(int, beat.groups())
                    if index < duration * SAMPLE_RATE:
                        capture.peaks[index] = rr_us
                        if live is not None:
                            live.beat(index, rr_us)
                elif line.startswith((b"# IRQ:", b"# CODA:", b"# SD ")):
                    if begun and line.startswith(b"# SD "):
                        capture.sd_messages.append(line)
                    print(line.decode("ascii", errors="replace"))
                elif begun and line.startswith(READY_PREFIX) and line != READY_PREFIX + expected_marker(source):
                    raise ValueError("La sorgente è cambiata durante l’acquisizione.")
            last_elapsed = show_elapsed(started_at, duration, last_elapsed)
            if begun and not stop_sent and live is not None and live.stop_requested.is_set():
                port.write(stop)
                stop_sent = True
                deadline = monotonic() + 10.0
    except KeyboardInterrupt:
        port.write(stop)
        raise

    port.write(stop)
    raise ValueError("La scheda non ha inviato il riepilogo della sessione. Controlla la porta e il firmware.")


def acquire_samples(port, duration, source="calibrazione", live=None):
    reader = SerialLines(port)
    session_supported, first_lines = identify_firmware(reader, source)
    if session_supported:
        capture = acquire_session(reader, duration, source, live)
    else:
        capture = acquire_legacy(reader, duration, source, first_lines, live)
    if not capture.samples:
        raise ValueError("Nessun campione ricevuto. Controlla sorgente, sensore e configurazione del firmware.")
    return capture


def format_utc(utc_ms):
    if not utc_ms:
        return ""
    epoch = datetime(1970, 1, 1, tzinfo=timezone.utc)
    return (epoch + timedelta(milliseconds=utc_ms)).isoformat(timespec="milliseconds").replace("+00:00", "Z")


def save_capture(capture, csv_path):
    write_csv(csv_path, capture.samples, len(capture.samples), capture.peaks, capture.result)


def write_csv(csv_path, samples, sample_count, peaks, result):
    missing_indices = 0
    restarts = 0
    previous_index = None
    export_incomplete = bool(result and (result.export_drops or result.samples != sample_count or
                                         result.beats != len(peaks)))
    metadata = ()
    if result:
        outcome = result.status
        if outcome == "complete" and (export_incomplete or result.gaps or result.invalid):
            outcome = "complete_with_gaps"
        bpm = f"{result.bpm_tenths / 10:.1f}" if result.bpm_tenths else ""
        metadata = (
            format_utc(result.utc_ms), f"{result.elapsed_us / 1e6:.6f}", result.beats, bpm,
            result.gaps, result.unknown_gaps, result.invalid, result.export_drops, outcome,
        )
    with csv_path.open("x", newline="", encoding="utf-8") as file:
        writer = csv.writer(file)
        columns = ["indice", "tempo_s", "counts"]
        if result:
            columns.extend(("picco_esp32", "rr_esp32_ms", "inizio_utc", "durata_esp32_s",
                            "battiti_esp32", "bpm_esp32", "interruzioni_esp32", "perdite_ignote_esp32",
                            "campioni_saturi_esp32", "frame_scartati_esp32", "esito_esp32"))
        writer.writerow(columns)
        for index, counts in samples:
            row = [index, f"{index / SAMPLE_RATE:.9f}", counts]
            if result:
                rr_us = peaks.get(index)
                row.extend((int(rr_us is not None), f"{rr_us / 1000:.3f}" if rr_us else ""))
                row.extend(metadata if previous_index is None else [""] * len(metadata))
            writer.writerow(row)
            if previous_index is not None:
                change = index - previous_index
                missing_indices += max(0, change - 1)
                restarts += int(change <= 0)
            previous_index = index

    print(f"Campioni salvati: {sample_count}")
    print(f"Indici mancanti: {missing_indices} | Ripartenze o indici duplicati: {restarts}")
    if result:
        print(f"ESP32: {result.beats} battiti rilevati | BPM medio: {bpm or 'non disponibile'}")
        print(f"Inizio UTC: {format_utc(result.utc_ms) or 'ora non sincronizzata'} | Esito: {outcome}")
        print(f"Interruzioni: {result.gaps} ({result.unknown_gaps} perdite di durata ignota) | "
              f"Campioni saturi: {result.invalid} | Frame scartati in uscita: {result.export_drops}")
        if export_incomplete:
            print(f"Trasferimento incompleto: ricevuti {sample_count}/{result.samples} campioni "
                  f"e {len(peaks)}/{result.beats} picchi.")
    print(f"CSV: {csv_path}")


def verify_sd(capture):
    """Controllo della sessione sintetica da 10 s sul firmware già installato."""
    messages = capture.sd_messages
    if (any(m.startswith(b"# SD ERROR") for m in messages)
            or b"# SD READBACK CRC OK" not in messages or b"# SD OK blocchi=11" not in messages):
        raise ValueError("Verifica microSD fallita o rilettura CRC non confermata. CSV USB salvato.")
    result = capture.result
    if (not result or result.status != "complete" or result.samples != 2560 or result.beats != 10
            or result.gaps or result.invalid or result.export_drops or len(capture.samples) != 2560
            or len(capture.peaks) != 10):
        raise ValueError("Rilettura microSD riuscita, ma acquisizione sintetica o trasferimento USB incompleto.")
    print("TEST SD OK - 2560 campioni, 10 picchi, 11 blocchi riletti e CRC corretti.")


def record(args, live=None):
    port = serial.Serial(baudrate=BAUD_RATE, timeout=0.1)
    port.dtr = False
    port.rts = False
    port.port = args.port
    with port:
        print(f"Acquisizione da {args.port} per {args.seconds} s. "
              f"Sorgente richiesta: {SOURCE_LABELS[args.source]}.", flush=True)
        capture = acquire_samples(port, args.seconds, args.source, live)

    output_dir = PERSONAL_OUTPUT_DIR if args.source == "ecg" else OUTPUT_DIR
    output_dir.mkdir(exist_ok=True)
    stem = f"{args.source}_{datetime.now():%Y%m%d_%H%M%S_%f}"
    path = output_dir / f"{stem}.csv"
    save_capture(capture, path)
    if args.verifica_sd:
        verify_sd(capture)
    return path, capture.result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default="COM15", help="Porta seriale (predefinita COM15)")
    parser.add_argument("--seconds", type=int, default=10, help="Durata della cattura (predefinita 10 s)")
    parser.add_argument("--source", choices=SOURCE_LABELS, default="calibrazione",
                        help="Sorgente attesa dal firmware")
    parser.add_argument("--live", action="store_true", help="Mostra il tracciato durante l'acquisizione")
    parser.add_argument("--verifica-sd", action="store_true",
                        help="Controlla scrittura e rilettura SD per 10 s con --source sintetica, senza flash")
    args = parser.parse_args()
    if args.verifica_sd and (args.source != "sintetica" or args.seconds != 10):
        parser.error("--verifica-sd richiede --source sintetica e durata 10 s")
    if not 1 <= args.seconds <= MAX_SECONDS:
        parser.error(f"--seconds deve essere compreso tra 1 e {MAX_SECONDS}")

    try:
        if args.live:
            try:
                from ecg_live import show_live
            except ImportError as error:
                raise ValueError("L'anteprima richiede Tkinter, incluso di norma in Python per Windows.") from error
            show_live(args.seconds, SAMPLE_RATE, SOURCE_LABELS[args.source],
                      lambda live: record(args, live))
        else:
            record(args)
    except serial.SerialException as error:
        parser.exit(1, f"Errore seriale su {args.port}: {error}\nSe il monitor ESP-IDF e aperto, chiudilo e riprova.\n")
    except (OSError, ValueError) as error:
        parser.exit(1, f"Errore: {error}\n")
    except KeyboardInterrupt:
        parser.exit(130, "\nAcquisizione interrotta.\n")


if __name__ == "__main__":
    main()
