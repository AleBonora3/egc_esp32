# Registrazione ECG su microSD

## Collegamenti a scheda spenta

Per il [breakout Adafruit 4682](https://learn.adafruit.com/adafruit-microsd-spi-sdio/pinouts) usa le sigle stampate sulla scheda. Alimentazione e segnali sono a 3,3 V. I 5 V possono danneggiare la microSD.

| Adafruit | ESP32-S3 DevKitC-1 |
| --- | --- |
| 3V | 3V3 |
| GND | GND |
| CS / D3 | GPIO5 |
| SI / CMD (MOSI) | GPIO6 |
| CLK | GPIO7 |
| SO / D0 (MISO) | GPIO8 |
| DET, D1, DAT2 | Lascia liberi |

La microSD usa SPI3 a massimo 10 MHz. Il MAX30003 resta su SPI2 con GPIO10–13 e interrupt su GPIO4. Verifica che la KEXIN da 32 GB sia in FAT32. Il firmware non formatta la scheda.

## Prima prova senza elettrodi

1. Inserisci la scheda prima di alimentare la ESP32-S3. Dal terminale ESP-IDF 6.1 nella cartella del progetto apri `idf.py menuconfig`.
2. In **ECG ESP32-S3** abilita **Use a deterministic synthetic ECG instead of the MAX30003**, lascia disattivati i salti sintetici e imposta **Record to microSD on boot** a 0. Salva e chiudi.
3. Esegui `idf.py -p COM15 build flash`. Chiudi il monitor seriale prima di avviare Python.
4. Esegui `python .\acquisisci_calibrazione.py --port COM15 --seconds 10 --source sintetica --verifica-sd`. Il comando usa il firmware installato, senza ripetere il flash. Cerca `# SD FILE`, `# SD READBACK CRC OK`, `# SD OK blocchi=11` e `TEST SD OK`. Per le prove sintetiche fino a 32 blocchi, il firmware riapre il file e verifica lunghezza, sequenza, ID e CRC di ogni blocco. Lo script salva il CSV USB anche se la verifica della microSD fallisce.
5. Per recuperare il file senza lettore segui [Scaricare una registrazione da Windows](BLE.md#scaricare-una-registrazione-da-windows). Se invece usi un lettore, attendi il riepilogo, spegni la scheda e sposta la microSD nel PC. Sostituisci lettera e nome file nell'esempio seguente.

```powershell
python .\converti_sd.py E:\1234ABCD.BIN
```

Il convertitore scrive in `acquisizioni_ecg_locali` e rifiuta di sovrascrivere file esistenti. Usa `--out altro.csv` per scegliere un nuovo percorso. Confronta il risultato con il CSV USB della stessa prova. A prova conclusa, disabilita la sorgente sintetica e ricompila per tornare al MAX30003.

## Se il montaggio fallisce

Il messaggio `failed to mount card (13)` corrisponde a `FR_NO_FILESYSTEM`. FatFs non ha riconosciuto un volume FAT valido. Controlla prima il formato e la stabilità delle letture. Un settore iniziale privo di firma non garantisce che la scheda sia vuota. Il messaggio `ECG END ... complete` riguarda l'elaborazione del segnale. La conferma della scrittura è `# SD OK`.

Se durante una scrittura compaiono `0x107` (timeout) o `0x108` (risposta non valida), attendi la fine del tentativo. A scheda spenta controlla i contatti 3V3 e GND, i cavetti SPI e l'inserimento della microSD. Evita di ripetere la formattazione come metodo di verifica. Per distinguere un difetto della scheda da un problema di cablaggio, prova il comando del punto 4 con una microSD FAT32 funzionante e un firmware sintetico già installato.

## Registrazione autonoma

Imposta **Record to microSD on boot** a una durata in secondi, ad esempio 60, poi compila e carica il firmware. A ogni accensione parte una sessione, senza invio dei campioni via USB. A fine sessione puoi avviarne altre da PC. Con 0 la scheda aspetta il comando del PC. Senza sincronizzazione l'inizio UTC resta vuoto e il tempo relativo deriva dagli indici a 256 Hz.

Prova prima con il monitor seriale per verificare la chiusura. Con il solo powerbank manca un indicatore visivo di esito. Lascia terminare la sessione e attendi alcuni secondi prima di spegnere. Non estrarre la scheda alimentata.

## Cosa viene salvato

Il task di analisi invia campioni, picchi e discontinuità a una coda separata da 512 elementi, con un posto riservato alla chiusura. Solo il task `ecg_sd` monta, scrive e smonta la microSD. Se la coda si riempie, gli scarti SD vengono contati separatamente da quelli USB. Il task seriale attende al massimo 3 secondi per la conferma finale. Dopo un timeout di chiusura occorre riavviare per riabilitare la SD.

Il file binario ECG1 contiene blocchi da 4.096 byte in little endian. Ogni blocco riporta sequenza, UTC iniziale, ID, sorgente, numero di record, frequenza e CRC32. I record includono indice e valore grezzo, picco e RR in microsecondi, oppure inizio di una discontinuità e numero di perdite di durata ignota. Il record finale contiene esito, scarti SD e durata. La saturazione si ricava dai valori estremi dei campioni.

Ogni blocco viene sincronizzato con `fsync`. Se il file resta leggibile dopo un reset, il convertitore recupera i blocchi consecutivi validi fino al primo errore. In assenza del record finale segnala `incomplete` e stima la durata dall'ultimo indice. Il CRC rileva errori accidentali. I dati sulla microSD sono in chiaro e privi di autenticazione crittografica.
