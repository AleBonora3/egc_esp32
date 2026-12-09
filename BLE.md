# Prima prova BLE su ESP32-S3

Il firmware espone una caratteristica di sola lettura con la stringa di prova `ECG-S3 L4`.
L'acquisizione, i CSV e il grafico live continuano a usare USB. Nessun campione ECG viene pubblicato via radio.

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
