# BLE su ESP32-S3

Il firmware espone lo stato `ECG-S3 L4` e permette di scaricare le registrazioni chiuse sulla microSD. L'avvio manuale e il grafico live continuano a usare USB.

## Scaricare una registrazione da Windows

1. Con gli elettrodi scollegati, esegui **Build** e **Flash** del progetto aggiornato. Lascia inserita la microSD. Se Windows è già associato a ECG-S3, prova direttamente il comando seguente. Per la prima associazione segui la sezione dedicata più avanti.
2. A registrazione terminata, esegui da PowerShell nella cartella del progetto

```powershell
& 'C:\Program Files\Python313\python.exe' .\scarica_sd.py
```

3. Identifica la sessione per sorgente, dimensione e inizio UTC. Sostituisci il nome di esempio con quello elencato

```powershell
& 'C:\Program Files\Python313\python.exe' .\scarica_sd.py 1234ABCD.BIN --csv
```

Il client usa Bleak e il convertitore del progetto (richiede anche pyserial). Il trasferimento avviene via BLE senza occupare COM15. Il BIN originale rimane sulla scheda. Sul PC trovi la copia in `acquisizioni_ecg_locali`. Con `--csv` ottieni anche un CSV per il visualizzatore. Per un BIN già scaricato usa `python .\converti_sd.py .\acquisizioni_ecg_locali\1234ABCD.BIN`. I file esistenti vengono preservati.

Durante l'elenco o il download attendi la fine del comando prima di avviare un'acquisizione. Se la connessione cade, rilancia il download dall'inizio. Il client verifica dimensione, sequenza, sessione, CRC32 e record finale prima di pubblicare il BIN. Una sessione fermata con STOP può essere integra anche se il suo esito è `stopped`. Un file troncato viene rifiutato.

### Cache GATT dopo il flash

Se `verifica_ble.py` riesce ma `scarica_sd.py` non trova la caratteristica microSD, Windows potrebbe avere ancora la tabella GATT del firmware precedente. Lo script prova a rileggere il solo servizio ECG-S3. Se anche questa operazione fallisce, verifica di aver caricato il firmware aggiornato. In Windows rimuovi ECG-S3 dai dispositivi associati. Con la connessione chiusa digita `BLE FORGET` nel monitor seriale, attendi la conferma e ripeti l'associazione confrontando le sei cifre. Rilancia quindi `scarica_sd.py`.

### Protocollo dell'archivio

La caratteristica `ec640003-7954-4941-9501-880b1371f5a2` accetta scritture con risposta sulla connessione protetta. Il client abilita le indicazioni GATT, poi scrive `L` per l'elenco oppure `G` seguito dai quattro byte del nome esadecimale in little endian. Il firmware costruisce il percorso nella radice della microSD.

Ogni messaggio `F` contiene ID del file, dimensione in byte, inizio UTC in millisecondi e sorgente (formato Python `<IIqH`). I pacchetti `D` trasportano i byte originali del BIN. `Z` conclude la richiesta, `E` indica un errore. L'ESP32 aspetta la conferma di ciascuna indicazione e riutilizza il buffer da 4096 byte del task SD.

## Monitor seriale

Dopo i messaggi di avvio, il monitor lascia spazio al pairing. I messaggi periodici
`READY`, `IRQ` e `CODA` iniziano circa cinque secondi dopo `# BLE L4 OK`.
Se il PC si disconnette, tornano silenziosi fino alla prossima connessione protetta.
Windows può disconnettersi subito dopo l'associazione. In quel caso usa la verifica GATT qui sotto.

La registrazione USB può partire anche senza BLE. Lo script aggiornato
`acquisisci_calibrazione.py` invia `ECG STATUS` per ottenere subito la sorgente.
Durante la registrazione la diagnostica rimane attiva anche se il BLE si disconnette.

## Associazione su Windows

1. Per questa prova lascia il cavo degli elettrodi scollegato. Chiudi lo script di acquisizione che usa COM15.
2. In ESP-IDF 6.1 esegui Build, Flash e Monitor. Cerca `# BLE Visibile come ECG-S3`.
3. In Windows apri **Impostazioni → Bluetooth e dispositivi → Aggiungi dispositivo → Bluetooth** e scegli **ECG-S3**.
4. Confronta tutte le sei cifre di Windows e del monitor, compresi gli zeri iniziali. Solo se coincidono, digita `y` e Invio nel monitor e conferma su Windows. Per annullare usa `n` e Invio. Se Windows chiede di inserire un PIN, annulla.
5. Controlla che il monitor stampi `# BLE L4 OK | cifratura attiva | MITM | 128 bit`. La sola connessione BLE non prova il livello raggiunto.

Il monitor può restare aperto per la verifica GATT. Da una seconda PowerShell, nella cartella del progetto, esegui

```powershell
& 'C:\Program Files\Python313\python.exe' .\tools\verifica_ble.py
```

Il test usa Bleak per cercare la periferica e leggere il valore senza cache. Il pairing iniziale è affidato a Windows. Se la periferica è già connessa a un altro client, chiudi quel client prima di riprovare.

## Prove di sicurezza

- Al primo tentativo prova a rifiutare con `n`. Non deve comparire `L4 OK`. Ripeti l'associazione confermando entrambi i lati.
- Riavvia l'ESP32 e ripeti la lettura. Se entrambi conservano il bond, la cifratura viene ripristinata senza un nuovo confronto.
- Se rimuovi l'associazione da Windows, annulla eventuali finestre di pairing rimaste aperte. Nel monitor, a BLE disconnesso, digita `BLE FORGET` e premi Invio. Quando compare `# BLE Bond cancellati`, riassocia `ECG-S3` e confronta le nuove sei cifre. Il comando elimina le associazioni BLE conservate sulla scheda e lascia intatto il resto della flash. Per usare di nuovo un altro dispositivo precedentemente associato, rimuovi anche lì l'associazione prima di ripetere il pairing.
- Per tornare al grafico USB chiudi Monitor prima di avviare lo script di acquisizione.

## Scelte di configurazione

In `sdkconfig.defaults` il valore `CONFIG_BT_NIMBLE_SM_LVL=3` seleziona il livello 4.
`CONFIG_BT_NIMBLE_SM_SC_ONLY=1` impone Secure Connections e chiavi di 16 byte.
Legacy e chiavi di debug sono disattivati. La configurazione locale `sdkconfig` prevale sui default.
La persistenza NVS permette le riconnessioni. La cifratura del collegamento non protegge di per sé la memoria flash.

In `main/ecg_ble.c` NimBLE richiede MITM e dichiara DisplayYesNo. L'evento NUMCMP fornisce il numero e `ecg_ble_confirm()` restituisce la scelta. In futuro il display e due pulsanti potranno sostituire la console. Al momento il PC ospita entrambe le interfacce e deve essere fidato.

Il servizio usa `ec640001-7954-4941-9501-880b1371f5a2` e la caratteristica usa `ec640002-7954-4941-9501-880b1371f5a2`. La lettura richiede autenticazione, cifratura e chiave di 16 byte.

## Riferimenti

- [Espressif, NimBLE su ESP32-S3](https://docs.espressif.com/projects/esp-idf/en/v6.1/esp32s3/api-reference/bluetooth/nimble/index.html)
- [Espressif, opzioni Security Manager](https://docs.espressif.com/projects/esp-idf/en/v6.1/esp32s3/api-reference/kconfig-reference.html#config-bt-nimble-sm-lvl)
- [Esempio Espressif bleprph](https://github.com/espressif/esp-idf/tree/v6.1/examples/bluetooth/nimble/bleprph)
- [Bluetooth SIG, Security Manager Specification](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host/security-manager-specification.html)
