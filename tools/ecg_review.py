"""Revisione locale di tracciati ECG non annotati."""

import numpy as np
from scipy import signal

from replay_ecg import (FS, continuous_segments, match_beats, match_pairs,
                        read_csv, read_wfdb, replay, write_csv)

QRS_BAND = signal.butter(3, [6, 24], "bandpass", fs=FS, output="sos")
DISPLAY_BAND = signal.butter(2, [0.5, 35], "bandpass", fs=FS, output="sos")
PRE, POST = 51, 102
QRS_SLICE = slice(PRE - 20, PRE + 31)
LAG = 7


def offline_reference(samples):
    if len(samples) < FS // 2:
        return np.empty(0, dtype=int)
    band = signal.sosfiltfilt(QRS_BAND, samples)
    energy = np.convolve(band * band, np.ones(21) / 21, "same")
    peaks = signal.find_peaks(energy, distance=85, height=np.quantile(energy, .95) * .48**2)[0]
    return np.array([i - 14 + np.argmax(np.abs(band[i - 14:i + 15]))
                     for i in peaks if 14 <= i < len(samples) - 14], dtype=int)


def assess_quality(indices, raw, peaks, offline, segments):
    """Controlli empirici su tratti di 4 s e confronto fra due algoritmi."""
    quality = np.full(len(raw), "gap_o_saturo", dtype="<U24")
    rows = []
    for segment in segments:
        for chunk in np.array_split(segment, max(1, round(len(segment) / (4 * FS)))):
            left, right = chunk[0], chunk[-1] + 1
            candidate = peaks[(peaks >= left) & (peaks < right)]
            reference = offline[(offline >= left) & (offline < right)]
            matched = match_beats(reference, candidate, 18)
            agreement = 2 * len(matched) / max(1, len(candidate) + len(reference))
            if len(chunk) < FS * 2:
                status = "tratto_breve"
                drift = interference = np.nan
            else:
                hz, power = signal.welch(raw[chunk], fs=FS, nperseg=min(512, len(chunk)))
                qrs = power[(hz >= 5) & (hz <= 32)].sum()
                drift = power[(hz > 0) & (hz < 3)].sum() / max(1e-9, qrs)
                interference = power[(hz >= 45) & (hz < 100)].sum() / max(1e-9, qrs)
                status = "coerente"
                if qrs < 1 or len(candidate) < 2:
                    status = "segnale_insufficiente"
                elif drift > 1.5 or interference > .35 or agreement < .80:
                    status = "da_controllare"
            quality[chunk] = status
            rows.append(dict(inizio_s=round((indices[left] - indices[0]) / FS, 4),
                             campioni=len(chunk), candidati=len(candidate),
                             accordo=round(agreement, 3), deriva=round(drift, 3),
                             alta_frequenza=round(interference, 3), qualita=status))
    return quality, rows


def aligned_shapes(display, peaks, quality):
    """Crea un template per registrazione mantenendo il segno e i counts."""
    slices = {int(p): display[p-PRE-LAG:p+POST+LAG] for p in peaks
              if p >= PRE+LAG and p+POST+LAG <= len(display)
              and np.isfinite(display[p-PRE-LAG:p+POST+LAG]).all()}

    def shape(wave, offset):
        vector = wave[LAG+offset:LAG+offset+PRE+POST]
        return vector - np.median(vector[:15])

    train = [shape(w, 0) for p, w in slices.items() if quality[p] == "coerente"]
    if len(train) < 5:
        return None, {}
    template = np.median(train, axis=0)

    def correlate(vector):
        a = vector[QRS_SLICE]
        b = template[QRS_SLICE]
        if a.std() == 0 or b.std() == 0:
            return -1.0
        return float(np.corrcoef(a, b)[0, 1])

    results = {}
    for peak, wave in slices.items():
        best_score = -2.0
        for offset in range(-LAG, LAG + 1):
            vector = shape(wave, offset)
            score = correlate(vector)
            if score > best_score:
                best_score, aligned = score, vector
        results[peak] = (best_score, aligned)
    clean = [wave for p, (score, wave) in results.items()
             if quality[p] == "coerente" and score >= .85]
    if len(clean) >= 5:
        template = np.median(clean, axis=0)
        results = {p: (correlate(wave), wave) for p, (_, wave) in results.items()}
    return template, results


def focus_plot(path, indices, raw, display, peaks, events, shapes, template, output):
    import matplotlib.pyplot as plt
    ranked = [e for e in events if e["esito"] == "anticipato_e_diverso"]
    if not ranked:
        ranked = [e for e in events if e["esito"] == "forma_diversa"]
    ranked.sort(key=lambda e: float(e["correlazione"]))
    chosen = sorted(ranked[:4], key=lambda event: event["tempo_s"])
    fig, axes = plt.subplots(1 + len(chosen), 1, figsize=(11, 3.2 + 2.2 * len(chosen)),
                             layout="constrained")
    axes = np.atleast_1d(axes)
    fig.suptitle(f"Revisione del tracciato\n{path.name}", fontsize=15)
    axes[0].set_title("Morfologia dei complessi allineati al QRS")
    ms = np.arange(-PRE, POST) * 1000 / FS
    if template is not None:
        axes[0].plot(ms, template, lw=2.2, c="#14655b", label="Modello mediano")
    for event in chosen:
        peak = int(event["riga"])
        axes[0].plot(ms, shapes[peak][1], lw=1.2, alpha=.9, label=f'{event["tempo_s"]:.2f} s')
    axes[0].set(xlabel="Tempo dal marcatore (ms)", ylabel="Counts centrati")
    if template is not None or chosen:
        axes[0].legend(loc="upper right", ncol=2)
    for ax, event in zip(axes[1:], chosen):
        peak = int(event["riga"])
        left, right = max(0, peak-FS), min(len(raw), peak+FS+1)
        time = (indices - indices[0]) / FS
        ax.plot(time[left:right], raw[left:right], color="#5e7481", lw=.9, label="CSV originale")
        ax.plot(time[left:right], display[left:right]+np.median(raw[left:right]),
                color="#1872a3", lw=1.25, label="Vista filtrata, con offset")
        local = peaks[(peaks >= left) & (peaks < right)]
        ax.scatter(time[local], raw[local], c="#14655b", s=18, label="Candidati")
        ax.axvline(time[peak], color="#b95d29", lw=1.2, ls="--")
        rr = event["rr_ms"]
        ax.set_title(f'{event["tempo_s"]:.3f} s · RR {rr} ms · correlazione {event["correlazione"]:.2f}')
        ax.set(xlabel="Tempo nel CSV (s)", ylabel="Counts")
        ax.legend(loc="upper right", fontsize=8)
    for ax in axes:
        ax.grid(alpha=.22)
        ax.spines[["right", "top"]].set_visible(False)
    fig.savefig(output, dpi=160)
    plt.close(fig)


def compare_wfdb(example, exe, events, shapes, template, output):
    import matplotlib.pyplot as plt
    samples, reference, symbols, lead = read_wfdb(example)
    peaks = replay(exe, samples, [np.arange(len(samples))])
    display = signal.sosfiltfilt(DISPLAY_BAND, samples)
    pairs = match_pairs(reference, peaks, .05 * FS)
    fig, axes = plt.subplots(1, 2, figsize=(11, 4), layout="constrained")
    ms = np.arange(-PRE, POST) * 1000 / FS

    def normalized(vector):
        baseline = vector - np.median(vector[:15])
        return baseline / max(1, np.max(np.abs(baseline[QRS_SLICE])))

    axes[0].set_title("Tracciato personale")
    if template is not None:
        axes[0].plot(ms, normalized(template), lw=2.2, label="Modello mediano")
    for event in events:
        if event["esito"] == "anticipato_e_diverso":
            axes[0].plot(ms, normalized(shapes[event["riga"]][1]),
                         lw=1.2, label=f'{event["tempo_s"]:.2f} s')
    axes[1].set_title(f"MIT-BIH, record {example.name} · {lead}")
    for symbol in ("N", "V"):
        starts = peaks[pairs[symbols[pairs[:, 0]] == symbol, 1]]
        windows = [normalized(display[p-PRE:p+POST])
                   for p in starts if p >= PRE and p+POST <= len(display)]
        if windows:
            axes[1].plot(ms, np.median(windows, axis=0), lw=2,
                         label=f"{symbol} annotati · {len(windows)}")
    for ax in axes:
        ax.set(xlabel="Tempo dal marcatore QRS (ms)", ylabel="Ampiezza normalizzata")
        ax.grid(alpha=.22)
        if ax.lines:
            ax.legend()
    fig.suptitle("Confronto visivo delle forme nelle rispettive derivazioni", fontsize=14)
    fig.supxlabel("N e V sono annotazioni del dataset. Gli eventi del tracciato personale restano da verificare.",
                  fontsize=10)
    fig.savefig(output, dpi=160)
    plt.close(fig)


def review(path, exes, output, focus, example=None):
    indices, raw, esp, meta = read_csv(path)
    segments = list(continuous_segments(indices, raw))
    old, peaks = (replay(exe, raw, segments) for exe in exes.values())
    offline = np.concatenate([p[offline_reference(raw[p])] for p in segments]) if segments else np.array([])
    quality, windows = assess_quality(indices, raw, peaks, offline, segments)
    display = np.full(len(raw), np.nan)
    rr = np.full(len(raw), np.nan)
    next_rr = np.full(len(raw), np.nan)
    segment_id = np.full(len(raw), -1)
    for segment_number, segment in enumerate(segments):
        segment_id[segment] = segment_number
        if len(segment) > 24:
            display[segment] = signal.sosfiltfilt(DISPLAY_BAND, raw[segment])
        local = peaks[(peaks >= segment[0]) & (peaks <= segment[-1])]
        rr[local[1:]] = np.diff(indices[local]) * (1000 / FS)
        next_rr[local[:-1]] = rr[local[1:]]
    template, shapes = aligned_shapes(display, peaks, quality)
    events = []
    for j, p in enumerate(peaks):
        score = shapes[p][0] if p in shapes else np.nan
        neighbors = peaks[max(0, j-5):j]
        # Confronta solo gli intervalli misurati nello stesso tratto continuo.
        history = rr[neighbors]
        valid = (np.isfinite(history) & (quality[neighbors] == "coerente") &
                 (segment_id[neighbors] == segment_id[p]))
        med_rr = np.median(history[valid]) if valid.sum() >= 3 else np.nan
        early = rr[p] < .80 * med_rr
        different = np.isfinite(score) and score < .85
        label = "simile"
        if quality[p] != "coerente" or not np.isfinite(score):
            label = "qualita_o_template_incerto"
        elif early and different:
            label = "anticipato_e_diverso"
        elif early:
            label = "anticipato"
        elif different:
            label = "forma_diversa"
        events.append(dict(riga=int(p), indice=int(indices[p]),
                           tempo_s=round((indices[p] - indices[0])/FS, 4),
                           rr_ms=round(rr[p], 1) if np.isfinite(rr[p]) else "",
                           rr_successivo_ms=round(next_rr[p], 1) if np.isfinite(next_rr[p]) else "",
                           correlazione=round(score, 4) if np.isfinite(score) else "",
                           qualita=quality[p], esito=label))
    write_csv(output / f"{path.stem}_eventi.csv", events)
    write_csv(output / f"{path.stem}_qualita.csv", windows)
    if path.name == focus:
        focus_plot(path, indices, raw, display, peaks, events, shapes, template,
                   output / "Morfologia_ECG_riferimento.png")
        if example:
            compare_wfdb(example, exes["energia"], events, shapes, template,
                         output / "Confronto_morfologia_MIT_BIH.png")
    return dict(file=path.name, campioni=len(raw), mancanti=int(np.maximum(0, np.diff(indices)-1).sum()),
                salti_indice=int(np.count_nonzero(np.diff(indices) != 1)),
                marcatori_csv=len(esp) if "picco_esp32" in meta else "",
                riepilogo_esp32=meta.get("battiti_esp32", ""),
                precedente=len(old), energia=len(peaks), confronto_offline=len(offline),
                accordo_precedente=len(match_beats(offline, old, 18)),
                accordo_energia=len(match_beats(offline, peaks, 18)),
                qualita_coerente_pct=round(100*np.mean(quality == "coerente"), 1),
                forma_diversa=sum(e["esito"] == "forma_diversa" for e in events),
                anticipati_e_diversi=sum(e["esito"] == "anticipato_e_diverso" for e in events))
