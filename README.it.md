# Bosch eBike Smart System – Integrazione per Home Assistant

[![hacs_badge](https://img.shields.io/badge/HACS-Custom-41BDF5.svg)](https://github.com/hacs/integration)
[![HA Version](https://img.shields.io/badge/Home%20Assistant-2024.1%2B-blue.svg)](https://www.home-assistant.io/)

> [Deutsch](README.md) | [English](README.md#english) | [Nederlands](README.nl.md) | [Français](README.fr.md) | **Italiano** | [Español](README.es.md) | [Čeština](README.cs.md)

> **⚠️ Nota di aggiornamento (da v1.17.6):** La cartella dell'integrazione ora si chiama `ha_bosch_ebike` (prima `bosch_ebike`). La tua configurazione, i dispositivi e le impostazioni restano invariati. Se dopo l'aggiornamento (tramite HACS o Marketplace) sono presenti **entrambe** le cartelle in `config/custom_components/`, elimina una volta la vecchia `bosch_ebike` e riavvia Home Assistant.

> ### ⚠️ Requisito regionale
> Questa integrazione è pensata per un account Bosch SingleKey ID **registrato nell'UE**. Utilizza l'API ufficiale Bosch Data Act, che Bosch mette a disposizione per gli account UE. Per le altre regioni non c'è alcuna garanzia: gli account di quelle regioni possono essere rifiutati dall'endpoint API e l'integrazione non riesce allora ad autenticarsi. La testimonianza qui sotto mostra però che con un account statunitense può funzionare.
>
> **Testimonianza dagli Stati Uniti (novembre 2026):** con un account SingleKey ID registrato negli Stati Uniti (Smart System) la configurazione funziona completamente: registrare l'app nel portale Data Act, configurare l'integrazione **e poi attivare la condivisione dei dati (passo 5)**. Senza il passo 5 l'accesso riesce, ma Bosch restituisce **0 bici e 0 tour senza alcun messaggio di errore**: completa prima il passo 5 e ricarica l'integrazione prima di supporre un blocco regionale.
>
> Finché manca la condivisione dei dati, Home Assistant mostra in **Impostazioni → Sistema → Riparazioni** l'avviso **«Bosch non indica nessuna bici per …»**. Scompare appena Bosch indica una bici.

> ### 🔌 Veri dati live via Bluetooth (smart system v19+)
> Oltre all'integrazione, questo repo contiene anche una **bridge BLE ESPHome** che trasforma un ESP32 in un ponte verso il **Bosch eBike Live Data Interface**. In questo modo SoC della batteria, velocità, chilometraggio & co. arrivano in tempo reale in Home Assistant. Da poco è disponibile anche una **bridge doppia**: un singolo ESP32 si collega così contemporaneamente a due eBike Bosch.
>
> 🚀 **Flash senza installare ESPHome**: collega un ESP32 (o ESP32-C3, ad es. "C3 Mini") via USB, apri in Chrome / Edge **[https://xunil99.github.io/ha-bosch-ebike/](https://xunil99.github.io/ha-bosch-ebike/)** e clicca su *Install*. L'installer riconosce automaticamente il chip e flasha il firmware adatto (inclusa la variante bridge doppia). La configurazione Wi-Fi avviene nello stesso passaggio nel browser. Guida completa (DE/EN) incl. abbinamento tramite l'app Flow: [`esphome/`](https://github.com/Xunil99/ha-bosch-ebike/tree/main/esphome).
>
> **Un grandissimo grazie a PEPITO82** per i test instancabili della bridge doppia: senza questi test, la bridge doppia non funzionerebbe ancora oggi, e avrei abbandonato il progetto da tempo.

> ### 🖥️ Opzionale: display da 4,3" per data, meteo e dati live
> Oltre alla bridge è ora disponibile un secondo firmware per il **Guition/Sunton JC4827W543** (ESP32-S3 con touchscreen IPS da 4,3"). Legge i sensori della bridge da Home Assistant e mostra data, ora, meteo e fino a due eBike in parallelo. Gli utenti esistenti della bridge non devono cambiare nulla: il display è puramente aggiuntivo. Guida alla configurazione: [`esphome/DISPLAY.md`](https://github.com/Xunil99/ha-bosch-ebike/blob/main/esphome/DISPLAY.md).

---

## Italiano

### Descrizione

Questa integrazione custom collega il tuo **Bosch eBike Smart System** a Home Assistant. Legge i dati della bici (chilometraggio, ore motore, cicli di ricarica della batteria) e i dati delle attività (ultimo giro, velocità, cadenza, potenza) direttamente dall'API ufficiale Bosch Data Act.

**Sono supportate esclusivamente le eBike con Bosch Smart System** (non il sistema Classic Line).

### 🆕 eBike System 2 (BES2) – NUOVO, attualmente in fase di test (alpha)

L'integrazione ora supporta **anche** il più vecchio **eBike System 2 (BES2)**, oltre allo Smart System. Gli utenti esistenti dello Smart System **non sono interessati**: il sistema si sceglie **per ogni voce di integrazione**, la tua configurazione esistente resta invariata.

> **⚠️ Nota:** Il supporto per BES2 è **nuovo e attualmente in fase di test (alpha)**.

**Configurazione (differenza rispetto allo Smart System):** nel portale Bosch Data Act ([portal.bosch-ebike.com/data-act](https://portal.bosch-ebike.com/data-act)), i possessori di BES2 accedono tramite **"Bosch eBike Connect user? Log in here"** (l'identità eBike Connect), **non** tramite SingleKey ID, e creano un'App / Client-ID come al solito. Quando aggiungi l'integrazione in Home Assistant, scegli **eBike System 2** nel **primo passaggio (selezione del sistema)** e inserisci poi la Client-ID. Per **concedere l'accesso ai dati**, il normale punto d'ingresso su flow.bosch-ebike.com spesso non funziona per gli account eBike Connect: usa invece questo link diretto, che ti autentica come utente eBike Connect e ti porta alla pagina Data Act corretta: [flow.bosch-ebike.com/login?returnTo=%2Fdata-act&kc_idp_hint=ebike-connect](https://flow.bosch-ebike.com/login?returnTo=%2Fdata-act&kc_idp_hint=ebike-connect). Attiva lì l'**interruttore (toggle)** per il Client creato in precedenza.

**Set di dati ridotto rispetto allo Smart System.** BES2 fornisce meno dati:

- **Disponibili:** i giri (distanza, durata, velocità media/max, cadenza, potenza, dislivello, calorie, opzionalmente la frequenza cardiaca tramite il dettaglio dell'attività), le statistiche complessive e la traccia GPS sulla mappa.
- **Non disponibili:** chilometraggio, autonomia per modalità di assistenza, prossimo tagliando, cicli di ricarica della batteria / Wh nell'arco di vita / State of Health, furto/posizione e la bridge BLE live.

Queste entità semplicemente non esistono per le bici BES2.

### 🆕 COBI (SmartphoneHub, beta)

Dalla versione 1.20.0 l'integrazione legge anche **COBI**, cioè lo **SmartphoneHub con l'app COBI.Bike**. Bosch offre per questo un'interfaccia dedicata nel portale Data Act, la "Activity & Hub API (COBI)". Smart System ed eBike System 2 restano invariati: il sistema si sceglie per ogni voce dell'integrazione.

**Cosa ottieni**

- Sensori dell'ultimo giro: data, inizio, fine, distanza, durata, dislivello positivo, velocità media, velocità massima e giorni dall'ultimo giro
- Totali su tutti i giri: numero, distanza (sommata dai tuoi giri), durata, dislivello positivo e velocità media
- Distanza e numero di giri per questa settimana (da lunedì), questo mese e quest'anno
- Un dispositivo per ogni SmartphoneHub con numero di serie, ruolo (proprietario o ospite) e data di attivazione
- L'evento `ha_bosch_ebike_new_activity` a ogni nuovo giro

**Cosa manca perché Bosch non lo fornisce per COBI:** batteria, contachilometri della bici, motore, percorso sulla mappa, frequenza cardiaca, calorie, cadenza e potenza. Le mappe (2D, 3D, heatmap) restano vuote per COBI.

**Configurazione**

1. Crea un'app nel portale Bosch Data Act come descritto al passo 1 (stessi redirect URI e login URL dello Smart System). Lì accedi con il tuo SingleKey ID. Se usi già lo Smart System, puoi usare la stessa app e la stessa Client-ID.
2. Aggiungi l'integrazione in Home Assistant e scegli **"COBI (SmartphoneHub, COBI.Bike app)"** al primo passo.
3. Inserisci la Client-ID e accedi presso Bosch.

I dati vengono letti ogni 30 minuti. Cambiano solo dopo che l'app COBI.Bike ha trasmesso un giro. Per leggerli subito usa l'azione `homeassistant.update_entity` su uno dei sensori.

Se Home Assistant mostra in **Impostazioni → Sistema → Riparazioni** il messaggio che Bosch non fornisce dati COBI, Bosch non ha restituito né un hub né un giro. Di solito la condivisione dei dati non è ancora attiva.

**Note sulla beta**

- Il passo di configurazione ha una sezione chiusa **"Advanced (for testing only)"** con il campo **"Login route (kc_idp_hint)"**. Lascialo vuoto. Serve solo per provare un'altra via di accesso se l'accesso con SingleKey ID non funziona.
- Il file di diagnostica aiuta nei test: **Impostazioni → Dispositivi e servizi → Bosch eBike → ⋮ → Scarica diagnostica**. Per COBI la parte scritta dall'integrazione contiene solo nomi di campi e conteggi: nessuna posizione e nessun numero di serie. Home Assistant aggiunge informazioni generali come versione e fuso orario.
- Bosch non indica in quale unità fornisce il tempo di guida. L'integrazione la riconosce da sola. Se il tempo di guida manca, il sensore mostra il tempo dall'inizio alla fine del giro (attributo `estimated`).
- I giri senza motore (BIOBIKE) vengono contati. L'attributo `rides_by_bike_type` dei sensori dei totali mostra la suddivisione.

### Funzionalità

- **Dati della bici:** chilometraggio, ore motore (totali e con assistenza), velocità massima di assistenza, modalità di assistenza attive, velocità dell'assistenza alla spinta, chilometraggio del prossimo tagliando
- **Dati della batteria:** Wh erogati nell'intera vita utile, cicli di ricarica (totali, sulla bici, esterni)
- **Ultimo giro:** distanza, durata, velocità media/massima, cadenza (media/max), potenza del ciclista in watt (media/max), calorie consumate, dislivello (salita/discesa), titolo, data
- **Statistiche complessive:** numero totale di giri, distanza totale, tempo di guida totale, calorie totali, dislivello totale, valori medi di velocità/potenza/cadenza su tutti i giri
- **Export delle tracce GPS:** esportazione di tutti i giri come file GPX (con velocità, cadenza e potenza come Garmin TrackPointExtension)
- **Visualizzazione interattiva su mappa:** custom card Lovelace con tracce GPS, colorazione in base alla velocità, selettore di data e navigazione prev/next
- **Mappa 3D con chase-cam, slider temporale e ombre degli edifici:** custom card Lovelace (`bosch-ebike-3d-map-card`) per la vista di dettaglio del tour, con edifici 3D, una telecamera che segue la bici da dietro, velocità di riproduzione proporzionale (default 60× il tempo reale) e ombre proiettate in base alla posizione del sole all'ora del tour (MapLibre + OpenFreeMap, gratuiti e senza API key)
- **Dashboard card con foto della bici, dati live e controllo della ricarica:** custom card Lovelace (`bosch-ebike-dashboard-card`) con foto personalizzata della bici, chilometraggio, livello della batteria, stato di ricarica, sensore opzionale di potenza di ricarica, slider per il SoC target e pulsanti Start/Stop tramite una presa smart
- **Rinnovo automatico del token** tramite refresh token
- **Intervallo di polling di 10 minuti** (al primo avvio vengono importati tutti i giri)

### 🆕 Dati live via Bluetooth (bridge ESPHome)

Oltre all'integrazione cloud, nella sottocartella [`esphome/`](https://github.com/Xunil99/ha-bosch-ebike/tree/main/esphome) trovi un **ESPHome external component** che trasforma un ESP32 in un ponte verso il **Bosch eBike Live Data Interface (LDI)** (BLE, smart system v19+). In questo modo i valori in tempo reale (velocità, SoC della batteria, cadenza, potenza del ciclista, chilometraggio, stato delle luci, stato del blocco, …) arrivano in HA come sensori ESPHome – a complemento dello storico dei tour basato sul cloud.

🚀 **La via più rapida senza conoscenze di ESPHome**: collega l'ESP32, apri in Chrome / Edge **https://xunil99.github.io/ha-bosch-ebike/** e tocca *Install*. Flash del firmware e configurazione Wi-Fi avvengono interamente nel browser – non serve alcuna installazione di ESPHome.

Guida completa: **[esphome/README.md](https://github.com/Xunil99/ha-bosch-ebike/blob/main/esphome/README.md)**

> **Progetti correlati:** Nessun ESP32 a portata di mano, ma un Raspberry Pi? [ha-bosch-ebike-pibridge](https://github.com/possm/ha-bosch-ebike-pibridge) di [@possm](https://github.com/possm) è un porting della community in Python (BlueZ + MQTT) che gira direttamente sul Pi, supporta **due bici contemporaneamente** e include un proprio dashboard web.

#### Usare i valori live per il calcolo esatto del tour (opzionale, da v1.10.0)

Quando la bridge è in funzione, nelle **opzioni dell'integrazione** (HA → *Impostazioni → Dispositivi e servizi → Bosch eBike → Configura*) puoi impostare due sensori:

- **Sensore live del chilometraggio** (ad es. `sensor.ebike_odometer_live`)
- **Sensore live del livello batteria** (ad es. `sensor.ebike_battery_soc_live`)

Se impostati, a ogni aggiornamento dei tour l'integrazione interroga il recorder di HA per il valore di questi sensori all'inizio e alla fine del tour. Dalle differenze risultano:

- **Distanza esatta del tour** (differenza di chilometraggio invece del calcolo GPS dal cloud).
- **Consumo esatto della batteria in Wh** ((SoC iniziale − SoC finale) × capacità della batteria / 100).

Questi valori sostituiscono la precedente stima basata su snapshot nei sensori *Last Ride Distance*, *Battery Consumption Wh*, *consumo %* ecc. Se all'inizio o alla fine del tour non era disponibile alcun campione BLE entro la finestra di tolleranza (±5 min) (bici fuori portata), l'integrazione ricade in modo trasparente sulla vecchia logica cloud. Entrambi i campi sono opzionali e indipendenti – puoi anche impostarne solo uno dei due.

### 🆕 Dati in tempo reale dall'app EBikeData

L'app per iPhone [EBikeData](https://apps.apple.com/it/app/ebikedata/id6760475380) può inviare a Home Assistant i valori in tempo reale della tua bici Smart System finché è collegata alla bici via Bluetooth: livello della batteria, energia residua, temperatura della batteria, velocità, modalità di assistenza, potenza del ciclista e del motore, cadenza, contachilometri, quota propria e pendenza. Facoltativamente (da attivare nell'app) anche la posizione.

La parte dell’app arriva con EBikeData 2.2. Finché questa versione non è nell’App Store, è disponibile come beta TestFlight: [partecipa alla beta](https://testflight.apple.com/join/wn9vcGV3).

Come configurarlo:
1. Apri **Impostazioni → Dispositivi e servizi → Bosch eBike → Configura → Live data from EBikeData**.
2. Attiva **Receive live data from EBikeData** e salva.
3. Inserisci l'URL del webhook mostrato in EBikeData in **Account → Home Assistant**: incollalo, scansiona il codice QR dalla notifica oppure tocca sull'iPhone il link «Open in EBikeData on the iPhone». Con Home Assistant Cloud c'è anche un URL cloud che funziona pure fuori casa.

I valori compaiono come sensori «Live …» sul dispositivo della bici, insieme a «Live status» (attivo, collegato senza valori, scollegato), «Live last update» e, appena arriva una posizione, il tracker «Live location». Dopo 10 minuti senza messaggi o alla disconnessione i valori diventano «non disponibili». L'app invia al massimo ogni 15 secondi, e in background solo finché è già in esecuzione via Bluetooth.

**Sensori di cronologia (opzionale, sperimentale):** Senza rete in viaggio, i valori in tempo reale di quel periodo vanno persi. Il secondo interruttore **Keep history sensors for values sent later** nello stesso menu crea in più sensori «History …» per ogni bici. Ricevono ogni valore in tempo reale con l'ora della misura, e l'app consegna i valori mancati appena Home Assistant è di nuovo raggiungibile (fino a 7 giorni indietro, senza posizione). Nel grafico l'uscita risulta così continua; restano aperti solo i primi secondi di un'interruzione. Questi sensori sono pensati solo per i grafici: automazioni e aiutanti reagirebbero a valori vecchi, per questo restano i sensori «Live …». Raddoppiano all'incirca ciò che i dati in tempo reale scrivono nel recorder, e la cronologia arriva indietro quanto conserva il tuo recorder (10 giorni per impostazione predefinita). Per loro non ci sono statistiche a lungo termine. La consegna successiva richiede EBikeData 2.8.2 o successiva; con le versioni precedenti dell'app i sensori mostrano gli stessi valori dei sensori Live.

L'URL è la password: chi la conosce può inviare valori, quindi non condividerla. Solo per lo Smart System, non per eBike System 2 o COBI.

### Requisiti

1. Una eBike con **Bosch Smart System** (ad es. Performance Line CX, SX, ecc.)
2. Un account **Bosch SingleKey ID** ([singlekey-id.com](https://singlekey-id.com))
3. Accesso al **portale Bosch eBike Flow** ([portal.bosch-ebike.com](https://portal.bosch-ebike.com))

---

### Guida passo passo

#### Requisiti

1. Un account **Bosch SingleKey ID** – se non ne hai ancora uno, creane uno su [singlekey-id.com](https://singlekey-id.com)
2. La tua eBike deve essere collegata all'app **Bosch eBike Flow** ([iOS](https://apps.apple.com/app/bosch-ebike-flow/id1504451498) / [Android](https://play.google.com/store/apps/details?id=com.bosch.ebike))

---

#### Passo 1: registrare l'app nel portale Bosch Data Act

1. Vai su [portal.bosch-ebike.com/data-act/app](https://portal.bosch-ebike.com/data-act/app)
2. Accedi con la tua **SingleKey ID**
3. Clicca su **"Crea app"**
4. Compila il modulo:
   - **Nome app:** ad es. `Home Assistant`
   - **Confidential client:** lascia **OFF**

   > **Attenzione, facile da confondere:** i due campi seguenti sono entrambi indirizzi `my.home-assistant.io` e a prima vista si somigliano. **L'ordine nel modulo Bosch potrebbe differire da questa tabella** - inserisci ogni valore nel campo con il **nome corrispondente**, non in base alla posizione. Se li scambi, otterrai "Invalid parameters are given" cliccando su "Service aktivieren", oppure "Invalid parameter: redirect_uri" da Bosch durante l'autorizzazione in Home Assistant.

   | Campo nel modulo Bosch | Valore | A cosa serve |
   |---|---|---|
   | **Redirect URI** | `https://my.home-assistant.io/redirect/oauth` | Indirizzo di ritorno **dopo** il login su Bosch (callback OAuth) - deve essere esattamente questo, è il redirect ufficiale di "My Home Assistant" tramite cui Home Assistant completa automaticamente il login. |
   | **Login URL** | `https://my.home-assistant.io/redirect/config_flow_start/?domain=ha_bosch_ebike` | Link che **"Service aktivieren"** nell'eBike Manager apre per **avviare** il flusso di configurazione direttamente nella tua istanza Home Assistant. |

   > **Nota:** L'integrazione "My Home Assistant" deve essere attivata in HA (lo è di default). Se l'hai disattivata, inserisci invece `https://<il-tuo-URL-HA>/auth/external/callback` in **Redirect URI**.

5. Dopo la creazione ricevi una **Client-ID** (nel formato `euda-xxxxxxxx-...`).

#### Passo 2: salvare la Client-ID

Copia la **Client-ID** – ti servirà tra poco.

#### Passo 3: installare l'integrazione in Home Assistant

Installa l'integrazione tramite il **Marketplace** (da Home Assistant 2026.11, sostituisce HACS) oppure tramite **HACS** (fino alla 2026.10), vedi la sezione più sotto, e riavvia Home Assistant. Solo dopo il link di autorizzazione dell'eBike Manager può aprire il flusso di configurazione.

#### Passo 4: configurare l'integrazione (tramite "Service aktivieren")

1. Apri **Il mio eBike → eBike Manager** e la sezione **Data Act** (raggiungibile tramite **[flow.bosch-ebike.com](https://flow.bosch-ebike.com)**).
2. Sulla voce dell'app creata al passo 1, clicca su **"Service aktivieren"**. Si apre quindi automaticamente la tua istanza Home Assistant (tramite la Login URL registrata al passo 1).
3. In Home Assistant si apre il flusso di configurazione: **incolla la Client-ID**, **Autorizza**, accedi su Bosch e conferma.
4. L'integrazione è ora configurata - **ma le entità mancano ancora**. È normale, prosegui con il passo 5.

> **Nota:** In alternativa puoi aggiungere l'integrazione manualmente (**Impostazioni → Dispositivi e servizi → Aggiungi integrazione → "Bosch eBike"**, incolla la Client-ID, Autorizza). Niente localhost e niente copia e incolla: Home Assistant gestisce il ritorno dal login tramite il redirect "My Home Assistant", e l'access token e il refresh token vengono poi rinnovati automaticamente.

#### Passo 5: attivare la condivisione dei dati per bici

Senza condivisione attiva l'API risponde con **403 Forbidden** e non compare alcuna entità.

1. Torna in **Il mio eBike → eBike Manager → Data Act**.
2. Attiva l'**interruttore (toggle)** per il client creato al passo 1 - la condivisione vale **per bici**. Quando la condivisione è attiva, l'indicazione passa a **"Service deaktivieren"**.
3. In Home Assistant ricarica l'integrazione **Bosch eBike** (**⋮ → Ricarica**). Dopodiché tutte le **entità** sono presenti.

> **eBike System 2 (BES2):** con un account eBike Connect, il percorso «Il mio eBike → eBike Manager» spesso non porta alla pagina Data Act. Usa invece questo link diretto: [flow.bosch-ebike.com/login?returnTo=%2Fdata-act&kc_idp_hint=ebike-connect](https://flow.bosch-ebike.com/login?returnTo=%2Fdata-act&kc_idp_hint=ebike-connect). Attiva lì l'interruttore per il client del passo 1. Senza condivisione, per BES2 Bosch di solito non risponde con 403 ma con un elenco di bici vuoto; Home Assistant mostra allora in **Impostazioni → Sistema → Riparazioni** l'avviso **«Bosch non indica nessuna bici per …»**.

> **Più app registrate:** ogni app (Client-ID) registrata nel portale Data Act ha il proprio interruttore. Se oltre a Home Assistant usi una seconda app con una propria Client-ID, attiva la condivisione per entrambe. Se un'app funziona e Home Assistant no, di solito manca solo l'interruttore per il client di Home Assistant.

> Se ricevi ancora un 403 subito dopo l'attivazione o se mancano entità: attendi qualche minuto (l'autorizzazione si propaga lato server) e ricarica di nuovo.

#### Passo 6: configurare la vista mappa (opzionale)

L'integrazione include una card Lovelace interattiva per visualizzare le tue tracce GPS.

**Passo A: registrare la risorsa**

> **Nota:** Dalla versione 1.16.27 questa risorsa si registra **automaticamente** non appena Home Assistant è completamente avviato – in modo sicuro, senza modificare altre risorse esistenti (la variante difettosa e soggetta a perdita di dati delle versioni precedenti è stata sostituita). **Di norma quindi qui non devi fare nulla.** Solo se la card appare comunque come "Custom element doesn't exist" (ad es. perché gestisci le risorse in modalità YAML), aggiungila manualmente una volta come segue.

1. Vai su **Impostazioni → Dashboard**
2. Clicca in alto a destra sul **menu a tre puntini ⋮** → **Risorse**
3. Clicca su **+ Aggiungi risorsa** (in basso a destra)
4. Inserisci i seguenti dati:
   - **URL:** `/ha_bosch_ebike/bosch-ebike-map-card.js`
   - **Tipo di risorsa:** modulo JavaScript
5. Clicca su **Crea**

**Passo B: aggiungere la card al dashboard**

1. Apri il dashboard desiderato
2. Clicca in alto a destra sulla **matita ✏️** (modalità modifica)
3. Clicca su **+ Aggiungi scheda**
4. Scorri fino in fondo e seleziona **Manuale** (inserimento YAML)
5. Incolla il seguente codice:
   ```yaml
   type: custom:bosch-ebike-map-card
   height: 400
   ```
6. Clicca su **Salva**

> **Suggerimento:** Puoi regolare l'altezza (height) tra 200 e 1000 pixel. Consiglio: 400 per smartphone, 500 per desktop.

**La card mostra:**
- Traccia GPS con colorazione in base alla velocità (blu → verde → giallo → rosso)
- Marker di partenza (verde) e di arrivo (rosso)
- Informazioni sul giro (distanza, durata, velocità media/max, dislivello, calorie)
- Pulsanti **◀ Prev / Next ▶** e **selettore di data** per sfogliare tutti i giri
- **▶ Pulsante chase-cam** apre il tour attualmente visibile in un overlay a schermo intero con la riproduzione completa della card 3D (2D / 3D / satellite, slider, toggle nord fisso, schermo intero). Chiusura tramite il pulsante X o Escape.

> **Nota:** Se dopo un aggiornamento la card non viene visualizzata correttamente, svuota la cache del browser con `Ctrl+Shift+R` (hard reload).

> **Aggiornamento delle card (HACS o Marketplace):** Tutte e quattro le card Lovelace (Map, Heatmap, Calendar, Dashboard) si trovano in un unico file JS (`bosch-ebike-map-card.js`) e vengono aggiornate automaticamente insieme all'integrazione. Dopo un aggiornamento di versione tramite HACS o Marketplace esegui un hard reload della cache del browser, altrimenti il selettore delle card potrebbe non mostrare ancora una nuova card.

#### Installazione tramite Marketplace o HACS (alternativa)

**Manualmente nel Marketplace** (da Home Assistant 2026.11, sostituisce HACS):

1. Apri **Impostazioni → Marketplace**. Alla prima apertura devi accettare l'avviso.
2. Clicca in alto a destra su **Aggiungi dal collegamento**
3. Inserisci `https://github.com/Xunil99/ha-bosch-ebike` in **Collegamento GitHub** e clicca su **Aggiungi**. Serve una connessione a GitHub, il Marketplace la richiede.
4. Se il **Tipo** non viene riconosciuto, scegli **Integrazione** e clicca di nuovo su **Aggiungi**
5. Apri il repository nel Marketplace, clicca su **Installa** e riavvia Home Assistant

Se avevi installato l'integrazione con HACS: al primo avvio con Home Assistant 2026.11 il Marketplace rileva automaticamente i tuoi contenuti HACS, aggiornamenti inclusi, e HACS viene rimosso.

**Manualmente con HACS** (Home Assistant fino alla 2026.10):

1. Apri HACS in Home Assistant
2. Clicca su **"Repository personalizzati"** (tre puntini in alto a destra)
3. Aggiungi l'URL del repository: `https://github.com/Xunil99/ha-bosch-ebike`
4. Categoria: **Integrazione**
5. Installa l'integrazione e riavvia Home Assistant

---

### Più bici o più account

L'integrazione supporta sia più account sia più bici per account.

**Più account Bosch** (ad es. una bici per ogni membro della famiglia, ciascuno con la propria SingleKey ID):
1. Crea per ogni account una propria registrazione app nel portale Bosch Data Act, con una propria Client-ID
2. Aggiungi l'integrazione più volte (**Impostazioni → Dispositivi e servizi → + Aggiungi integrazione → Bosch eBike**) inserendo ogni volta l'altra Client-ID
3. Ogni istanza ha i propri sensori e i propri tour

**Una bici, più account** (tramite «Condividi eBike» nell'app Flow, ad es. una bici di famiglia): Bosch indica la stessa bici sotto ogni account, ma i tour appartengono all'account il cui smartphone era collegato durante il tour. Configura ogni account come descritto in **Più account Bosch**. L'istanza configurata per prima mantiene invariati i suoi sensori e la loro cronologia. Ogni ulteriore istanza riceve per questa bici un proprio dispositivo con il nome dell'istanza nel titolo (ad es. «Cargo Line (Sam)») e propri sensori, così i tour di entrambi gli account sono visibili uno accanto all'altro. Le ulteriori istanze si chiamano inizialmente «Bosch eBike 2», «Bosch eBike 3» e così via; rinomina l'istanza in Home Assistant (**Impostazioni → Dispositivi e servizi → Bosch eBike → ⋮ → Rinomina**) e il suo nome compare nel titolo del dispositivo.

**Più bici sotto un unico account** (ad es. due bici con la stessa SingleKey ID):
- L'integrazione crea automaticamente sensori separati per ogni bici (drive unit, batteria, service ecc.).
- I tour vengono assegnati alla bici il cui `bikeId` Bosch fornisce insieme al tour. Se manca o non appartiene a nessuna bici dell'account, subentra un'euristica (confronto del valore `odometer` specifico della bici con `startOdometer + distance` del rispettivo tour).

**Integrare le bici separatamente** (Smart System, alternativa all'assegnazione automatica): Bosch condivide i dati per bici e per app (passo 5 dell'installazione). Se per lo stesso account registri due app, ciascuna con una propria Client-ID, e nell'eBike Manager condividi ogni bici con una sola delle due app, in Home Assistant ottieni due istanze con una bici ciascuna. Ogni tour appartiene allora chiaramente alla propria bici e non resta nulla da assegnare. Procedi come descritto in **Più account Bosch**, ma accedi con lo stesso account Bosch per entrambe le istanze. Consiglio di [@JulianHock](https://github.com/JulianHock).

**Filtri nella card:** Non appena è presente più di un account e/o più di una bici, la card Lovelace mostra automaticamente due campi di selezione sopra la lista:
- **Account** (visibile solo con più account)
- **Bici** (visibile solo con più bici)

La selezione filtra i tour visualizzati in tempo reale; l'ordinamento funziona come di consueto all'interno del risultato filtrato.

Con **"Tutte le bici"** e più di una bici, al titolo del tour viene anteposto anche il nome di quella bici (es. "Trekking Rad — Bike Fahrt"), perché Bosch stesso spesso fornisce solo un titolo generico, quindi altrimenti non si capirebbe a quale bici appartiene un tour scorrendo la cronologia.

#### Fissare una card a un account o a una bici

Se una card deve mostrare in modo permanente esattamente un account o una bici (ad es. per avere due card affiancate per viste di confronto), inserisci nella configurazione della card `account_id` e/o `bike_id`. Il dropdown corrispondente viene quindi nascosto e il filtro è bloccato.

Puoi selezionare comodamente gli ID dai dropdown nell'editor (in alto a destra nella modifica della card) – non è necessario cercarli manualmente. Opzionalmente `title` può sovrascrivere l'intestazione della card:

```yaml
type: horizontal-stack
cards:
  - type: custom:bosch-ebike-map-card
    height: 400
    title: "La mia bici"
    account_id: <config_entry_id_account_a>
  - type: custom:bosch-ebike-map-card
    height: 400
    title: "Bici del partner"
    account_id: <config_entry_id_account_b>
```

Entrambe le card mostrano quindi sempre i tour dell'account bloccato e possono essere sfogliate indipendentemente l'una dall'altra nello storico dei tour con la selezione di data/ordinamento – ideale ad es. per confrontare direttamente due tour percorsi lo stesso giorno. Le stesse opzioni funzionano anche nella `bosch-ebike-heatmap-card`.

### POI lungo il percorso

Sulla mappa c'è un toggle 📍 nei controlli. Se attivato, in background viene avviata una query all'API Overpass che trova i seguenti punti lungo il percorso (max. ~500 m dal tracciato percorso):

- 🔌 **Stazioni di ricarica** (`amenity=charging_station`)
- 🛠️ **Negozi di biciclette** e stazioni di riparazione (`shop=bicycle`, `amenity=bicycle_repair_station`)
- 💧 **Acqua potabile** (`amenity=drinking_water`)
- 🚻 **Servizi igienici** (`amenity=toilets`)
- 🍽️ **Ristorazione** (ristoranti, caffè, birrerie all'aperto, fast food — `amenity=restaurant/cafe/biergarten/fast_food`)

Clic su un marker → popup con nome, orari di apertura/indirizzo/sito web (se presenti in OSM) e link a OpenStreetMap. Per ogni tour vengono mostrati fino a 100 marker; i risultati vengono memorizzati nella localStorage del browser.

### Promemoria di manutenzione

#### Impostare manualmente la scadenza del tagliando

Per ogni bici ci sono due entità modificabili:

- **`date.<bike>_service_due_date`** – data in cui è previsto il prossimo tagliando
- **`number.<bike>_service_due_odometer`** – chilometraggio al quale è previsto il prossimo tagliando

Finché non inserisci nulla, entrambe mostrano il valore dell'API Bosch (se lì presente), altrimenti nulla. Le modifiche alle entità sovrascrivono i valori Bosch e vengono usate per i promemoria di manutenzione.

Per annullare, ogni bici dispone di un pulsante **`button.<bike>_reset_service_due`** ("Reset Service Due"): elimina entrambi i valori manuali, dopodiché vale di nuovo il valore Bosch (o nulla, se Bosch non ne fornisce uno). Per il chilometraggio basta anche inserire `0`. Il pulsante serve perché il selettore di data di Home Assistant non prevede un valore vuoto.

#### Voci di manutenzione personalizzate

Oltre al tagliando fornito da Bosch (`Next Service Date`/`Next Service Odometer`) puoi creare voci di manutenzione personalizzate a piacere – ad es. cambio catena ogni 3000 km, ispezione ogni 365 giorni. Per ogni bici viene creato un sensore `Maintenance Items Due`; il suo valore è il numero di voci in scadenza imminente o scadute, l'attributo `items` elenca tutti i dettagli (chilometri restanti, giorni restanti).

**Creare una voce:** **Strumenti per sviluppatori → Servizi**, richiama il servizio `bosch_ebike.add_maintenance` con:
- `bike_id` (dall'attributo del sensore)
- `name` (ad es. "Cambio catena")
- `interval_km` e/o `interval_days`

**Contrassegnare una voce come completata:** servizio `bosch_ebike.complete_maintenance` con `bike_id` e `item_id` (dall'attributo del sensore). Reimposta data e chilometraggio a ora.

**Eliminare una voce:** servizio `bosch_ebike.remove_maintenance`.

**Eventi per le automazioni:** Al raggiungimento della soglia (default: 30 giorni / 200 km prima della scadenza) vengono generati eventi HA:
- `ha_bosch_ebike_service_due_soon` / `ha_bosch_ebike_service_overdue` (per il service Bosch)
- `ha_bosch_ebike_maintenance_due_soon` / `ha_bosch_ebike_maintenance_overdue` (per le voci personalizzate)

Con questi puoi ad es. creare una notifica push o un promemoria luminoso.

**Evento per i nuovi giri (da v1.19.36):** la prima volta che un giro concluso compare in un polling viene generato l'evento `ha_bosch_ebike_new_activity` – esattamente una volta per giro. I giri già presenti al momento della configurazione dell'integrazione volutamente **non** lo generano, così una nuova automazione non viene sommersa da centinaia di giri storici.

Il payload è piatto e già nelle unità usate dai sensori, quindi il template non deve fare alcun calcolo:

| Campo | Unità | Contenuto |
|---|---|---|
| `bike_id` | - | La bici a cui è stato attribuito il giro (può essere `null` sugli account con più bici) |
| `activity_id`, `title`, `start_time` | - | Identificativo, nome e orario di inizio del giro |
| `distance_km` | km | Distanza |
| `duration_min` | min | Tempo di guida senza soste |
| `average_speed`, `max_speed` | km/h | Velocità media e massima |
| `elevation_gain` | m | Dislivello in salita |
| `calories` | kcal | Calorie consumate |
| `has_tricks` | - | `true` quando Bosch fornisce dati Trick Check per il giro |
| `tricks` | - | I valori Trick Check completi, altrimenti `null` |

Ogni campo può essere `null` se Bosch non lo fornisce per quel giro. Tieni presente che Bosch pubblica un giro solo dopo che l'app lo ha caricato: l'evento arriva quindi quando il giro raggiunge il cloud, non nel momento in cui smetti di pedalare.

### Stima dell'autonomia

Per ogni bici ci sono due sensori che **stimano** l'autonomia — sulla base
del tuo consumo reale (media ponderata per distanza sugli ultimi ~500 km
di storico dei tour):

- **`Estimated Range (Full Battery)`** — autonomia stimata con batteria piena
  (capacità della batteria ÷ consumo medio in Wh/km). Solo da dati cloud,
  sempre disponibile.
- **`Estimated Range (Current)`** — autonomia residua stimata
  (livello attuale della batteria × capacità ÷ consumo medio). Compare solo
  se nelle opzioni dell'integrazione è collegato il **sensore live del
  livello batteria** della bridge ESPHome; si aggiorna immediatamente al
  variare del SoC.

> ⚠️ **È una stima, non una garanzia.** L'autonomia reale dipende fortemente
> da modalità di assistenza, topografia, vento, temperatura e condizioni
> della batteria. La base di calcolo è consultabile negli attributi del
> sensore (`wh_per_km`, `tours_used`, `window_km`). Finché sono disponibili
> meno di 3 tour o 30 km di dati di consumo, i sensori restano vuoti.

I tour la cui energia registrata è irrealisticamente bassa (sotto 2,5 Wh/km, oppure 0 Wh, di solito perché è stata rilevata solo in parte) vengono ignorati nella stima, perché farebbero sembrare l'autonomia troppo alta. Gli attributi `tours_ignored` e `tours_ignored_sample` mostrano quanti e quali sono, ciascuno con la fonte della sua energia (`cloud` = il contatore di energia del cloud Bosch, `ble_live` = il livello batteria live della bridge); `tours_used_by_source` conta i tour utilizzati per fonte, `wh_per_km_min` e `wh_per_km_max` indicano il loro intervallo. Anche i tour sotto i 5 km non vengono usati: un tour breve dice poco sull'autonomia di uno lungo ed è il più difficile da misurare con precisione. `tours_too_short` li conta. Se quasi tutti i tour vengono esclusi, i sensori restano vuoti finché non ci sono abbastanza tour utilizzabili. L'autonomia ufficiale Bosch per modalità, e come unico valore (il sensore `Range Band`, ad esempio «37–80 km»), non ne risente.

### Riepilogo della sessione di ricarica

Il cloud Bosch non conosce affatto il concetto di ricarica: comunica solo il livello di carica al momento dell'ultima sincronizzazione. Chi invece utilizza la [bridge ESPHome LDI](https://github.com/Xunil99/ha-bosch-ebike/tree/main/esphome) dispone di un **livello di carica live**, e tanto basta per ricostruire l'intera ricarica.

Se nelle opzioni è impostato un sensore live del livello batteria per una bici, per quella bici nasce il sensore **`Last Charge Energy`** (Wh). Il suo valore è l'energia immessa durante l'ultima ricarica completata, calcolata dall'aumento del livello di carica e dalla capacità della batteria configurata. Sono disponibili questi attributi:

| Attributo | Contenuto |
|---|---|
| `start_soc`, `end_soc`, `soc_delta` | Livello di carica all'inizio e alla fine e la relativa differenza (%) |
| `energy_wh` | Energia immessa, in Wh (`null` se la capacità non è nota) |
| `duration_min` | Durata della ricarica in minuti |
| `started_at`, `ended_at` | Inizio e fine come timestamp ISO 8601 |
| `signal_gaps` | Quante volte il sensore live è venuto a mancare durante la ricarica |
| `in_progress` | `true` finché una ricarica è in corso |

**Perché tutto questo resiste alle interruzioni di collegamento:** una bridge BLE ogni tanto perde la bici – è la normalità, non l'eccezione (vedi issue #68). Per questo un'interruzione non conclude **mai** una ricarica: viene solo conteggiata in `signal_gaps`. Altrimenti ogni breve allontanamento dalla portata radio verrebbe segnalato come una ricarica completata del 20 %.

Una ricarica è considerata conclusa quando il livello di carica scende di almeno 1 % (la bici è di nuovo in uso) oppure non sale più per 30 minuti (caricabatterie terminato o staccato). Viene sempre riportato il **valore massimo**, non l'ultima misurazione: una batteria che raggiunge il 100 % e poi per autoscarica scivola al 99 % è stata caricata al 100 %. Le ricariche inferiori al 3 % non vengono nemmeno pubblicate, così la breve ricarica di passaggio in corridoio non sovrascrive quella vera della notte precedente.

Il sensore sopravvive a un riavvio di Home Assistant: l'ultima ricarica completata viene ripristinata. Una ricarica *in corso* al momento del riavvio non viene volutamente ricostruita. Funziona anche con eBike System 2, perché viene analizzato esclusivamente il segnale live.

#### Nel dashboard Energia

Inoltre nasce il sensore **`Total Charged Energy`**, un contatore in costante aumento su tutte le ricariche completate. Si può aggiungere in **Impostazioni → Dashboard → Energia → Dispositivi individuali**: da quel momento l'eBike compare con i propri costi accanto al consumo domestico.

> ⚠️ **Questa è l'energia che entra nella batteria, non quella prelevata dalla presa di corrente.** Viene calcolata dall'aumento del livello di carica e dalla capacità della batteria configurata. Un caricabatterie perde all'incirca dal 10 al 15 per cento, quindi la corrente effettivamente fatturata è superiore. Chi ha una presa smart con misurazione collegata al caricabatterie dovrebbe inserire **quella** nel dashboard Energia al posto di questo sensore, perché misura esattamente ciò che viene fatturato.

Il sensore `Wh Lifetime` già esistente, del resto, non è adatto a questo scopo, anche se Home Assistant lo propone: conta l'energia **erogata** dalla batteria, cioè la percorrenza, non la ricarica.

### Card pianificatore di percorsi (BRouter)

La card `bosch-ebike-routeplanner-card` pianifica percorsi in bici
direttamente nella dashboard — sulla base del router open source
[BRouter](https://brouter.de):

```yaml
type: custom:bosch-ebike-routeplanner-card
height: 480
```

- **Punti del percorso con un clic** sulla mappa (partenza, destinazione,
  punti intermedi a piacere; trascina un marker = sposta, cliccalo = elimina)
- **Profili:** Trekking, Bici da corsa, MTB, Più breve
- **POI lungo il percorso** (interruttore 📍): stazioni di ricarica, negozi
  di biciclette/officine, acqua potabile, bagni e **ristorazione** (ristoranti,
  caffè, birrerie all'aperto) — dati da OpenStreetMap/Overpass
- **Risultato:** distanza, salita/discesa, tempo di percorrenza, **consumo
  stimato** (il tuo consumo medio dalla stima dell'autonomia × distanza)
- **Controllo batteria:** indicatore a semaforo che mostra se il percorso è
  fattibile con il livello di batteria attuale (richiede il sensore live del
  livello batteria collegato) — come i sensori di autonomia, una **stima**,
  non una garanzia
- **Profilo altimetrico** come diagramma sotto la mappa
- **Esportazione GPX** del percorso pianificato (importabile in Garmin
  Connect, Komoot, l'app Flow e altri)
- **Salvare e caricare percorsi:** salva i percorsi pianificati con un nome
  a scelta (memorizzati in Home Assistant, disponibili su tutti i tuoi
  dispositivi), ricaricali dalla lista 📁, continua a modificarli o eliminali

Opzioni: `title`, `height`, `brouter_url` (istanza BRouter propria invece di
brouter.de), `entity` (sensore di autonomia), `soc_entity` (livello batteria
live).

> **Privacy:** Le coordinate dei punti del percorso vengono inviate al server
> BRouter configurato per il calcolo del percorso — di default il server
> pubblico `brouter.de`, finanziato da donazioni. Se preferisci evitarlo,
> esegui BRouter in autonomia (Docker) e inserisci l'URL in `brouter_url`.

### Heatmap card – tutti i tour su una sola mappa

Una seconda variante della card, `bosch-ebike-heatmap-card`, sovrappone tutti i tour di una selezione come linee semitrasparenti. Dropdown di filtro per periodo (30 giorni / 3 mesi / 12 mesi / tutti), account e bici. Sotto, una riga di stato con il numero di tour e di chilometri della selezione. Lo stile della mappa e l'aspetto del tracciato sono configurabili, di default un blu acceso che risalta bene sulle strade rosse/arancioni della mappa OSM.

```yaml
type: custom:bosch-ebike-heatmap-card
height: 600
map_style: topo        # osm (predefinito) / topo / sat
track_color: "#0050ff" # valore predefinito, qui solo a titolo di esempio
track_opacity: 0.5     # 0-1
track_weight: 3        # spessore della linea in px
```

Tutte e quattro le opzioni sono facoltative, senza indicazioni valgono i valori predefiniti sopra.

La prima visualizzazione può richiedere un po' di tempo – per ogni tour non ancora recuperato viene effettuata una chiamata API aggiuntiva (con limite di concorrenza). Le tracce vengono memorizzate in cache lato server in memoria; le chiamate successive sono immediate.

### Calendar card – heatmap in stile GitHub dei giorni di guida

La card `bosch-ebike-calendar-card` mostra una heatmap annuale nello stile della panoramica dei contributi di GitHub: 7 righe per i giorni della settimana, una colonna per ogni settimana di calendario, ogni cella colorata in base ai chilometri percorsi quel giorno. Al passaggio del mouse appare un tooltip con data, numero di tour e distanza. La riga delle statistiche sottostante mostra giorni attivi, tour e distanza totale nel periodo selezionato.

```yaml
type: custom:bosch-ebike-calendar-card
```

Dropdown di filtro in alto per periodo (12 mesi / 24 mesi / 5 anni / tutti), account e bici. Tramite YAML è possibile bloccare un filtro fisso su account o bici (stesse opzioni delle card map e heatmap):

```yaml
type: custom:bosch-ebike-calendar-card
title: L'anno in bici di Volker
account_id: 01HXYZ...
bike_id: bike-uuid-1
```

Fasce di colore per giorno: vuoto, 1-10 km, 10-25 km, 25-50 km, 50+ km. I colori provengono dalle variabili del tema HA: i temi chiari assomigliano a GitHub light, in modalità scura viene caricata automaticamente la palette scura adatta.

> **Progetti correlati:** Vuoi altre statistiche? [ebike-cards](https://github.com/JulianHock/ebike-cards) di [@JulianHock](https://github.com/JulianHock) completa queste card con statistiche delle uscite per settimana, mese o anno (anche tempo di guida e calorie), il confronto tra più bici, i trick per bici, l'ultima uscita, i record e un obiettivo annuale. Le card richiedono solo questa integrazione, si installano tramite Marketplace o HACS come repository personalizzato (categoria Dashboard) e per ora sono etichettate in tedesco. [Apri nel Marketplace o in HACS](https://my.home-assistant.io/redirect/hacs_repository/?owner=JulianHock&repository=ebike-cards&category=plugin)

### Mappa 3D – inseguimento chase-cam con slider temporale e posizione del sole

La card `bosch-ebike-3d-map-card` è una mappa parallela alla classica mappa 2D. Si avvia con un elenco degli ultimi tour. Cliccando su un tour si apre la vista di dettaglio 3D con MapLibre e i vector tile gratuiti di OpenFreeMap: la **telecamera segue la bici in prospettiva in terza persona** ("chase-cam"), il bearing ruota in base alla direzione di marcia, pitch e zoom sono configurabili. Muovendo lo slider la telecamera segue il movimento. L'illuminazione della mappa si adatta alla posizione del sole all'ora del tour.

```yaml
type: custom:bosch-ebike-3d-map-card
title: Tour in 3D
height: 540
default_pitch: 55      # inclinazione della chase-cam
chase_zoom: 17         # ca. 100 m di visuale in avanti
playback_speed: 60     # 60x il tempo reale (tour di 1 ora = 1 min di riproduzione)
```

**Cosa mostra la card:**

- Elenco dei tour (vista predefinita) con data, titolo, distanza e durata
- Chase-cam 3D dopo il clic su un tour, con estrusioni degli edifici da OpenStreetMap
- Polilinea della traccia su due livelli (glow + linea principale) per una buona leggibilità
- Marker di partenza e arrivo più un marker di posizione blu pulsante che rappresenta la bici
- Slider temporale con gli orari di inizio/fine del tour, scrubbabile; la telecamera segue in modo sincrono
- Pulsante play/pausa per la riproduzione accelerata (durata configurabile)
- Statistiche live alla posizione dello slider: distanza cumulativa, velocità, altitudine
- Chip di ora e sole nell'overlay che mostra l'ora corrente e la fase di luce diurna (notte, crepuscolo, ora dorata, luce diurna)
- **Ombre proiettate dagli edifici** sul terreno, calcolate dall'azimut e dall'altezza del sole all'ora dello slider. Le ombre vengono mostrate con la luce diurna, si allungano quando il sole è basso (limitate a 400 m) e scompaiono di notte. Aggiornamento automatico quando la telecamera si sposta su una nuova zona urbana o si muove lo slider.
- **Export video** a destra dello slider: il pulsante di registrazione avvia una riproduzione dall'inizio del tour e registra in parallelo il contenuto della mappa come video. Al termine del tour parte automaticamente il download del file (ca. 20-40 MB al minuto). Il formato è determinato dal browser: **MP4** nei Chrome moderni (≥ 126) e Safari (≥ 14.4), altrimenti **WebM**. Tutto avviene nel browser tramite `canvas.captureStream()` + `MediaRecorder`; il server HA non ha alcun ruolo.
- Il pulsante Indietro riporta all'elenco dei tour

**Opzioni di configurazione della card:**

| Opzione | Default | Descrizione |
|---|---|---|
| `title` | "Bosch eBike 3D-Touren" | Testo dell'intestazione |
| `height` | 540 | Altezza della card in pixel |
| `default_pitch` | 55 | Inclinazione della chase-cam (20-65°). 20 ≈ vista a volo d'uccello, 65 ≈ prima persona |
| `chase_zoom` | 17 | Zoom della chase-cam (14-19). Più alto = più vicino, 17 ≈ 100 m di visuale in avanti |
| `chase_lookahead` | 30 | Distanza di look-ahead in metri. Quanto il punto di mira della telecamera precede la bici. Più piccolo = bici più in alto nell'inquadratura. 0 = telecamera centrata direttamente sulla bici. |
| `smooth_window` | 15 | Finestra di smussamento del bearing. Più alto = telecamera più fluida, ma taglia di più le curve. 5 risulta tremolante, 40 molto pigro |
| `track_smooth_window` | 2 | Smussamento della posizione della traccia per il percorso della telecamera. 0 = disattivato (GPS grezzo, può tremolare), 2 = morbido (default), 5+ può tagliare visibilmente le curve. La linea della traccia visualizzata mostra comunque sempre il GPS grezzo |
| `playback_speed` | 60 | Moltiplicatore del tempo reale con il pulsante play. 60 = 60× più veloce della corsa reale; un tour di 1 ora viene riprodotto in 1 minuto, un tour di 30 minuti in 30 secondi |
| `animate_seconds` | — | Opzionale. Impone una durata di riproduzione fissa (ad es. sempre 25 s), sovrascrive `playback_speed` |
| `show_date` | 1 | Mostra il chip della data nell'overlay (0 = off) |
| `show_time` | 1 | Mostra il chip dell'ora nell'overlay (0 = off) |
| `show_sun` | 1 | Mostra il chip della posizione del sole nell'overlay (0 = off) |
| `show_speed` | 1 | Mostra la velocità nella barra delle statistiche in basso (0 = off) |
| `show_distance` | 1 | Mostra la distanza cumulativa nella barra delle statistiche (0 = off) |
| `show_elevation` | 1 | Mostra l'altitudine (0 = off) |
| `stats_as_chips` | 0 | 1 = distanza, velocità e altitudine come chip overlay in alto a sinistra invece che in basso nella barra delle statistiche. 0 = classica riga delle statistiche nella barra dei controlli (default) |
| `account_id` | (vuoto) | Fissa la card su un account, come nella mappa 2D |
| `bike_id` | (vuoto) | Fissa la card su una bici |

Nota: gli elementi overlay nascosti mancano automaticamente anche nel video scaricato, poiché la registrazione cattura semplicemente il contenuto della mappa visualizzato.

**Dipendenze e note:**

- MapLibre GL viene caricato da unpkg.com alla prima apertura (ca. 800 KB gzip, poi in cache)
- OpenFreeMap fornisce i vector tile senza API key e senza registrazione
- La mappa viene caricata solo quando l'utente la apre effettivamente. Le card esistenti (Map, Heatmap, Calendar, Dashboard) non sono interessate.
- Il rendering 3D è fluido su desktop e sui dispositivi mobili moderni. Con tracce molto lunghe (> 10.000 punti) può scattare sui dispositivi più vecchi.
- La copertura degli edifici OSM è fitta nelle città, più rada in campagna. I tour attraverso aree urbane ne beneficiano maggiormente.
- **Le ombre del terreno** (montagne, colline) sono volutamente escluse. Richiederebbero una sorgente di tile DEM (Maptiler con API key, AWS Open Data SRTM o dati altimetrici self-hosted) più un ray-casting dedicato nello shader. In caso di interesse, potranno essere aggiunte in una versione futura.

### Dashboard card – foto della bici, dati live e controllo della ricarica

La card `bosch-ebike-dashboard-card` è pensata come vista combinata per il dashboard del soggiorno: in alto una foto personalizzata della bici, sotto i valori live dalla bridge ESPHome e, opzionalmente, gli elementi di controllo per una presa smart a cui è collegato il caricabatterie. Tutti i campi sono opzionali – ciò che non è configurato viene nascosto in modo pulito dalla card, invece di mostrare una riga vuota.

```yaml
type: custom:bosch-ebike-dashboard-card
title: Performance CX
bike_image: /local/ebike-cx.jpg
odometer_entity: sensor.ebike_odometer_live
battery_entity: sensor.ebike_battery_soc_live
charging_entity: binary_sensor.ebike_charger_connected
last_tour_distance_entity: sensor.bosch_ebike_last_activity_distance
charge_power_entity: sensor.ebike_smart_plug_power
range_entity: sensor.cx_estimated_range_current
charge_switch_entity: switch.ebike_smart_plug
target_soc_entity: input_number.ebike_target_soc
```

**Cosa mostra la card:**

- **Foto della bici** con upload integrato nell'editor della card (scegli l'immagine, la card scrive il percorso da sola). In alternativa, in modo classico tramite `/config/www/` e riferimento `/local/file.jpg`. Segnaposto con icona di bicicletta finché non è impostato nulla.
- **Riquadro del chilometraggio** e, opzionalmente, **distanza dell'ultimo tour**, **potenza di ricarica in watt**
- **Autonomia residua stimata** come riquadro (`≈ 62 km`) — automatica non appena esiste il sensore "Autonomia stimata (attuale)", oppure esplicitamente tramite `range_entity`. Come i sensori, è una **stima**.
- **Status pill** per lo stato di ricarica e la percentuale della batteria
- **Slider del SoC target**, che imposta il valore di un `input_number`
- **Pulsanti Start e Stop** con conferma a doppio clic per lo Stop (protezione dagli errori)
- **Barra della batteria** in basso, che passa all'arancione sotto il 35 % e al rosso sotto il 15 %
- **Lista di manutenzione** con un numero illimitato di voci liberamente definibili (oliare la catena, tagliando, controllare i freni, …) – selezionabili nell'editor tra 11 suggerimenti o come testo libero. Per ogni voce un trigger tramite intervallo in km o in giorni. Compaiono automaticamente nel dashboard non appena scadono entro i prossimi **500 km** o **30 giorni** – le voci scadute in rosso, quelle in scadenza imminente in giallo, ordinate per urgenza. Con un pulsante verde con segno di spunta per riga puoi contrassegnare direttamente una voce come "completata". **Salvataggio in Home Assistant** (`/config/.storage/`, separato per bici) invece che nella cache del browser: le voci sopravvivono al cambio di browser, sono sincronizzate su tutti i dispositivi e possono essere gestite anche dalle automazioni tramite i servizi HA `bosch_ebike.add_maintenance`, `bosch_ebike.update_maintenance`, `bosch_ebike.complete_maintenance` e `bosch_ebike.remove_maintenance`. Nell'editor della card scegli la bici da un dropdown; le manutenzioni associate compaiono direttamente sotto e vengono salvate live nel backend.
- **Confronto di CO₂ e costi di carburante** con l'auto: due riquadri "Totale" e "Ultimo tour" con i kg di CO₂ e gli € risparmiati. Nell'editor scegli il veicolo di confronto tra 7 preset realistici (utilitaria/berlina media/SUV, ciascuno a benzina o diesel, più auto elettrica con energia verde); opzionalmente puoi sovrascrivere il prezzo del carburante/dell'energia per litro/kWh.

**Requisiti per la piena funzionalità:**

- Una **bridge ESPHome Bosch eBike** in funzione per livello della batteria, chilometraggio e rilevamento della ricarica
- Una **presa smart** (Shelly, Tasmota, Fritz!DECT, ecc.) che compare in HA come `switch.*` e opzionalmente come sensore di potenza `sensor.*_power`, se vuoi usare Start/Stop e vedere la potenza di ricarica
- Un `input_number.*` con intervallo 0-100, se vuoi usare lo slider del SoC target

**Lo stop automatico al SoC target** non è volutamente implementato nella card stessa, ma come automazione HA, in modo che tu possa configurare liberamente tolleranze, condizioni orarie o logiche per più dispositivi. Esempio di automazione:

```yaml
alias: eBike stop automatico al SoC target
trigger:
  - platform: numeric_state
    entity_id: sensor.ebike_battery_soc_live
    above: input_number.ebike_target_soc
action:
  - service: switch.turn_off
    target:
      entity_id: switch.ebike_smart_plug
mode: single
```

### Articoli Wikipedia lungo il percorso

Sulla card Lovelace c'è un toggle 📚 nei controlli della mappa. Se attivato, la card cerca ogni 2 km lungo il percorso effettuato articoli Wikipedia nelle vicinanze e li mostra come marker (i). Un clic apre un piccolo popup con titolo, immagine di anteprima, breve descrizione e un link all'articolo completo.

- **La lingua** segue l'impostazione della lingua di HA; in caso di risultato vuoto si ricade sull'inglese
- **Massimo 30 marker** per tour; le zone dense vengono raggruppate
- **Stato del toggle e risultati** vengono memorizzati nella cache del browser (`localStorage`); al cambio di tour vengono recuperati dati freschi
- **Nota sulla privacy**: attivando il layer, le coordinate dei punti di appoggio del percorso vengono inviate all'API di Wikipedia; il layer è disattivato di default

### Risoluzione dei problemi

| Problema | Soluzione |
|----------|-----------|
| Nessuna entità dopo la configurazione | Attivare l'interruttore di condivisione dati nell'eBike Manager (passo 5) |
| BES2: successo segnalato, ma 0 bici | Attivare la condivisione dati tramite il link eBike Connect indicato sopra |
| "Client non trovato" al login | Usare "Service aktivieren" nell'eBike Manager (passo 4) e controllare errori di battitura/spazi nella Client-ID |
| "Configurazione non riuscita, riproverà" dopo un riavvio, oppure la Client-ID non esiste più presso Bosch | Da v1.19.64 Home Assistant chiede di accedere di nuovo (Impostazioni → Dispositivi e servizi → Bosch eBike). Lì si può modificare la Client-ID: se l'app non esiste più nel portale, registra prima una nuova app (passo 1) e inserisci la sua Client-ID. Entità e impostazioni vengono mantenute |
| "Invalid state" / il ritorno fallisce | "My Home Assistant" è attivato in HA? La Redirect URI nel portale deve essere `https://my.home-assistant.io/redirect/oauth` |
| "Invalid parameters are given" cliccando su "Service aktivieren", oppure "Invalid parameter: redirect_uri" da Bosch durante l'autorizzazione | Hai scambiato Redirect URI e Login URL nel portale Bosch? Controlla il passo 1 - sono entrambi indirizzi `my.home-assistant.io` e si somigliano; ogni valore deve stare nel campo con il nome corrispondente |
| Chilometraggio irrealisticamente alto | L'odometro viene fornito in metri e convertito automaticamente in km |
| Mancano i dati delle attività | Verifica che la condivisione delle attività sia attiva nel portale Flow |
| Token non accettato | Verifica che la Client-ID sia stata inserita correttamente |

---

### Sensori disponibili

#### Sensori della bici
| Sensore | Unità | Descrizione |
|---------|-------|-------------|
| Odometer | km | Chilometraggio totale |
| Motor Total Hours | h | Tempo di funzionamento totale del motore |
| Motor Assist Hours | h | Tempo di funzionamento del motore con assistenza |
| Max Assist Speed | km/h | Velocità massima di assistenza |
| Active Assist Modes | - | Elenco delle modalità di assistenza attive |
| Walk Assist Speed | km/h | Velocità dell'assistenza alla spinta |
| Next Service Odometer | km | Chilometraggio del prossimo tagliando |
| Estimated Range (Full Battery) | km | Autonomia stimata con batteria piena (dal consumo medio, stima!) |
| Estimated Range (Current) | km | Autonomia residua stimata (SoC live necessario, stima!) |
| Last Charge Energy | Wh | Energia dell'ultima sessione di ricarica (SoC live necessario) |
| Total Charged Energy | Wh | Somma di tutte le ricariche, per il dashboard Energia (SoC live necessario) |

#### Sensori della batteria (per batteria)
| Sensore | Unità | Descrizione |
|---------|-------|-------------|
| Wh Lifetime | Wh | Wattora erogati nell'intera vita utile |
| Charge Cycles | - | Cicli di ricarica totali |
| Cycles On Bike | - | Cicli di ricarica sulla bici |
| Cycles Off Bike | - | Cicli di ricarica esterni |

#### Sensori delle attività (ultimo giro)
| Sensore | Unità | Descrizione |
|---------|-------|-------------|
| Last Ride Title | - | Nome del giro |
| Last Ride Date | - | Data/ora |
| Last Ride Distance | km | Distanza |
| Last Ride Duration | min | Durata del giro (senza soste) |
| Last Ride Avg/Max Speed | km/h | Velocità media/massima |
| Last Ride Avg/Max Cadence | rpm | Cadenza |
| Last Ride Avg/Max Rider Power | W | Potenza del ciclista |
| Last Ride Calories | kcal | Calorie consumate |
| Last Ride Elevation Gain/Loss | m | Dislivello (salita/discesa) |

#### Statistiche complessive (su tutti i giri)
| Sensore | Unità | Descrizione |
|---------|-------|-------------|
| Total Rides | - | Numero totale di giri |
| Total Distance (Activities) | km | Distanza totale di tutti i giri |
| Total Ride Duration | h | Tempo di guida totale |
| Total Calories | kcal | Calorie totali consumate |
| Total Elevation Gain | m | Dislivello totale |
| Avg Speed (All Rides) | km/h | Velocità media su tutti i giri |
| Avg Rider Power (All Rides) | W | Potenza media del ciclista |
| Avg Cadence (All Rides) | rpm | Cadenza media |

#### Pulsanti
| Pulsante | Descrizione |
|----------|-------------|
| Import All GPS Data | Esporta le tracce GPS di tutti i giri come file GPX |
| Import Latest GPS Data | Esporta la traccia GPS dell'ultimo giro come GPX |

> **Posizione di salvataggio:** I file GPX esportati vengono salvati localmente nella directory di configurazione di Home Assistant in:
> ```
> /config/bosch_ebike_gps/
> ```

#### 🆕 Entità Data Act estese (da v1.18.0)

Queste entità compaiono **automaticamente** con la normale configurazione. **Non è necessaria alcuna condivisione dei dati Bosch aggiuntiva o separata** – sono coperte dalla normale autorizzazione. Molte mostrano comunque "sconosciuto" a seconda della bici, perché i dati sottostanti non esistono (vedi la nota sotto).

| Entità | Tipo/unità | Descrizione |
|--------|------------|-------------|
| Reachable Range {Eco/Tour/eMTB/Turbo} | sensor / km | Stima ufficiale Bosch dell'autonomia per modalità di assistenza (un sensore per modalità attiva) |
| Range Band | sensor / testo | Gli stessi valori Bosch come unico valore, dalla modalità di assistenza più bassa alla più alta (ad esempio «37–80 km»), come nell'app Flow |
| Next Service Date | sensor / data | Prossimo tagliando come data (integra il Next Service Odometer in km) |
| State of Health | sensor / % | Stato di salute della batteria per ogni batteria, dal libretto di servizio digitale |
| Measured Capacity | sensor / Wh | Capacità della batteria misurata dal rivenditore, per ogni batteria |
| Theft Reported | binary_sensor | Se per la bici è stato segnalato un furto (dal Bike Pass) |
| Last Known Location | device_tracker | Ultima posizione nota in caso di furto segnalato (dal Bike Pass) |
| Software Update Available | binary_sensor | Se è disponibile un aggiornamento software per la bici |
| Lifetime Distance {modalità} | sensor / km | Distanza nell'arco di vita per modalità di assistenza (dal libretto di servizio) |
| Lifetime Energy {modalità} | sensor / Wh | Energia nell'arco di vita per modalità di assistenza (dal libretto di servizio) |
| Last Service Date | sensor / data | Data dell'ultimo tagliando |
| Last Service Dealer | sensor | Rivenditore dell'ultimo tagliando |
| Last Service Odometer | sensor / km | Chilometraggio all'ultimo tagliando |
| Components | sensor (diagnostica) | Componenti installati secondo la diagnostica |
| Last Ride Start Odometer | sensor / km | Chilometraggio di partenza dell'ultimo giro |
| Last Ride Max Altitude | sensor / m | Altitudine massima dell'ultimo giro |

> **⚠️ Nota importante su queste entità:** **Non è necessaria alcuna condivisione dei dati Bosch aggiuntiva** – sono coperte dalla normale autorizzazione. Tuttavia mostrano spesso "sconosciuto", perché i dati sottostanti esistono solo in certi casi:
> - La **posizione in caso di furto** (`Last Known Location`) viene **popolata solo quando è stato segnalato un furto** – non c'è **alcun tracciamento continuo della posizione**.
> - Lo **stato di salute della batteria (State of Health)** e la capacità misurata sono **disponibili solo dopo una misurazione della capacità presso il rivenditore**.
> - I dati del **libretto di servizio e dei report cliente** (Last Service, valori sull'arco di vita) compaiono solo se esistono tali record.
>
> Altrimenti queste entità mostrano "sconosciuto" – è **voluto** (by design).

---

### Licenza

Licenza MIT – vedi [LICENSE](LICENSE) per i dettagli.

### Crediti

Creato da [Volker Hauffe](https://github.com/Xunil99).

**Julian ([@JulianHock](https://github.com/JulianHock)) ha creato le card complementari [ebike-cards](https://github.com/JulianHock/ebike-cards) e corretto le durate del Trick Check ([PR #93](https://github.com/Xunil99/ha-bosch-ebike/pull/93)).** Grazie!

Questa integrazione utilizza l'API ufficiale [Bosch eBike Data Act](https://portal.bosch-ebike.com/data-act).
