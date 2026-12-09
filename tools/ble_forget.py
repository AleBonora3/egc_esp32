"""Invia BLE FORGET sulla seriale USB e attende l'esito del firmware."""

import argparse
from time import monotonic

import serial


def forget(port_name):
    with serial.Serial(baudrate=115200, timeout=0.25, write_timeout=1) as port:
        port.port = port_name
        port.dtr = False
        port.rts = False
        port.open()
        port.write(b"BLE FORGET\n")
        deadline = monotonic() + 5
        while monotonic() < deadline:
            line = port.readline().decode("utf-8", errors="replace").strip()
            if line.startswith("# BLE Bond cancellati"):
                print(line)
                return
            if line.startswith(("# BLE Cancellazione bond", "# BLE Chiudi la connessione")):
                raise SystemExit(line)
    raise SystemExit("Nessuna risposta a BLE FORGET. Verifica di aver flashato il firmware aggiornato.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Cancella i bond Bluetooth salvati sull'ESP32.")
    parser.add_argument("--port", required=True, help="Porta USB seriale della scheda, per esempio COM15")
    args = parser.parse_args()
    try:
        forget(args.port)
    except serial.SerialException as exc:
        raise SystemExit(f"Errore su {args.port}. Chiudi ESP-IDF Monitor e riprova.\n{exc}") from exc
