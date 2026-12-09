"""Riproduce il rilevatore C su Windows o Linux usando CSV o file WFDB locali."""

import argparse
import csv
from pathlib import Path
import subprocess
import tempfile

import numpy as np
from scipy import signal

ROOT = Path(__file__).resolve().parents[1]
FS = 256
SPLIT = np.iinfo(np.int32).min
BASELINE = "14657b7"
CSV_DIR = ROOT / "acquisizioni_ecg_locali"
BEAT_SYMBOLS = frozenset("NLRBAaJSVrFejnE/fQ?")


def compile_detector(build, compiler, revision=None):
    main = ROOT / "main"
    flags = []
    if revision:
        main = build / "baseline"
        main.mkdir()
        for filename in ("ecg_detector.c", "ecg_detector.h"):
            source = subprocess.check_output(
                ["git", "-C", str(ROOT), "show", f"{revision}:main/{filename}"]
            )
            (main / filename).write_bytes(source)
        flags = ["-DECG_REPLAY_LEGACY"]
    exe = build / ("baseline.exe" if revision else "detector.exe")
    subprocess.run(
        [compiler, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", *flags,
         "-I", str(main), str(ROOT / "tools/replay_detector.c"),
         str(main / "ecg_detector.c"), "-o", str(exe), "-lm"],
        check=True,
    )
    return exe


def continuous_segments(indices, samples):
    """Restituisce posizioni di riga per tratti senza gap o saturazioni."""
    split_at = np.flatnonzero(np.diff(indices) != 1) + 1
    for part in np.split(np.arange(len(samples)), split_at):
        valid = (samples[part] > -131072) & (samples[part] < 131071)
        breaks = np.flatnonzero(np.diff(valid)) + 1
        for segment in np.split(part, breaks):
            if len(segment) and -131072 < samples[segment[0]] < 131071:
                yield segment


def replay(exe, samples, segments):
    if not segments:
        return np.empty(0, dtype=np.int64)
    position_map = np.concatenate([np.r_[segment, -1] for segment in segments])
    payload = np.asarray(samples[position_map], dtype="<i4")
    payload[position_map == -1] = SPLIT
    # L'ultimo tratto viene chiuso a EOF, anche per la versione precedente.
    output = subprocess.run(
        [str(exe)], input=payload[:-1].tobytes(), stdout=subprocess.PIPE, check=True
    ).stdout
    return position_map[np.frombuffer(output, dtype="<u8")]


def read_csv(path):
    with path.open(newline="", encoding="utf-8-sig") as file:
        reader = csv.DictReader(file)
        if not {"indice", "counts"}.issubset(reader.fieldnames or ()):
            raise ValueError(f"{path.name}: colonne indice e counts richieste")
        rows = list(reader)
    if not rows:
        raise ValueError(f"{path.name}: nessun campione")
    index = np.array([int(row["indice"]) for row in rows], dtype=np.int64)
    samples = np.array([int(row["counts"]) for row in rows], dtype=np.int32)
    peaks = np.array([i for i, row in enumerate(rows) if row.get("picco_esp32") == "1"])
    return index, samples, peaks, rows[0]


def match_pairs(reference, found, tolerance):
    """Abbina in ordine, al massimo una rilevazione per annotazione."""
    i = j = 0
    matches = []
    while i < len(reference) and j < len(found):
        delta = int(found[j]) - int(reference[i])
        if delta < -tolerance:
            j += 1
        elif delta > tolerance:
            i += 1
        else:
            matches.append((i, j))
            i += 1
            j += 1
    return np.asarray(matches, dtype=int).reshape(-1, 2)


def match_beats(reference, found, tolerance):
    pairs = match_pairs(reference, found, tolerance)
    return found[pairs[:, 1]] - reference[pairs[:, 0]]


def read_wfdb(path, seconds=None):
    import wfdb
    header = wfdb.rdheader(str(path))
    lead = header.sig_name.index("MLII") if "MLII" in header.sig_name else 0
    count = header.sig_len if seconds is None else min(header.sig_len, round(seconds * header.fs))
    record = wfdb.rdrecord(str(path), sampto=count, channels=[lead])
    annotated = wfdb.rdann(str(path), "atr", sampto=count - 1)
    if record.fs != 360 or not np.isfinite(record.p_signal).all():
        raise ValueError(f"{path.name}: attesi 360 Hz e canale senza valori non validi")
    if record.units[0].lower() != "mv":
        raise ValueError(f"{path.name}: attesi campioni in mV")
    # Guadagno 20 del MAX30003. LSB nominale circa 0,38 microvolt.
    voltage = signal.resample_poly(record.p_signal[:, 0], 32, 45)
    samples = np.clip(np.rint(voltage * 2621.44), -131071, 131070).astype(np.int32)
    symbols = np.asarray(annotated.symbol)
    keep = np.isin(symbols, list(BEAT_SYMBOLS))
    reference = np.rint(annotated.sample[keep] * 32 / 45).astype(int)
    return samples, reference, symbols[keep], record.sig_name[0]


def benchmark(exes, directory, seconds):
    paths = sorted(path for path in directory.glob("*.atr") if path.with_suffix(".hea").is_file())
    if not paths:
        raise ValueError(f"Nessun file .atr in {directory}")
    rows = []
    for annotation in paths:
        samples, reference, symbols, lead = read_wfdb(annotation.with_suffix(""), seconds)
        for label, exe in exes.items():
            found = replay(exe, samples, [np.arange(len(samples))])
            for tolerance_ms in (50, 150):
                pairs = match_pairs(reference, found, tolerance_ms * FS / 1000)
                matched = found[pairs[:, 1]] - reference[pairs[:, 0]]
                tp = len(pairs)
                rows.append(dict(record=annotation.stem, lead=lead,
                                 detector=label, tolerance_ms=tolerance_ms,
                                 annotated=len(reference), detected=len(found), tp=tp,
                                 fp=len(found)-tp, fn=len(reference)-tp,
                                 pvc_annotati=int(np.count_nonzero(symbols == "V")),
                                 pvc_rilevati=int(np.count_nonzero(symbols[pairs[:, 0]] == "V")),
                                 sensitivity=round(tp / len(reference), 5) if len(reference) else "",
                                 ppv=round(tp / len(found), 5) if len(found) else "",
                                 median_abs_error_ms=round(np.median(np.abs(matched)) * 1000 / FS, 2)
                                 if tp else ""))
    return rows


def write_csv(path, rows):
    if rows:
        with path.open("w", newline="", encoding="utf-8-sig") as file:
            writer = csv.DictWriter(file, fieldnames=rows[0].keys())
            writer.writeheader()
            writer.writerows(rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--csv-dir", action="append", type=Path)
    parser.add_argument("--mit-dir", type=Path, help="Cartella con file WFDB .hea/.dat/.atr")
    parser.add_argument("--seconds", type=float, help="Durata massima per record MIT-BIH")
    parser.add_argument("--focus", default="ecg_20261203_163901_704230.csv")
    parser.add_argument("--reference-record", type=Path, help="Record WFDB per confronto grafico N/V")
    parser.add_argument("--out", type=Path, default=CSV_DIR / "replay")
    parser.add_argument("--compiler", default="gcc")
    parser.add_argument("--baseline", default=BASELINE)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="replay-", dir=args.out) as folder:
        build = Path(folder).resolve()
        exes = {"precedente": compile_detector(build, args.compiler, args.baseline),
                "energia": compile_detector(build, args.compiler)}
        if args.mit_dir:
            rows = benchmark(exes, args.mit_dir, args.seconds)
            write_csv(args.out / "benchmark_mit_bih.csv", rows)
            print(f"MIT-BIH: {len(rows) // 4} record")
            if args.csv_dir is None:
                return

        from ecg_review import review
        directories = args.csv_dir or [CSV_DIR, ROOT / "acquisizioni"]
        rows = [review(path, exes, args.out, args.focus, args.reference_record)
                for directory in directories for path in sorted(directory.glob("*.csv"))]
        write_csv(args.out / "riepilogo.csv", rows)
        print(f"CSV analizzati: {len(rows)}. Risultati: {args.out.resolve()}")


if __name__ == "__main__":
    main()
