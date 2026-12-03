"""Acquisisce la calibrazione del MAX30003 via USB e salva CSV e grafico."""

import argparse
import csv
from datetime import datetime
from pathlib import Path
import re
from time import monotonic

import serial
from matplotlib.figure import Figure


BAUD_RATE = 115200
SAMPLE_RATE = 256
SAMPLE_LINE = re.compile(rb"([0-9]{1,10}),(-?[0-9]{1,6})")
OUTPUT_DIR = Path(__file__).resolve().parent / "acquisizioni"


def acquire_samples(port, duration):
    samples = []
    pending = b""
    first_line = True
    deadline = monotonic() + 5.0

    while monotonic() < deadline:
        # Una lettura puo contenere piu righe, oppure terminare a meta riga.
        chunk = port.read(min(port.in_waiting or 1, 4096))
        *lines, pending = (pending + chunk).split(b"\n")
        if first_line and lines:
            lines = lines[1:]  # All'apertura potremmo essere a meta di una riga.
            first_line = False

        for line in lines:
            line = line.rstrip(b"\r")
            match = SAMPLE_LINE.fullmatch(line)
            if match is None:
                if line.startswith(b"# FIFO:"):
                    print(line.decode("ascii", errors="replace"))
                continue

            index, counts = map(int, match.groups())
            if index > 0xFFFFFFFF or not -131072 <= counts <= 131071:
                continue
            if not samples:
                deadline = monotonic() + duration
            samples.append((index, counts))

    if not samples:
        raise ValueError("Nessun campione entro 5 s. Controlla che la scheda esegua lo Step 3.")
    return samples


def save_capture(samples, csv_path, plot_path):
    indices, counts = zip(*samples)
    times = [index / SAMPLE_RATE for index in indices]
    with csv_path.open("x", newline="", encoding="utf-8") as file:
        writer = csv.writer(file)
        writer.writerow(("indice", "tempo_s", "counts"))
        writer.writerows((index, f"{time:.9f}", value) for index, time, value in zip(indices, times, counts))

    breaks = []
    missing_indices = 0
    restarts = 0
    for position in range(1, len(indices)):
        change = indices[position] - indices[position - 1]
        if change != 1:
            breaks.append(position)
            missing_indices += max(0, change - 1)
            restarts += int(change <= 0)

    figure = Figure(figsize=(10, 4), layout="constrained")
    axes = figure.subplots()
    start = 0
    for end in [*breaks, len(samples)]:
        axes.plot(times[start:end], counts[start:end], color="#196fa1", linewidth=1.1,
                  marker="." if end - start == 1 else None)
        start = end
    axes.set(title="MAX30003 · Calibrazione interna", xlabel="Tempo nominale (s)", ylabel="ADC (counts)")
    axes.grid(alpha=0.25)
    figure.savefig(plot_path, dpi=160)

    print(f"Campioni salvati: {len(samples)}")
    print(f"Indici mancanti: {missing_indices} | Ripartenze o indici duplicati: {restarts}")
    print(f"CSV: {csv_path}\nGrafico: {plot_path}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default="COM15", help="Porta seriale (predefinita COM15)")
    parser.add_argument("--seconds", type=int, default=10, help="Durata della cattura (predefinita 10 s)")
    args = parser.parse_args()
    if args.seconds <= 0:
        parser.error("--seconds deve essere positivo")

    try:
        port = serial.Serial(baudrate=BAUD_RATE, timeout=0.1)
        port.dtr = False
        port.rts = False
        port.port = args.port
        with port:
            print(f"Acquisizione da {args.port} per {args.seconds} s. Jack elettrodi scollegato.", flush=True)
            samples = acquire_samples(port, args.seconds)

        OUTPUT_DIR.mkdir(exist_ok=True)
        stem = datetime.now().strftime("calibrazione_%Y%m%d_%H%M%S_%f")
        save_capture(samples, OUTPUT_DIR / f"{stem}.csv", OUTPUT_DIR / f"{stem}.png")
    except serial.SerialException as error:
        parser.exit(1, f"Errore seriale su {args.port}: {error}\nSe il monitor ESP-IDF e aperto, chiudilo e riprova.\n")
    except (OSError, ValueError) as error:
        parser.exit(1, f"Errore: {error}\n")
    except KeyboardInterrupt:
        parser.exit(130, "\nAcquisizione interrotta.\n")


if __name__ == "__main__":
    main()
