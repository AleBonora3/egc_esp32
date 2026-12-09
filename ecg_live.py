"""Anteprima locale del tracciato e dei marcatori ricevuti dall'ESP32."""

from collections import deque
from concurrent.futures import ThreadPoolExecutor
from threading import Event, Lock
import tkinter as tk
from tkinter import ttk


WINDOW_SECONDS = 8
UPDATE_MS = 80
INK = "#14323c"
GRID = "#dbe6e7"
TRACE = "#117e81"
MARKER = "#b44c13"


class LiveTrace:
    def __init__(self, sample_rate):
        capacity = WINDOW_SECONDS * sample_rate + 1
        self.samples = deque(maxlen=capacity)
        self.peaks = deque(maxlen=capacity)
        self.sample_count = self.beat_count = 0
        self.rr_count = self.rr_sum = 0
        self.last_rr = 0
        self.lock = Lock()
        self.stop_requested = Event()

    def sample(self, index, counts):
        with self.lock:
            if self.samples and index <= self.samples[-1][0]:
                self.samples.clear()
                self.peaks.clear()
            self.samples.append((index, counts))
            self.sample_count += 1

    def beat(self, index, rr_us):
        with self.lock:
            self.peaks.append(index)
            self.beat_count += 1
            self.last_rr = rr_us
            if rr_us:
                self.rr_sum += rr_us
                self.rr_count += 1

    def snapshot(self):
        with self.lock:
            bpm = 60_000_000 * self.rr_count / self.rr_sum if self.rr_sum else None
            return list(self.samples), list(self.peaks), self.sample_count, self.beat_count, bpm, self.last_rr


def draw_trace(canvas, samples, peaks, sample_rate):
    width, height = canvas.winfo_width(), canvas.winfo_height()
    if width < 100 or height < 100:
        return
    canvas.delete("all")
    left, top, right, bottom = 72, 20, width - 18, height - 33
    if not samples:
        canvas.create_text(width / 2, height / 2, text="In attesa dei campioni", fill=INK)
        return

    end = max(samples[-1][0], WINDOW_SECONDS * sample_rate)
    start = end - WINDOW_SECONDS * sample_rate
    visible = [(index, counts) for index, counts in samples if index >= start]
    valid = [(index, counts) for index, counts in visible if -131072 < counts < 131071]
    values = [counts for _, counts in (valid or visible)]
    low, high = min(values), max(values)
    padding = max(10, (high - low) * 0.1)
    low, high = low - padding, high + padding

    def x(index):
        return left + (index - start) * (right - left) / (end - start)

    def y(counts):
        return bottom - (counts - low) * (bottom - top) / (high - low)

    for level in range(5):
        counts = low + level * (high - low) / 4
        line_y = y(counts)
        canvas.create_line(left, line_y, right, line_y, fill=GRID)
        canvas.create_text(left - 8, line_y, text=f"{counts:.0f}", anchor="e", fill=INK)
    for second in range((start + sample_rate - 1) // sample_rate, end // sample_rate + 1):
        line_x = x(second * sample_rate)
        canvas.create_line(line_x, top, line_x, bottom, fill=GRID)
        canvas.create_text(line_x, bottom + 12, text=f"{second} s", fill=INK)

    previous = None
    points = []
    for index, counts in valid:
        if previous is not None and index != previous + 1:
            if len(points) >= 4:
                canvas.create_line(*points, fill=TRACE, width=1.5)
            points = []
        points.extend((x(index), y(counts)))
        previous = index
    if len(points) >= 4:
        canvas.create_line(*points, fill=TRACE, width=1.5)

    counts_by_index = dict(valid)
    for index in peaks:
        if index in counts_by_index:
            peak_x, peak_y = x(index), y(counts_by_index[index])
            canvas.create_oval(peak_x - 4, peak_y - 4, peak_x + 4, peak_y + 4,
                               fill=MARKER, outline="white")


def show_live(duration, sample_rate, source, record):
    try:
        root = tk.Tk()
    except tk.TclError as error:
        raise ValueError(f"Impossibile aprire la finestra ECG ({error}).") from error
    root.title("ECG in diretta")
    root.geometry("1000x560")
    root.minsize(630, 400)
    root.configure(background="#f3f7f7")
    trace = LiveTrace(sample_rate)
    panel = ttk.Frame(root, padding=18)
    panel.pack(fill="both", expand=True)
    ttk.Label(panel, text="ECG in diretta", font=("Segoe UI", 22, "bold")).pack(anchor="w")
    ttk.Label(panel, text=f"{source}  ·  {sample_rate} Hz  ·  Finestra di {WINDOW_SECONDS} s").pack(anchor="w")

    metrics = ttk.Frame(panel)
    metrics.pack(fill="x", pady=(14, 8))
    fields = [tk.StringVar(value="—") for _ in range(4)]
    for column, (label, value) in enumerate(zip(("Registrazione", "Battiti ESP32",
                                                 "BPM medio", "Ultimo RR"), fields)):
        tile = ttk.Frame(metrics)
        tile.grid(row=0, column=column, sticky="w", padx=(0, 12))
        metrics.columnconfigure(column, weight=1)
        ttk.Label(tile, text=label).pack(anchor="w")
        ttk.Label(tile, textvariable=value, font=("Segoe UI", 15, "bold")).pack(anchor="w")

    ttk.Label(panel, text="Segnale ADC (counts) e marcatori QRS", foreground=INK).pack(anchor="w")
    canvas = tk.Canvas(panel, background="white", highlightthickness=1, highlightbackground=GRID)
    canvas.pack(fill="both", expand=True, pady=(4, 6))
    legend = ttk.Frame(panel)
    legend.pack(fill="x")
    ttk.Label(legend, text="━  Tracciato acquisito", foreground=TRACE).pack(side="left")
    ttk.Label(legend, text="●  Marcatore ESP32", foreground=MARKER).pack(side="left", padx=16)

    status = tk.StringVar(value="Connessione alla scheda…")
    ttk.Label(panel, textvariable=status, wraplength=560).pack(side="left", anchor="sw", pady=(9, 0))

    def stop():
        trace.stop_requested.set()
        stop_button.configure(state="disabled")
        status.set("Chiusura della sessione e salvataggio del CSV…")

    stop_button = ttk.Button(panel, text="Termina e salva", command=stop, state="disabled")
    stop_button.pack(side="right", anchor="se", pady=(9, 0))

    with ThreadPoolExecutor(max_workers=1, thread_name_prefix="ecg-acquisition") as executor:
        acquisition = executor.submit(record, trace)

        def refresh():
            samples, peaks, sample_count, beat_count, bpm, rr = trace.snapshot()
            if samples:
                elapsed = min(duration, (samples[-1][0] + 1) / sample_rate)
                fields[0].set(f"{elapsed:.1f} / {duration} s")
                if not trace.stop_requested.is_set():
                    stop_button.configure(state="normal")
                    status.set(f"{sample_count} campioni ricevuti. Chiudendo la finestra, la registrazione prosegue.")
            fields[1].set(str(beat_count))
            fields[2].set(f"{bpm:.1f}" if bpm is not None else "—")
            fields[3].set(f"{rr / 1000:.0f} ms" if rr else "—")
            draw_trace(canvas, samples, peaks, sample_rate)

            if acquisition.done():
                stop_button.configure(state="disabled")
                error = acquisition.exception()
                if error is not None:
                    status.set(f"Errore durante l’acquisizione. {error}")
                else:
                    path, result = acquisition.result()
                    outcome = {"complete": "Acquisizione conclusa", "stopped": "Acquisizione arrestata",
                               "timeout": "Acquisizione terminata per timeout"}
                    message = outcome.get(result.status, "CSV salvato") if result else "CSV salvato"
                    status.set(f"{message}. File {path.name}")
                canvas.bind("<Configure>", lambda _: draw_trace(canvas, samples, peaks, sample_rate))
                return
            root.after(UPDATE_MS, refresh)

        def close_preview():
            if not acquisition.done():
                print("Anteprima chiusa. La registrazione prosegue fino al salvataggio del CSV.", flush=True)
            root.destroy()

        root.protocol("WM_DELETE_WINDOW", close_preview)
        root.after(0, refresh)
        try:
            root.mainloop()
            acquisition.result()
        except KeyboardInterrupt:
            trace.stop_requested.set()
            raise
