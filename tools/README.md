# Replay ECG a 256 Hz

Il rilevatore in `main/ecg_detector.c` applica un FIR simmetrico a 49 coefficienti e calcola l'energia media su 19 campioni. Verifica che il candidato sia il massimo in una finestra di 52 campioni per lato, quindi cerca l'estremo del segnale originale più vicino alla deflessione dominante. Accetta entrambe le polarità. Il marcatore conserva l'indice originale anche se la decisione arriva circa 0,33 s più tardi. Gli RR ripartono alla ripresa dopo un gap o una saturazione. Ai bordi del tratto servono campioni sufficienti per calcolare il filtro.

All'interno di un tratto continuo, la soglia è il maggiore fra 20 counts² e il 14% della mediana delle ultime cinque energie accettate. Le soglie sono empiriche. I campioni originali vengono esportati prima dell'analisi e conservano i filtri hardware del MAX30003. La banda del FIR riguarda il rilevamento dei QRS. La vista offline usa un filtro separato da 0,5 a 35 Hz applicato avanti e indietro.

## Visualizzare durante l'acquisizione

```powershell
python .\acquisisci_calibrazione.py --port COM15 --seconds 300 --source ecg --live
```

Il grafico scorre sugli ultimi otto secondi. Usa i campioni inviati dalla scheda e aggiunge i marcatori QRS quando arrivano dagli stessi dati seriali. L'anteprima usa Tkinter e il salvataggio CSV segue il percorso abituale. Il pulsante **Termina e salva** chiude la sessione. Chiudere solo la finestra lascia proseguire la registrazione.

## Rielaborare i CSV locali

Servono Python con NumPy, SciPy e Matplotlib, Git e GCC disponibile nel PATH. Avvia il comando dalla cartella del progetto.

```powershell
python tools/replay_ecg.py
```

Il comando compila lo stesso C usato dal firmware e il rilevatore precedente dal commit `14657b7`. I CSV di partenza rimangono nella cartella delle acquisizioni. I risultati vanno in `acquisizioni_ecg_locali/replay` per impostazione predefinita.

- `riepilogo.csv` confronta conteggi e concordanza con un rilevatore offline. Quest'ultimo usa una stima separata e serve da confronto tecnico.
- `*_qualita.csv` riporta finestre di circa quattro secondi. I criteri sono concordanza dei rilevatori entro 18 campioni, deriva della linea di base, energia ad alta frequenza e presenza di segnale utilizzabile.
- `*_eventi.csv` registra indice, RR precedente e successivo, correlazione col modello mediano e motivo dell'eventuale segnalazione. Il modello si ricava dai tratti coerenti della stessa acquisizione e si allinea fino a sette campioni. Un evento è marcato come anticipato e diverso se l'RR è sotto l'80% della mediana locale e la correlazione è sotto 0,85.
- In `Analisi_ECG_MAX30003.html` apri il CSV originale. Il grafico usa i marcatori `picco_esp32` se la colonna è presente. Per i CSV privi della colonna usa il rilevatore interno del visualizzatore. L'importazione del file opzionale `*_eventi.csv` con **Marcatori del replay** sostituisce le annotazioni in memoria. La navigazione e le correzioni manuali restano disponibili.

Le etichette di qualità sono sperimentali e possono sbagliare. Un evento da verificare va mantenuto sul grafico anche se la sua forma è molto diversa dal modello. Il conteggio da firmware comprende i candidati dei tratti disturbati.

## Confrontare con PhysioNet

Installa anche `wfdb` per leggere i file pubblici `hea`, `dat` e `atr`. Indica la cartella che contiene direttamente questi file, al livello delle registrazioni principali.

```powershell
python tools/replay_ecg.py --mit-dir C:\dati\mitdb --out C:\dati\esiti_mitdb
python tools/replay_ecg.py --mit-dir C:\dati\nstdb --out C:\dati\esiti_nstdb
python tools/replay_ecg.py --reference-record C:\dati\mitdb\119
```

Si usa MLII se disponibile, altrimenti il primo canale. Il ricampionamento passa da 360 a 256 Hz con un rapporto 32/45. La conversione nominale a 2621,44 counts/mV simula il guadagno del MAX30003 senza riprodurre le condizioni del tuo montaggio degli elettrodi. L'abbinamento è uno a uno in ordine temporale, con tolleranze di ±50 e ±150 ms. Il benchmark misura il rilevamento dei complessi, anche quelli con annotazione V. La colonna `pvc_rilevati` conta i marcatori abbinati alle annotazioni V del dataset. Non valuta la classificazione.

- [MIT-BIH Arrhythmia Database](https://physionet.org/content/mitdb/1.0.0/)
- [MIT-BIH Noise Stress Test Database](https://physionet.org/content/nstdb/1.0.0/)
