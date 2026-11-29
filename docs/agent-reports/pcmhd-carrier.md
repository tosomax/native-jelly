# PCM carrier DTS-HD/X su webOS 25 — prototipo diagnostico fail-closed

Data: 28/11/2026. Branch `dts-pcm-carrier-spike`, base `55d15b6b`.
Nessuna TV usata, nessun push, nessuna build nella revisione correttiva. Il codice resta un
**esperimento dev**, non un default di produzione e non una capacità dichiarata verificata.

Documento di riferimento per l'analisi statica: `docs/agent-reports/es-carrier-webos25.md`.
Correzioni della review indipendente: `docs/agent-reports/pcmhd-carrier-review-fixes.md`.

---

## 1. Contratto attuale

Trigger: `<runtime>/nativejelly-pcmhd` (solo build `devtriggers`; debug app:
`/tmp/com.sostk.nativejelly.debug/nativejelly-pcmhd`). Il carrier può armarsi solo se:

1. firmware webOS 25;
2. traccia DTS e uscita audio su receiver;
3. il route porta un sample rate **noto e pari a 48000 Hz**;
4. il payload PCM 192 kHz/8ch viene trasformato esattamente;
5. il demuxer legge dal core DTS normalizzato **16 blocchi × 32 campioni = 512 campioni**;
6. la probe C accetta le caps carrier prima del primo chunk audio.

Ogni condizione mancante rifiuta il percorso. In particolare, un sample rate sconosciuto non viene
assunto, un header non 48k/512 non viene ritemporizzato, e un hook mai intercettato non può far
passare rumore PCM.

### Trigger diagnostico `pcmhd-force` (build app-scoped per webOS 10)

Il test TV DTS-X di `9607c2e3` (28/11/2026, evidenza conservata nel workspace principale) è fallito **prima dell'arming**:
la app legge `release=10.3.1 major=10`, mentre il gate firmware richiedeva `major == 25`. Per
poter diagnosticare i gate successivi su quella TV, questa revisione aggiunge un secondo trigger
**, solo nelle build con `devtriggers`**:

- file `<runtime>/nativejelly-pcmhd-force` (debug app:
  `/tmp/com.sostk.nativejelly.debug/nativejelly-pcmhd-force`), letto con
  `nj_base::devtrig::flag("pcmhd-force")`;
- funzione pura `pcmhd_firmware_allowed(major, forced) = pcmhd_measured(major) || forced`: il
  valore misurato `25` resta il gate normale, `forced` aggira **solo** il gate del major;
- `engine.rs` legge il major reale e il force una sola volta e chiama
  `pcmhd_firmware_allowed(major, force)`, così decisione e log non possono divergere.

Il force **non abilita da sé alcun feed**: per armare servono ancora il trigger `pcmhd`, un
receiver DTS (`dts_iec`), i caps `dts_passthrough`, un sample rate noto pari a 48000 Hz e — soprattutto
— l'handshake CAPS accettato dalla probe C prima del primo chunk. Nessuna patch di sistema, nessuna
modifica alle impostazioni audio della TV, nessun behavior change senza i trigger: in assenza di
`pcmhd` e `pcmhd-force` il percorso è esattamente quello di prima. Il trigger resta un esperimento
dev, non un default di produzione; il fatto che il sink accetti le caps carrier resta da provare.

Il gate finale in `engine.rs` è calcolato una sola volta per start:

```
pcmhd = dts_iec && pcmhd_firmware_ok && pcmhd_requested && sample_rate == 48_000
```

Un terzo trigger dev, `<runtime>/nativejelly-pcmhd-timeout`, contiene i secondi di attesa
dell'handshake CAPS (default 10, clamp 1..60). Non abilita nulla e non rimuove il rifiuto: cambia
solo quanto a lungo il demuxer attende prima di dichiarare il fallimento.

### Load

`audio: "PCM"`, `pcmInfo` S16LE / `8-channel` / interleaved / 192 kHz / 16 bit.
`with_pcmhd_info()` ora restituisce `Result`: richiede esattamente un nodo stereo, nessun nodo già
wide, JSON valido e il nodo finale esatto. Un fallimento interrompe lo start.

### Feed

Il demuxer impacchetta ogni frame DTS-HD in un burst IEC 61937 type IV da 32768 B (subtype 4,
big-endian) e consegna tre burst per AU = 98304 B, PTS contigui ogni 32 ms. La durata è derivata dal
core DTS, non dal nome codec. Se `AVPacket.duration` è presente, deve anch'esso corrispondere a
512 campioni a 48 kHz (tolleranza di rounding 1 ms).

A EOF naturale, `Pcmhd::finish()` emette anche l'ultimo gruppo parziale da uno o due frame. L'AU
resta un chunk PCM fisso da 32 ms; gli slot burst inutilizzati sono zeri. Su seek il packer viene
resettato; su errore di trasporto o teardown non viene fatto il flush.

### Caps C

`src/pcmhd_sink.c` esporta `gst_element_factory_make` solo nelle build `devtriggers`. Quando libpf
crea `audiosink` con il modo armato:

1. ottiene il pad `sink` con `gst_element_get_static_pad` (una reference transfer-full);
2. installa una probe `EVENT_DOWNSTREAM|EVENT_FLUSH` — **senza toccare `pcm-multi-ch`**;
3. quando arriva un evento CAPS, risale al sink con `gst_pad_get_parent`/`gst_object_get_parent`,
   imposta e verifica `pcm-multi-ch=true`, rilascia il parent e solo poi prosegue;
4. valida le caps in ingresso campo per campo;
5. sostituisce solo `audio/x-raw S16LE 192000 8ch` con:

```
audio/x-raw, format=(string)S16LE, layout=(string)interleaved, rate=(int)192000,
channels=(int)8, channel-mask=(bitmask)0xc3f, acmod=(uint)0, es=(boolean)true,
codec-str=(string)mat, clock-x4=(boolean)true, data-rate=(int)192000,
data-channels=(int)8, data-bps=(int)16
```

`es` assente, `es=false`, `es` non booleano oppure `es=true` con campi carrier incompleti/sbagliati
richiedono tutti la riscrittura. Solo `es=true` con **tutti** i valori attesi bypassa la riscrittura.

Il timing della proprietà è cambiato dopo l'ispezione read-only del sink 33.31.68
(`docs/agent-reports/lg-sink-33.31.68-inspection.md`) e l'esito diagnostico
(`docs/evidence/pcmhd-sink-diag-dts-dtshd-result.md`): il setter LG fallisce finché l'handle del
renderer non è aperto, quindi il round trip alla creazione non può funzionare. Il donor
`dts_restore_plus` imposta il flag quando le CAPS raggiungono il sink. Se il valore letto su CAPS non
è `1`, la probe preserva l'evento originale, disarma e non alimenta carrier: il fail-closed resta
identico. Nessun `STREAM_START` è stato aggiunto in questa patch (CAPS-only).

Se `gst_pad_send_event()` rifiuta la caps sostitutiva, la probe restituisce `GST_PAD_PROBE_OK`:
l'evento originale non viene droppato. Rust viene disarmato e il demuxer non alimenta altro carrier.
Se l'invio riesce, la probe droppa l'originale e segnala a Rust che il downstream ha accettato le
caps carrier.

### Handshake e rollback

- `PcmhdStartGuard` azzera lo stato all'ingresso di ogni start nativo e lo disarm a su ogni uscita
  d'errore; il commit avviene solo dopo l'installazione dell'Engine.
- Il demuxer attende fino a 10 s il conferma `PCMHD_SINK_READY`. Mancata interposizione, caps mai
  negoziate, proprietà mancante o rifiuto producono un errore prima del primo chunk.
- Le callback C portano una generazione: una callback vecchia non può armare/disarmare una nuova
  sessione.
- `nj_pcmhd_disarm()` rimuove la probe e rilascia il reference del pad a ogni stop/start.

---

## 2. ABI e API pubbliche

La revisione non legge più `GstPadProbeInfo.data` o `GstEvent.type` a offset hard-coded. Usa:

- `gst_pad_probe_info_get_event()`;
- `gst_event_has_name()` (simbolo **obbligatorio**): confronta il **nome della struttura**
  dell'evento. Su GStreamer 1.28.9 quel nome è in stile classe (`GstEventCaps`,
  `GstEventStreamStart`, ..., con `GstEventQOS` in maiuscolo), non il nome minuscolo del tipo.
  Ogni tipo noto prova prima il nome stile classe e poi, per compatibilità, quello minuscolo.
  `flush-start` ed `eos` non hanno struttura e restano quindi `other` — documentato, non aggirato.
  `gst_event_get_type()` in GStreamer 1.x è la funzione GType della classe, non l'accessor del tipo
  evento — passarla a `gst_event_type_get_name()` produceva `unknown` anche per un CAPS reale.
  Nessun GType letto dall'oggetto (`g_type_name(*(GType *)event)` restituisce sempre `GstEvent`),
  nessun enum numerico, nessun offset di `GstEvent`, `GstPadProbeInfo` o `GTypeInstance`, e nessun
  accessore del tipo della probe: `gst_pad_probe_info_type` non esiste e
  `gst_pad_probe_info_get_type` esiste solo da GStreamer 1.28. La maschera `0x140` garantisce che la
  callback riceva solo eventi downstream/flush (nessun warning `GST_IS_EVENT` nel run TV);
- `gst_event_get_structure()` (simbolo **obbligatorio**) + `gst_structure_get_name()` per il campo
  `st=` della riga `EVENT`: il nome grezzo della struttura è visibile anche per eventi proprietari
  LG non mappati, oppure `?` se la struttura manca;
- `gst_object_get_name()` anche per il nome del pad nelle righe `EVENT`: la copia restituita viene
  liberata con `g_free` di libglib, risolto come simbolo **opzionale**; se manca, il nome resta
  vivo per la durata del log (al massimo 64 righe per sessione) invece di usare un allocator ipotetico;
- `g_object_set()` + `g_object_get()` per impostare e verificare `pcm-multi-ch` **sull'evento CAPS**;
  le macro `G_OBJECT_GET_CLASS`/`G_TYPE_INSTANCE_GET_CLASS` non sono simboli esportati e non vengono
  risolte;
- `gst_pad_get_parent()` per risalire al sink dal pad nella callback: è API pubblica ma in
  GStreamer 1.x è una macro (`gst_object_get_parent(GST_OBJECT_CAST(pad))`), quindi il codice prova
  il nome richiesto e ripiega sul simbolo esportato `gst_object_get_parent`. Il riferimento pieno
  viene rilasciato con `gst_object_unref`;
- `gst_structure_get_boolean/int/uint/uint64/string()` per validare i campi;
- `gst_pad_remove_probe()` con il prototipo pubblico `void`.
- `gst_object_get_name()` per il nome del factory nel wrapper `create`: è un simbolo esportato da
  `libgstreamer-1.0.so.0` (verificato con `readelf --dyn-syms` sulla libgstreamer dell'host), mentre
  `GST_PLUGIN_FEATURE_NAME`/`GST_OBJECT_NAME` sono macro e `gst_plugin_feature_get_name` non esiste
  come simbolo. La copia restituita viene liberata con `g_free` di libglib.

Restano numeriche solo le costanti pubbliche `GstPadProbeType` e `GstPadProbeReturn` usate dalla
probe (0x140, OK=0, DROP=1). La semantica del sink LG e il suo parsing delle caps restano non
provati sul firmware 33.31.68; l'API pubblica elimina il rischio di leggere strutture con il layout
donor, non dimostra il comportamento del renderer.

---

## 3. Interposizione e artefatto

- `Makefile` compila `src/pcmhd_sink.c` ed esporta `gst_element_factory_make` e
  `gst_element_factory_create` solo se `devtriggers` è nel set di feature effettivo.
- `ci/check-elf.sh` riceve `PCMHD_HOOK=1` per il job dev e richiede che **entrambi** gli export
  siano presenti esattamente una volta; con `PCMHD_HOOK=0` richiede che siano assenti.
- Il gate ELF prova gli export, **non** il callsite di libpf: per questo la build diagnostica
  intercetta entrambi i factory e registra ogni ingresso. Se libpf usasse una risoluzione non
  interponibile, l'handshake non diventerebbe pronto e il carrier non verrebbe alimentato.
- Entrambi i wrapper fanno forwarding incondizionato alla funzione reale risolta con
  `dlsym(RTLD_NEXT, …)`; solo con modo armato, sessione corrente e factory `audiosink` (verificato
  con il pubblico `gst_object_get_name`, esportato da libgstreamer — a differenza della macro
  `GST_PLUGIN_FEATURE_NAME`) installano la **stessa** `install_locked()`. La copia restituita da
  `gst_object_get_name` è tenuta in cache per factory e liberata con `g_free` a cambio sessione o
  disarmo. Non c'è logica caps o feed duplicata nel percorso `create`.
- Un guard thread-local copre **solo il forwarding** della `make` reale: se la `make` reale chiama
  internamente `gst_element_factory_create`, quella `create` annidata viene solo risolta e
  forwardata — nessun contatore, nessuna riga `HOOK create`, nessuna installazione. Una `create`
  diretta di libpf resta invece pienamente tracciata. Senza questo guard, una sola `make` di libpf
  sembrerebbe anche una `create` e la probe verrebbe installata due volte.
- `ci/pcmhd-sink-test.c` è un harness host con `dlopen/dlsym` link-wrapped: prova il forwarding
  disarmato di entrambi i factory, la separazione dei simboli, le righe `HOOK make`/`HOOK create`,
  caps `es` false/incomplete, rifiuto CAPS, refcount del pad e disarmo. `ci/test-pcmhd-sink.sh`
  contiene il comando di build/run; **non è stato eseguito** in questa lane (host senza `cc`).

---

## 4. Log attesi

`/tmp/nativejelly-events.log`:

- `load: ... a="PCM" ...`;
- `start_bufferfeed: PCM carrier armed ... waiting for accepted sink CAPS`;
- `ff: PCM carrier ...`;
- `waiting for sink CAPS timeout=Ns` all'ingresso dell'attesa, ed eventualmente
  `sink CAPS wait timed out after Ns` allo scadere;
- in caso di rifiuto: `PCM carrier refused — sink did not accept carrier CAPS;
  hook_calls=N create_calls=M; events=N caps=N start=N flush=N; no carrier bytes fed` e nessun feed
  carrier;
- dalla build diagnostica: righe `pcmhd-sink: HOOK make factory=… armed=… session=…` e
  `pcmhd-sink: HOOK create factory=… armed=… session=…`, una per factory/sessione.

Con `pcmhd` o `pcmhd-force` armati, ogni start registra una riga
`start_bufferfeed: PCM carrier gates:` con: major webOS reale, major richiesto (25), force
attivo, trigger `pcmhd` attivo, `caps.dts_passthrough`, `receiver_ready`, `dts_iec` e sample rate.
Lo stesso insieme di valori essenziali è ripetuto su `PCM carrier NOT armed — ...`, che ora viene scritta
anche quando il carrier non si arma prima del receiver: è questa la riga che mancava nel test di
`9607c2e3` e che distingue un gate firmware falso da un caps/receiver falsi. Nessuna riga aggiuntiva
viene scritta per uno start ordinario senza trigger.

Ogni riga di `sink_log()` viene scritta **prima** nel log eventi tramite l'export Rust
`nj_pcmhd_hooks_log()` (che usa `nj_base::eventlog::log`) e solo dopo, come copia secondaria, nel
vecchio `/tmp/nativejelly-pcmhd-sink.log`. Un `fopen()` fallito non può più cancellare la diagnosi.
Il prefisso `pcmhd-sink:` distingue queste righe dal resto del log eventi.

`/tmp/nativejelly-pcmhd-sink.log` (copia secondaria):

- `symbols resolved through public GStreamer/GObject APIs`;
- `audiosink found: probe ...` (solo probe; nessuna verifica della proprietà a questo punto) e
  `probe installed at <ms>`;
- `EVENT session=N pad=<nome-pad> type=<etichetta> st=<nome-struttura> t=<ms>` per ogni evento che
  raggiunge la probe, fino a 64 righe per sessione, poi una sola riga
  `EVENT session=N suppressed after 64 events`. `<etichetta>` è stabile (`caps`, `stream-start`,
  `segment`, `eos`, `flush-start`, `flush-stop`, `tag`, `latency`, `gap`, `qos`, `seek`, `step`,
  `protection`, `stream-collection`, `buffersize`, `segment-done`, `select-streams`,
  `stream-group-done`, `toc`, `instant-rate-change`, `instant-rate-sync-time`) oppure `other`.
  `<nome-struttura>` è il nome grezzo della struttura dell'evento via `gst_event_get_structure()` +
  `gst_structure_get_name()` (es. `GstEventCaps`, `GstEventQOS`), oppure `?` se non c'è struttura:
  è così che si leggono gli eventi proprietari LG. `<nome-pad>` viene dal pubblico
  `gst_object_get_name()`. La classificazione interrogava `gst_event_has_name()` con i nomi stile
  classe: non usa GType, enum numerici o offset di struct; `eos` e `flush-start` restano `other`;
- `probe removed after X ms` al disarmo, solo se una probe era installata;
- `pcm-multi-ch before=0|1|-1` (lettura PRIMA del setter, per distinguere "già true" da "set riuscito"),
  `caps parent=<nome>` una sola volta per installazione (conferma che il pad `sink` appartiene al
  renderer), poi `pcm-multi-ch on CAPS = 0|1` e `pcm-multi-ch verified on CAPS` quando la proprietà
  è pronta;
- una riga `sink CAPS ...` con nome, format, layout, rate, channels, `es`, `clock-x4`, codec e
  campi data;
- `replacement carrier CAPS accepted downstream (send_event=1); original dropped`;
- oppure `REFUSED ... pcm-multi-ch not true on CAPS` (con evento originale preservato).

La riga di accettazione dimostra il ritorno del downstream, non che il parser LG abbia decodificato
correttamente. La conferma finale resta AVR + log device.

### Diagnostica del callsite (revisione `dts-pcm-sink-diag`)

La build aggiunge l'interpositore `gst_element_factory_create`, contatori atomici di ingresso
(`hook_calls` = `make`, `create_calls` = `create`) letti da Rust tramite
`pcmhd_factory_call_counts()`, e una riga `HOOK …` per ogni factory intercettato anche quando il
modo è disarmato. Fail-closed, `PCMHD_CAPS`, validazione 192 kHz/8ch e divieto di feed prima
dell'handshake restano invariati; il timeout resta 10 s di default (vedi trigger sotto).

Come leggere il run successivo (ipotesi H1–H4 di
`docs/agent-reports/pcmhd-sink-callsite-analysis-2026-11-28.md`):

| Evidenza nel log eventi | Interpretazione |
|---|---|
| nessuna riga `HOOK`, `hook_calls=0 create_calls=0` | H1: libpf non raggiunge nessuno dei due wrapper (callsite diverso o risoluzione non interponibile). |
| `HOOK … factory=audiosink armed=0` | H2: il factory è stato chiamato prima dell'arming; la generazione riportata dice quale sessione. |
| righe `pcmhd-sink:` presenti ma file `/tmp/nativejelly-pcmhd-sink.log` assente | H3: il vecchio percorso hardcoded non era scrivibile; la diagnosi ora passa dal log eventi. |
| `HOOK … armed=1`, `sink CAPS … rate=44100 …` oppure `REFUSED … something other than PCM S16LE 192 kHz 8 ch` | H4: il sink negozia una forma diversa da 192 kHz/8ch; **non** rilassare il controllo. |
| `HOOK create factory=audiosink armed=1` seguito da `audiosink found` | libpf usa `factory_create`: il nuovo interpositore ha installato la stessa probe di `make`. |
| `HOOK make` senza `HOOK create`, `create_calls=0` | la `create` interna alla `make` reale è stata soppressa dal guard: non è un callsite di libpf e non va contata come tale. |

I contatori sono process-lifetime e non vengono azzerati dal disarmo: sono l'ultima prova che resta
anche se tutti i file di log mancassero. Una riga `HOOK` per factory name e sessione evita lo spam
senza nascondere una chiamata `audiosink` successiva a una chiamata `identity`.

### Diagnostica eventi/timeout (revisione `dts-pcm-events-diag`)

Il run `7515f47f` (`docs/evidence/pcmhd-caps-diag-tv-result.md`) ha mostrato la probe installata
(`session=2 audiosink found`), ma nessun evento CAPS entro 10 s. Per distinguere le ipotesi:

- ogni evento che raggiunge la probe viene loggato come
  `pcmhd-sink: EVENT session=N type=<nome> t=<ms>`; il nome è scelto con `gst_event_has_name()`
  (`caps`, `stream-start`, `flush-start`, `flush-stop`, `segment`, `eos`, altrimenti `other`). La
  sequenza è completa fino a 64 righe per sessione, poi una sola riga di soppressione: non si perde
  il fatto che un evento sia arrivato dopo il cap, perché i contatori continuano. Formato e
  classificazione di questa revisione sono storici: vedere le due revisioni diagnostiche successive
  in fondo al documento;
- contatori atomici process-lifetime (`events`, `caps`, `start`, `flush`) sono letti da Rust con
  `pcmhd_event_counts()` e aggiunti al messaggio di rifiuto. `stream-start` e i due `flush-*` sono
  riconosciuti per nome, non per enum numerico;
- l'installazione e la rimozione della probe sono loggate con tempo monotono: `probe installed at`
  e `probe removed after X ms` (solo se una probe era presente). Una rimozione prima di qualsiasi
  `EVENT … type=caps` distingue l'ipotesi 3 del report (disarm prematuro) dalle altre;
- il trigger dev `nativejelly-pcmhd-timeout` contiene i secondi di attesa (default 10, clamp 1..60;
  contenuto vuoto o non numerico → 10). Viene letto una volta per processo. `pcmhd_wait_ready()`
  scrive `waiting for sink CAPS timeout=Ns` e, solo se l'attesa scade davvero (non su un rifiuto C
  immediato), `sink CAPS wait timed out after Ns`.

Nessuna di queste modifiche tocca caps, proprietà, arming, timeout di default o il divieto di feed
prima di `PCMHD_SINK_READY`: un timeout più lungo può solo ritardare il rifiuto fail-closed, non
rimuoverlo.

---

## 5. Rischi residui

1. **Rumore/full-scale**: resta un rischio device finché caps e renderer LG non sono provati. Il
   trigger è esplicito e il feed ora è bloccato prima dell'accettazione CAPS.
2. **Sink target**: il file esatto `libgstlgaudiosink.so` 33.31.68 non è nel corpus. Nessun hash
   allowlist è stato inventato.
3. **Callsite**: il run diagnostico `dts-pcm-sink-diag` ha mostrato `HOOK create factory=audiosink
   armed=1`, quindi libpf usa `gst_element_factory_create`. Il timeout fail-closed resta la rete di
   sicurezza se la probe non viene raggiunta.
4. **EOF**: l'ultimo chunk parziale è padded a 32 ms; può aggiungere silenzio finale, ma non perde
   frame DTS.
5. **Read-ahead**: il carrier è 3 MB/s; la coda audio passa a 4 MiB solo in questa modalità diretta.
6. **TrueHD/MAT**: fuori scope. Il trigger riguarda solo DTS.
7. **Verifiche**: nessuna build Rust/C/ARM, nessun test host eseguito, nessun IPK, nessuna TV.
8. **Timing CAPS-only**: il donor imposta la proprietà anche prima di un nuovo `STREAM_START`
   quando il renderer viene riaperto; questa patch minima non copre quel caso. Un resume/seek
   andrà misurato separatamente.

---

## 6. File principali

- `rust-modules/src/player/es_carrier.rs` — atomici C, handshake, timing supportato, packer, EOF.
- `rust-modules/src/player/engine.rs` — guard di rollback, gate sample rate, payload fail-closed.
- `rust-modules/src/player/ff.rs` — validazione container/core/packet, attesa caps, flush EOF.
- `rust-modules/src/{catalog/models.rs,jf/convert.rs,metadata.rs,route/*.rs}` — sample rate sorgente
  conservato nel route e nella snapshot della traccia.
- `src/pcmhd_sink.c` — hook C pubblico, caps validation, refcount, disarmo.
- `Makefile`, `ci/check-elf.sh`, `.github/workflows/ci.yml` — gate feature-aware.
- `ci/pcmhd-sink-test.c`, `ci/test-pcmhd-sink.sh`, `ci/test_check_elf.py` — test aggiunti.
- `docs/agent-reports/verify-pcmhd-carrier.py` — verifica statica dei nuovi contratti.

---

## 7. Verifiche nella revisione correttiva

Eseguite: solo controlli statici/leggeri documentati nel report dei fix (`git diff --check`, test
Python del gate ELF, verifica statica del carrier quando il corpus locale è disponibile).

Non eseguite: `cargo`, `make`, compilazione C, harness C, build ARM/IPK, deploy, TV, Docker, pull di
dipendenze. I vecchi risultati Docker riportati nel commit `55d15b6b` riguardano il prototipo
precedente e non provano questa revisione.

### Aggiornamento alla revisione diagnostica `dts-pcm-major10-diag`

Aggiunti `pcmhd-force`, la funzione pura `pcmhd_firmware_allowed` e i log dei gate. Il verificatore
statico `docs/agent-reports/verify-pcmhd-carrier.py` è stato aggiornato in modo minimale e **strettamente
necessario**: i valori dei gate in `engine.rs` sono ora variabili locali lette una volta sola (non più
chiamate inline), quindi il controllo sul sample rate segue `let sample_rate = ...;` +
`sample_rate == 48_000` invece della vecchia espressione inline; sono state aggiunte due asserzioni
testuali per il trigger force e per il log dei gate. Nessun gate è stato rilassato.

### Aggiornamento alla revisione diagnostica `dts-pcm-sink-diag`

Aggiunti l'interpositore `gst_element_factory_create`, le righe `HOOK make/create … armed=… session=…`
scritte nel log eventi tramite `nj_pcmhd_hooks_log()` (con il vecchio file come copia secondaria) e i
contatori atomici riportati nel messaggio di rifiuto. Aggiornati `Makefile`, `ci/check-elf.sh`,
`ci/test_check_elf.py`, `ci/pcmhd-sink-test.c` e il verificatore statico. Nessuna modifica a caps,
feed, timeout o gate. Questa lane non ha toolchain (`make`, `cargo`, `cc` assenti): non sono stati
eseguiti compilazione C, harness C, build ARM, IPK, deploy o TV; restano da fare sui gate di CI.

### Aggiornamento alla revisione `dts-pcm-caps-diag`

`pcm-multi-ch` non viene più impostato/verificato in `install_locked()`: la probe viene solo
installata. Sul primo evento CAPS la callback risale al sink con
`gst_pad_get_parent`/`gst_object_get_parent`, imposta e verifica la proprietà, logga il valore e
solo dopo valida/riscrive le caps; su valore diverso da `1` preserva l'evento originale e disarma.
Aggiornati harness C, test del gate ELF, verificatore statico e questo documento. `PCMHD_CAPS`,
validazione 192 kHz/8ch, timeout 10 s, gate armed e divieto di feed prima di `PCMHD_SINK_READY`
sono invariati. Nessuna patch `STREAM_START` in questa revisione.

Nota API: `gst_pad_get_parent` è pubblica ma è una macro in GStreamer 1.x
(`gst_object_get_parent(GST_OBJECT_CAST(pad))`), non un simbolo `.dynsym`; il codice tenta il nome
richiesto e ripiega su `gst_object_get_parent`, verificato esportato dalla libgstreamer dell'host.
L'harness esercita entrambi i casi. Nessuna build/toolchain disponibile in questa lane.

### Aggiornamento alla revisione `dts-pcm-events-diag`

Aggiunti il log di ogni evento della probe (sequenza fino a 64 righe per sessione + riga di
soppressione), i contatori `events/caps/start/flush` con accessore C e `pcmhd_event_counts()` in
Rust, i log `probe installed at` / `probe removed after X ms` e il trigger dev
`nativejelly-pcmhd-timeout` (1..60 s, default 10) con i due messaggi di attesa/scadenza. Il messaggio
di rifiuto riporta ora anche i quattro contatori eventi. Nessuna modifica a caps, validazione
192 kHz/8ch, arming, feed prima dell'handshake o semantica fail-closed. Toolchain assente anche in
questa lane: compilazione C/Rust e harness C non eseguiti.

### Aggiornamento alla revisione `dts-pcm-hasname-diag`

Il run `0830f67b` (`docs/evidence/pcmhd-events-diag-tv-result.md`) ha mostrato due eventi arrivati
8 ms dopo l'installazione ma classificati entrambi `unknown`: `gst_event_get_type()` in GStreamer
1.x è la funzione GType, non l'accessor del tipo evento. La classificazione usa ora l'API pubblica
ed **esportata** `gst_event_has_name()` (verificata con `readelf --dyn-syms` su libgstreamer-1.0):
`caps`, `stream-start`, `flush-start`, `flush-stop`, `segment`, `eos`, altrimenti `other`. I simboli
`event_get_type`/`event_type_get_name` e i numeri di evento dell'harness sono stati rimossi; il fake
confronta solo il nome dell'evento. Set/get di `pcm-multi-ch`, contatori e riscrittura CAPS scattano
esclusivamente per `caps`. Nessuna modifica a caps, validazione 192 kHz/8ch, timeout, gate armed o
fail-closed. Toolchain assente: compilazione e harness C non eseguiti in questa lane.

### Aggiornamento alla revisione `dts-pcm-probe-ident`

Il run `095d17c9` (`docs/evidence/pcmhd-hasname-tv-result.md`) ha chiuso il bug `unknown`, ma in 30 s
la probe ha visto solo due eventi `other` e nessuna CAPS; il log `GST_PADS:5`
(`docs/evidence/pcmhd-hasname-tv-dtsx-gst-pads.log`) mostra il renderer `lgaudiorender0:sink` che
negozia `audio/x-raw S16LE interleaved 44100 Hz 8ch` e due item droppati da una probe altrui.

Questa revisione è **solo diagnostica** e usa esclusivamente API pubbliche:

- ogni riga `EVENT` include `pad=<nome>` ottenuto con `gst_object_get_name(pad)` (già risolto per il
  nome del factory); la copia viene liberata con `g_free` di libglib, risolto in modo opzionale — se
  manca la si lascia vivere fino al limite di 64 righe per sessione, senza inventare un allocator;
- `event_label_locked()` interroga con `gst_event_has_name()` **tutti** i nomi standard GStreamer 1.x,
  ordinando i più probabili per primi, più le grafie custom legacy (`custom-downstream-omp`,
  `custom-inband`, `custom-downstream-oob`, `custom-downstream-sticky`, `custom-both-oob`). Un nome
  non presente nella versione in esecuzione semplicemente non corrisponde; il fallback resta `other`;
- **nessun** accessore del tipo della probe e **nessun offset di struct**: `gst_pad_probe_info_type`
  non è una funzione GStreamer e `gst_pad_probe_info_get_type` esiste solo dalla 1.28, quindi usare
  l'uno o l'altro comporterebbe disarmare il hook o leggere `GstPadProbeInfo` a mano. La maschera
  `0x140` (`EVENT_DOWNSTREAM|EVENT_FLUSH`) e l'assenza di warning `GST_IS_EVENT` nel run precedente
  bastano a garantire che gli item siano eventi.

Come leggere il prossimo run:

| Evidenza nel log eventi | Interpretazione |
|---|---|
| `pad=lgaudiorender0:sink` con `type=caps rate=44100` (riga `sink CAPS`) | la probe è sul pad giusto; il carrier non parte perché la forma negoziata è 44.1 kHz, non per un pad sbagliato — **non** rilassare la validazione 192 kHz/8ch. |
| `pad=<qualcosa>:proxypadN` o un pad interno di `audiobin` | la probe è installata su un pad interno che non vede le CAPS del renderer; va rivisto il punto di installazione, non la classificazione. |
| `type=custom-downstream*` / `type=tag` / `type=latency` / `type=stream-collection` | i due eventi `other` erano eventi standard non coperti dalla vecchia lista di sei nomi. |
| `type=other` con `pad=lgaudiorender0:sink` | evento proprietario LG o evento senza struttura (`gst_event_has_name()` guarda il nome della struttura, non il tipo evento): serve un'altra diagnostica, sempre senza offset. |
| `pad=?` | `gst_object_get_name` non ha restituito un nome: controllare che la probe sia installata su un pad con parent valido. |

`PCMHD_CAPS`, la validazione 192 kHz/8ch, la maschera della probe, il timeout, il gate armed, il
divieto di feed prima di `PCMHD_SINK_READY` e il fail-closed sono invariati. Aggiornati harness C,
test del gate ELF e verificatore statico. Toolchain assente in questa lane: compilazione C/Rust e
harness C non eseguiti.

### Aggiornamento alla revisione `dts-pcm-gtype-class` (correzione)

Il disassemblaggio di `/usr/lib/libgstreamer-1.0.so.0` 1.28.9 ha smentito l'assunto su cui era
basata la sezione precedente: `gst_event_has_name()` **non** confronta il nome del tipo evento, ma
legge il campo `structure` dell'evento (offset privato 0x34) e chiama `gst_structure_has_name()`;
se la struttura è NULL ritorna FALSE. Le CAPS possono non avere struttura, quindi
`has_name(event,"caps")` è falso anche per una CAPS reale: il mancato riconoscimento delle CAPS sul
TV **non** dimostra che la probe sia sul pad sbagliato.

La classificazione usa ora solo ABI pubblica:

- `GstMiniObject` ha `GType type` come **primo campo** documentato: `GType t = *(GType *)event;`
  è la classe concreta (`GstEventCaps`, `GstEventStreamStart`, …), non un offset della struct privata
  `GstEvent`;
- `g_type_name()` di libgobject (simbolo obbligatorio, al pari di `g_object_set/get`) dà il nome
  della classe; se manca, la hook resta disarmata con `NOT ARMED: libgobject has no g_type_name`;
- 24 classi note sono mappate su etichette stabili (`caps`, `stream-start`, ..., `custom-both-omp`);
  le altre restano `other`, ma il nome grezzo della classe è loggato in `gtype=` (troncato a 64
  caratteri, `?` se `g_type_name` ritorna NULL). Così un evento proprietario LG è identificabile
  anche senza conoscerne l'enumerazione;
- `gst_event_has_name()` e i 33 nomi della revisione precedente sono stati **rimossi** dalla
  classificazione; `pad=` resta come nella revisione `dts-pcm-probe-ident`.

Come leggere il run successivo:

| Evidenza nel log eventi | Interpretazione |
|---|---|
| `type=caps gtype=GstEventCaps` con `pad=lgaudiorender0:sink` | la probe riceve le CAPS: il precedente `other` era un effetto della API sbagliata, non un pad errato. |
| `type=other gtype=GstEvent<nomeLG>` | evento proprietario LG: il nome grezzo identifica l'emittente senza bisogno di enum. |
| `type=other gtype=?` | `g_type_name` non ha restituito un nome per quella GType; il contatore `other` resta valido. |
| `sink CAPS ... rate=44100` | la forma negoziata resta 44.1 kHz/8ch: il carrier non parte per la validazione 192 kHz/8ch, che **non** va rilassata. |
| `NOT ARMED: libgobject has no g_type_name` | il firmware non esporta il simbolo obbligatorio: nessuna probe installata, fail-closed invariato. |

Nessuna modifica a maschera `0x140`, `PCMHD_CAPS`, validazione 192 kHz/8ch, timeout, gate armed,
divieto di feed prima di `PCMHD_SINK_READY` o semantica fail-closed. Toolchain assente in questa
lane: compilazione C/Rust e harness C non eseguiti.

### Aggiornamento alla revisione `dts-pcm-structure-names` (correzione finale)

Le misure a runtime con le binding Python su GStreamer 1.28.9 e il controllo dei nomi nella libreria
hanno corretto anche la sezione `dts-pcm-gtype-class`:

```text
caps         type=caps         structure=GstEventCaps        has_name("caps")=False  has_name("GstEventCaps")=True
stream-start type=stream-start structure=GstEventStreamStart  has_name("stream-start")=False  has_name("GstEventStreamStart")=True
segment      type=segment      structure=GstEventSegment
flush-stop   type=flush-stop   structure=GstEventFlushStop
flush-start  type=flush-start  structure=None
eos          type=eos          structure=None
```

Quindi `gst_event_has_name()` è l'API giusta: confronta il nome della struttura, ma va interrogata
con la grafia **stile classe**. L'affermazione precedente («le CAPS non hanno struttura») era errata.
Inoltre `g_type_name(*(GType *)event)` restituisce sempre `GstEvent` (GStreamer 1.x non ha
sottoclassi per tipo): quella diagnostica era inutile ed è stata rimossa insieme a `g_type_name`,
al typedef `GType` e a ogni lettura del primo campo dell'oggetto.

Stato attuale:

- `gst_event_has_name()` e `gst_event_get_structure()` sono simboli obbligatori; se mancano la probe
  non viene armata (fail-closed invariato);
- ogni tipo noto prova prima il nome struttura stile classe e poi il nome minuscolo per
  compatibilità. Attenzione a `GstEventQOS` (maiuscolo) e alle tre varianti `GstEventToc*`;
- nomi struttura verificati nella libreria: `GstEventBufferSize`, `GstEventCaps`, `GstEventFlushStop`,
  `GstEventGap`, `GstEventInstantRateChange`, `GstEventInstantRateSyncTime`, `GstEventLatency`,
  `GstEventQOS`, `GstEventSeek`, `GstEventSegment`, `GstEventSegmentDone`, `GstEventSelectStreams`,
  `GstEventStep`, `GstEventStreamGroupDone`, `GstEventStreamStart`, `GstEventTocCurrent`,
  `GstEventTocGlobal`, `GstEventTocSelect`;
- `flush-start` ed `eos` non hanno struttura: restano `other` con `st=?`, senza inventare una
  classificazione;
- la riga `EVENT` riporta `st=<nome-struttura>`, così anche un evento proprietario LG non mappato
  mostra il proprio nome; `pad=` resta invariato.

Come leggere il prossimo run:

| Evidenza nel log eventi | Interpretazione |
|---|---|
| `type=caps st=GstEventCaps` | finalmente le CAPS sono riconosciute: i precedenti `other` erano dovuti al nome minuscolo passato a `has_name`, non a un pad sbagliato. |
| `type=other st=GstEvent<nomeLG>` | evento proprietario LG: il nome della struttura identifica l'emittente. |
| `type=other st=?` | evento senza struttura (flush-start/eos) o struttura senza nome; non confonderlo con un evento proprietario. |
| `sink CAPS ... rate=44100` | la forma negoziata resta 44.1 kHz/8ch: il carrier non parte per la validazione 192 kHz/8ch, che **non** va rilassata. |

Nessuna modifica a maschera `0x140`, `PCMHD_CAPS`, validazione 192 kHz/8ch, timeout, gate armed,
divieto di feed prima di `PCMHD_SINK_READY` o semantica fail-closed. Toolchain assente in questa
lane: compilazione C/Rust e harness C non eseguiti.

### Aggiornamento alla revisione `dts-pcm-caps-parent-diag`

`gst-inspect-1.0 audiosink` sul TV e l'ispezione della libreria ARM 1.24 hanno confermato:

- la factory `audiosink` è `GstLgAudioRender`, derivata da `GstBaseSink` ed **elemento foglia**:
  il pad `sink` appartiene al renderer, quindi `gst_pad_get_parent(pad)` restituisce proprio
  l'elemento che espone `pcm-multi-ch` (non serve risalire a un bin intermedio);
- `pcm-multi-ch` è Boolean, default **false**, readable/writable, descrizione
  "pcm multi channel for netflix (directmedia)";
- il template del pad è `audio/x-raw` con rate [1, 384000] e channels [1, 10]: 192 kHz/8ch rientra
  nel range, quindi il rifiuto osservato non è dovuto a un template troppo stretto;
- nella libreria 1.24 mancano i nomi struttura `GstEventEos`, `GstEventProtection` e
  `GstEventStreamCollection`, ma esistono `GstTagList-stream` (usato dagli eventi tag) e
  `stream-collection` minuscolo (usato dall'evento stream-collection).

Modifiche minime, senza cambi di comportamento:

- `event_label_locked()` accetta anche `GstTagList-stream` per `tag` e `stream-collection` minuscolo
  per `stream-collection`; nessuna voce esistente è stata rimossa;
- prima del setter la proprietà viene **letta** e loggata come `pcm-multi-ch before=<valore>`:
  `before=1` significa "già true", `before=0` che il setter è necessario, `-1` che la proprietà non
  è leggibile. Il round trip successivo e il fail-closed restano identici;
- una riga `caps parent=<nome>` (es. `lgaudiorender0`) viene scritta **una sola volta per
  installazione**, con un contatore dedicato azzerato a ogni disarmo: conferma definitiva che la
  probe è installata sul renderer. Il nome usa `gst_object_get_name` ed è liberato con
  `free_name_locked`, come già per `pad=` e per il nome del factory.

Nessuna modifica a maschera `0x140`, `PCMHD_CAPS`, validazione 192 kHz/8ch, timeout, gate armed,
divieto di feed prima di `PCMHD_SINK_READY` o semantica fail-closed.

### Aggiornamento alla revisione `dts-pcm-rate-48k` (ritorno al sink)

I due test TV sugli esperimenti appsrc hanno mostrato che una probe sul src pad che spinge/droppa le
caps, o che inietta sul peer, **rompe libpf**: la catena audio non raggiunge più il renderer
(`events=0`). La build `997b6ade`, senza modifiche all'appsrc, riceve invece regolarmente le caps
`S16LE 44100 8ch` al sink: era solo `is_our_pcm()` a rifiutarle perché richiedeva 192000.

Gli esperimenti appsrc sono quindi stati **rimossi** (ripristino della base `997b6ade`) e la
riscrittura torna a essere fatta **al sink**, senza toccare l'appsrc:

- `base_pcm_matches()` accetta come PCM valido `rate` 44100, 48000 o 192000 (sempre S16LE,
  interleaved, 8 canali). 96000 e gli altri rate restano rifiutati;
- la caps carrier non è più la costante fissa a 192 kHz: è costruita a runtime con `snprintf` e
  `gst_caps_from_string()` partendo dal **rate negoziato in ingresso**, aggiungendo
  `es=true`, `codec-str=mat`, `clock-x4=true`, `data-rate=192000`, `data-channels=8`,
  `data-bps=16`, `acmod=0` e il `channel-mask` in arrivo se non nullo. `PCMHD_CAPS` resta solo la
  costante di riferimento per il caso 192000;
- il sink legge `data-rate` e `clock-x4` in campi distinti da `rate`, quindi il clock dati è 192 kHz
  mentre la pipeline resta a 44,1/48 kHz e `audioresample0` non converte il bitstream;
- log una volta per sessione: `session=N carrier caps rate=<negoziato> data-rate=192000 clock-x4=1`;
  la riga `sink CAPS ...` riporta già il `rate` negoziato.

In parallelo la dichiarazione del Load è passata da 192 kHz a **48 kHz**: `with_pcmhd_info()` in
`engine.rs` ora produce `pcmInfo` S16LE / 8-channel / interleaved / `sampleRate:48` / 16 bit e la
validazione finale controlla lo stesso valore. Motivo: libpf supporta al massimo 48 kHz
(`setPCMInfo`), 48x4 = 192 kHz esatti con `clock-x4`, e 48 kHz è il rate nativo del core DTS.
`PCMHD_CHUNK` resta 98304 byte (32 ms a 192 kHz) e il feed è invariato.

Timeout, gate armed, fail-closed, divieto di feed prima di `PCMHD_SINK_READY` e `pcm-multi-ch`
sono invariati. Toolchain assente: `cargo test`, compilazione C e harness C non eseguiti in questa
lane.

### Aggiornamento alla revisione `dts-pcm-audioresample-push`

Il test TV della build `0ffc14b0` (con trigger di override delle caps) ha negoziato 48000/8ch e il
sink ha accettato la CAPS sostitutiva (`send_event=1`), ma l'app è terminata con **SIGABRT** subito
dopo. Inviando addirittura una CAPS identica a quella in arrivo (senza `es` e senza campi carrier)
l'app aborta comunque: la causa non è il contenuto delle caps, ma la **rientranza** — un evento CAPS
viene spedito nel pad del sink dall'interno della sua stessa probe. Le build che non riscrivevano
(`state=0`) non sono mai crashate.

Nuova strategia: la riscrittura si sposta **a monte**, sul src pad dell'elemento `audioresample`
(factory "audioresample", subito prima della coda audio e del renderer nella pipeline libpf):

- probe generica sul pad `src`, maschera `0x40` (EVENT_DOWNSTREAM), installata sia da
  `gst_element_factory_make` sia da `gst_element_factory_create` quando il carrier è armato; array di
  al massimo 4 sonde, una per pad, con rimozione totale in `nj_pcmhd_disarm()`;
- `on_resample_event()` riconosce `GstEventCaps`, richiede `audio/x-raw` S16LE/interleaved/8ch con
  rate in {44100, 48000, 192000} e `es` non true, costruisce le caps carrier con
  `carrier_caps_text()` (rispettando l'override del trigger `nativejelly-pcmhd-caps`), le invia con
  `gst_pad_push_event()` dentro il guard `in_src_rewrite` e ritorna `PCMHD_PROBE_DROP` solo se il push
  riesce; su fallimento ritorna `OK` e lascia l'originale;
- log una volta per sessione: `session=N carrier caps pushed at audioresample rate=<rate>`;
- il probe del sink **non spedisce più alcun evento**: se `is_our_pcm()` restituisce 1 (PCM ma non
  carrier) chiama `refuse_carrier(session, "sink did not receive the carrier CAPS")` e ritorna OK;
  se restituisce 2 verifica `pcm-multi-ch` e segnala la prontezza come prima.

Nessun evento viene quindi immesso nel pad del sink dalla sua probe: niente rientranza e niente
SIGABRT. Invariati: maschera `0x140` del sink, `PCMHD_CAPS`, dichiarazione del Load a 48 kHz,
timeout, gate armed, divieto di feed e fail-closed.

### Aggiornamento alla revisione `dts-pcm-primer`

La build `45a1bce3` è stabile ma il sink non riceve CAPS/stream-start (`events=0`) e il demuxer
aspetta 30 s prima di alimentare: il ramo audio a monte produce le CAPS solo dopo il **primo
buffer**, quindi attendere l'handshake prima di accodare qualsiasi cosa è un deadlock circolare.

Il demuxer ora accoda **un solo chunk carrier reale** (98304 B, 32 ms a 192 kHz) prima dell'attesa:

- in fase di apertura restano tutte le validazioni (route DTS IEC, `rate == 48000`, container, core
  timing), ma la chiamata a `pcmhd_wait_ready()` è rimossa;
- `pcmhd_primer_pending` parte uguale a `pcmhd` accanto al packer;
- il check è nel punto in cui il primo AU `pcmhd` viene accodato con `aq_push_gated`, **dopo** un push
  riuscito (`pushed == 0`) e non dopo la sola creazione del chunk; il flag viene azzerato prima
  dell'attesa, quindi il comportamento non si ripete;
- log attesi:
  `ff: PCM carrier primer queued (98304 B); waiting for sink CAPS before more audio`, poi
  `waiting for sink CAPS timeout=Ns` e, se riesce,
  `ff: PCM carrier primer accepted; continuing feed`;
- se l'handshake fallisce, il rifiuto dice esplicitamente che un chunk primer è già stato accodato
  (`... after one primer chunk (98304 B) was already queued`) e riporta hook/create/event counts;
  non dice più "no carrier bytes fed". Seguono `set_pcmhd(false)`,
  `native_audio_header_refused`, `demux_failed`, chiusura dell'input e stop del loop, come nel
  rifiuto precedente;
- il metodo `pcmhd_wait_ready()` e i suoi timeout restano invariati; invariati anche packer,
  `PCMHD_CHUNK` (98304 B), il gate armed e la probe C.

Rischio noto: se il sink non è ancora pronto, il primer può essere riprodotto come audio PCM non carrier
per circa 32 ms prima della CAPS carrier — un pop/breve rumore. È il prezzo per rompere il deadlock;
il fail-closed resta intatto e il feed successivo è bloccato fino all'handshake.

### Aggiornamento alla revisione `dts-pcm-appsrc-caps`

Il primer raggiunge libpf (`feed a#1 sz=98304 reply=O`), ma il log GStreamer mostra
`audio-app-es:src caps query result=0`: l'appsrc non ha caps, quindi il buffer viene scartato e il
sink non vede eventi. Il Load dichiara PCM 48 kHz/8ch, ma libpf non configura la proprietà `caps`
dell'elemento.

Alla creazione di un elemento con factory `appsrc`, se il carrier è armato e la sessione è corrente:

- si legge il nome dell'elemento con `gst_object_get_name` (simbolo già risolto);
- solo se il nome è esattamente `audio-app-es` si costruiscono le caps con `gst_caps_from_string` e
  si chiama `g_object_set(element, "caps", caps, 0)`, liberando poi caps e nome;
- `video-app-es` e ogni altro appsrc restano intatti;
- log una volta per sessione: `session=N audio-app-es caps set: S16LE 48000 8ch`.

Le caps impostate sono `audio/x-raw`, `format=S16LE`, `layout=interleaved`, `rate=48000`,
`channels=8`, `channel-mask=0xc3f`: così l'appsrc emette normalmente l'evento CAPS e il primer può
fluire verso audioresample e il renderer. La modifica vale sia per `gst_element_factory_make` sia per
`gst_element_factory_create`. Invariati: probe audioresample (inerti), probe sink, deferred send e
primer Rust.

### Aggiornamento alla revisione `dts-pcm-peer-resample`

Le caps dell'`audio-app-es` ora raggiungono `audioresample0:src`, ma vengono droppate dalla probe
di libpf su quello stesso pad (`probe_hook_marshal:<audioresample0:src> asked to drop item`): il push
sul pad passa dalla catena di probe di libpf e viene scartato, senza raggiungere il renderer.

La probe audioresample torna attiva ma cambia bersaglio:

- riconosce CAPS `GstEventCaps` con struttura `audio/x-raw` S16LE/interleaved/8ch e rate
  44100/48000/192000, con `es` non true;
- costruisce la caps carrier con `carrier_caps_text()` (rispetta l'override del trigger) e ne crea
  l'evento;
- ottiene il **peer** del src pad con `gst_pad_get_peer` (sul lato downstream, un sink pad) e invia
  l'evento con `gst_pad_send_event(peer, …)`, rilasciando poi peer e caps;
- log una volta per sessione: `session=N audioresample caps via peer rate=<rate> ok=<0|1>`;
- ritorna **sempre `PCMHD_PROBE_OK`**: l'evento originale continua e la probe di libpf gestisce lo
  stato che si aspetta. Nessun DROP da questa probe.

Se il peer manca o l'invio fallisce viene loggato il motivo e l'evento originale passa comunque
(fail-open sull'originale, senza toccare il fail-closed del carrier). Il percorso del sink, il
deferred send, il primer Rust e le caps impostate su `audio-app-es` restano invariati.

### Aggiornamento alla revisione `dts-pcm-sticky-peer`

Con la build `582f7c7a` l'handshake riesce (`sink CAPS ... es=1 clock-x4=1 codec-str=mat
data=192000/8/16 mask=0 state=2`, `carrier CAPS already complete`, `primer accepted; continuing
feed`), ma il renderer crasha con SIGSEGV in libaa: stderr ripete
`Got data flow before stream-start event` e `before segment event` su pcm-reformatter, audiobin,
audio-sink-Queue e lgaudiorender0. La probe di libpf su `audioresample0:src` droppa infatti anche
`stream-start` e `segment`, mentre la nostra probe inoltrava al peer solo la CAPS carrier.

Ora `on_resample_event()` riconosce anche `GstEventStreamStart` e `GstEventSegment`:

- ottiene il peer del pad, **copia** l'evento con `gst_event_copy` (obbligatorio, perché
  `gst_pad_send_event` consuma l'argomento) e invia la copia al peer;
- rilascia il peer e logga una sola volta per sessione per tipo:
  `session=N forwarded stream-start to audioresample peer ok=<0|1>` e
  `session=N forwarded segment to audioresample peer ok=<0|1>`;
- ritorna sempre `PCMHD_PROBE_OK`: l'originale continua e la probe di libpf gestisce lo stato che
  si aspetta. Se peer mancante, copia fallita o invio rifiutato, log e OK.

La CAPS carrier resta invariata (costruita con `carrier_caps_text`/override e inviata al peer). Non
sono state toccate le caps di `audio-app-es`, il primer Rust, la probe sink o il deferred send.

### Aggiornamento alla revisione `dts-pcm-sticky-renderer`

Le copie di stream-start e segment ora raggiungono `audio-sink-Queue:src` (`ok=1`), ma non arrivano
a `lgaudiorender0:sink`: la queue le trattiene e il renderer continua a crashare con
`Got data flow before stream-start/segment event`.

`forward_sticky_to_peer()` ora fa **due invii con due copie distinte**:

1. una copia al peer del pad audioresample, come prima;
2. una seconda copia direttamente a `probe_pad`, il sink pad salvato dalla probe del renderer. Non
   serve un riferimento aggiuntivo: la probe lo mantiene vivo e l'invio è protetto dal controllo di
   sessione/gate armed.

Il peer resta quindi il percorso normale, mentre l'invio diretto garantisce che il renderer riceva
gli sticky event prima di qualsiasi buffer. Log una volta per sessione anche per l'esito diretto:
`session=N forwarded <tipo> to renderer ok=<0|1>`. Se `probe_pad` manca o la sessione non è corrente
non viene fatto il secondo invio. La CAPS carrier, le caps di `audio-app-es`, il primer e il deferred
send restano invariati.

### Aggiornamento alla revisione `dts-pcm-segment-gate` (storico, superato)

> Questa sezione descrive l'ordine CAPS→segment allora tentato. È superata dalle revisioni
> successive: il segmento sintetico va ora **prima** delle CAPS carrier.

Stream-start e segment arrivano ora al renderer, ma il log mostrava `carrier CAPS already complete` e
`primer accepted; continuing feed` **prima** del segment (43 ms dopo): il feed partiva senza che il
renderer avesse visto un segment successivo alle CAPS carrier, quindi il crash
`data flow before segment` restava.

Il segnale di prontezza è ora subordinato a un ordine preciso:

- `gst_segment_init` e `gst_event_new_segment` sono simboli obbligatori. Il segmento sintetico è
  costruito in `unsigned char storage[128]` inizializzato a zero e passato a `gst_segment_init` con
  `GST_FORMAT_TIME` (3): la funzione pubblica riempie i campi senza che noi tocchiamo offset di
  `GstSegment`;
- subito dopo l'invio riuscito della CAPS carrier al peer, `send_synthetic_segment()` crea **due**
  eventi segmento distinti: uno al peer e uno direttamente a `probe_pad`. Il log once-per-session è
  `session=N synthetic segment sent to peer/renderer ok=P/R`; se un invio fallisce resta il
  fail-closed;
- il probe del sink non chiama più `nj_pcmhd_sink_ready()` sulle CAPS carrier: imposta solo
  `carrier_caps_seen`. La prontezza scatta quando arriva un evento `segment` con il flag già attivo,
  loggando `session=N segment received after carrier CAPS; sink ready` una volta;
- il flag `synthetic_segment_sent` evita di inoltrare di nuovo un segment upstream dopo quello
  sintetico, così il feed non viene ritardato.

Invariati: primer Rust, caps di `audio-app-es`, deferred send e il resto del percorso CAPS.

### Aggiornamento alla revisione `dts-pcm-libpf-probe` (correzione prima della build)

Il log GStreamer ha mostrato che anche le copie inviate direttamente a `lgaudiorender0:sink`
finiscono in `probe_hook_marshal ... asked to drop item`: `gst_pad_send_event=1` significa solo
"nessun errore", non "evento consumato dal renderer". La probe droppante è di **libpf**, non del
plugin LG (`gst-inspect` del plugin non mostra probe).

Due correzioni:

1. **Interposizione di `gst_pad_add_probe`**: esportata solo con `PCMHD_HOOK`. Quando il carrier è
   armato e la chiamata riguarda esattamente `probe_pad` con maschera `0x40`
   (EVENT_DOWNSTREAM, la stessa usata da libpf), la probe di libpf non viene installata: log once
   `session=N suppressed libpf renderer event probe mask=0x40 callback=%p`. Ogni altra chiamata è
   inoltrata alla vera funzione risolta con `RTLD_NEXT`, senza ricorsione: le nostre probe usano la
   funzione reale e non si auto-sopprimono.
2. **Ordine sticky → CAPS**: il segmento sintetico viene ora inviato **prima** della CAPS carrier
   (prima al renderer, poi al peer); se uno dei due invii fallisce, non viene inviata la CAPS e il
   fail-closed scatta con evento originale preservato. Lo storage opaco del segmento è
   `_Alignas(8) unsigned char[128]` (contiene `guint64`), zero-init e `gst_segment_init(..., TIME)`.

Il ready non richiede più un segment dopo le CAPS: scatta quando sono presenti tutti e quattro i
fatti — `renderer_probe_suppressed`, `sink_segment_seen`, `carrier_caps_seen`,
`synthetic_segment_ok` — valutati su entrambi gli eventi. Log once:
`session=N stream-start/segment/carrier CAPS ready; feed may start`. Il segment upstream non viene
rinoltrato dopo quello sintetico. Primer, caps di `audio-app-es` e deferred send invariati.

### Aggiornamento finale (dopo il NO-GO di `49ba711`): fallback deferred, no-op probe e cinque fatti ready

La review ha trovato un percorso che non passava da `on_resample_event`: `install_locked()` può
trovare le CAPS già correnti sul pad e avviare `deferred_caps_thread()`, che inviava la CAPS carrier
senza generare il segmento — `synthetic_segment_ok` restava 0 e il ready non arrivava mai.

Correzioni:

- `src_probe_pad_ref(session)` prende, sotto `pcmhd_lock`, una reference al primo src probe della
  sessione. `deferred_caps_thread()` la usa per chiamare `send_synthetic_segment()` **prima** di
  costruire/inviare la CAPS carrier; se manca il src pad o il segmento non riesce, scatta il
  fail-closed e nessuna CAPS viene inviata.
- `send_synthetic_segment()` è protetto da `synthetic_lock`: deferred thread e callback di streaming
  non possono doppiare l'invio. `renderer_pad_ref(session)` restituisce una reference al sink pad
  sotto lock, usata anche da `forward_sticky_to_peer()`; il riferimento è rilasciato dopo l'invio.
- La risoluzione della vera `gst_pad_add_probe` è protetta da `sym_lock` e rigetta il caso in cui
  `dlsym` restituisca il nostro wrapper.
- La probe di libpf non viene più soppressa restituendo 0: viene sostituita da una probe no-op che
  ritorna sempre `GST_PAD_PROBE_OK`, passando `user_data`/`destroy_data` originali alla vera
  `gst_pad_add_probe`. Così libpf riceve un ID valido e la distruzione dei dati resta corretta; il
  flag `renderer_probe_suppressed` è impostato solo se l'ID è nonzero, e il log riporta
  `suppressed ... replacement id=<id>`. La maschera `0x40` è verificata nel callsite
  `UriSWDecPlayer::addEventProbe` (disassembly: `movs r1,#0x40`).
- Il ready richiede ora **cinque** fatti: `renderer_probe_suppressed`, `sink_stream_start_seen`
  (solo dopo la neutralizzazione della probe), `sink_segment_seen`, `carrier_caps_seen` e
  `synthetic_segment_ok`. Viene valutato su stream-start, segment e CAPS state=2; log once
  `session=N stream-start/segment/carrier CAPS ready; feed may start`.
- Le CAPS carrier continuano a seguire il segmento sintetico: **segment → CAPS → ready → feed**.
  Se `gst_event_new_segment()` crea l'evento per il peer ma `gst_pad_get_peer()` fallisce, l'evento
  viene rilasciato con `gst_mini_object_unref()` per evitare il leak.

L'harness distingue ora la probe propria da quella esterna di libpf (ID/callback/user separati),
verifica la no-op con ID valido, il percorso deferred, l'ordine stream-start→segment→CAPS e che il
ready non arrivi senza stream-start.

### Aggiornamento `pcmhd-probe-ident`: trigger check one-shot, neutralizzazione ritentata fino al successo

**Evidenza TV che ha richiesto questo cambio**: il wrapper `gst_pad_add_probe` è stato chiamato una
sola volta durante `dvbin`, con `pad=NULL` e `type=0x72`. La probe che droppa `stream-start`,
`segment` e CAPS su `lgaudiorender0:sink` **non** passa quindi da quell'interpositore: va enumerata
direttamente sulla lista di probe del pad. L'interpositore resta (è innocuo e serve a `dvbin`), ma
**non** più imposta `renderer_probe_suppressed`: il ready dipende ora solo da una neutralizzazione
riuscita.

Il trigger è un file opzionale, app-scoped, `/tmp/com.sostk.nativejelly.debug/nativejelly-pcmhd-probeclean`
con fallback `/tmp/nativejelly-pcmhd-probeclean`. **Senza il trigger nessun offset privato viene
letto**: il FILE viene controllato e cachato una sola volta per sessione (`probeclean_trigger_checked_session`,
con mutex dedicato e risultato in `probeclean_trigger_state`) alla prima event probe che raggiunge
il sink, subito dopo i controlli di sessione/armed/event e **prima** di gestire `stream-start`,
`segment` o CAPS. Il mutex evita che un evento concorrente salti la propria gestione mentre il
primo è ancora dentro `fopen()`. Se il trigger manca, la C fa fail-closed una sola volta
(`REFUSED ... renderer probe not neutralized: probeclean trigger absent`) e ripristina l'evento
con `OK`.

La lista delle probe, al contrario, **non** è one-shot: il test TV `13b3d861` ha mostrato che al
primo `stream-start` c'era solo la nostra `on_event` (`num_probes=1`, id=1, mask=0x3140) e che la
probe esterna è apparsa **dopo**. Quindi, con trigger presente, `renderer_probe_neutralize()` viene
chiamato a **ogni** evento del sink finché `renderer_probe_suppressed` non diventa 1. Un esito
"nessun candidato" è un'**attesa**, non un errore: non scatta `refuse_carrier`, viene loggato una
sola volta (`no external downstream renderer probe yet; retry on next event`) e l'evento continua a
essere gestito normalmente. Solo un layout invalido è fail-closed immediato.

Gli offset sono presi dal **DWARF reale di libgstreamer 1.24.0.0 della TV** (32-bit ARM), non da
header upstream:

| struct | campo | offset | nota |
|---|---|---|---|
| `_GstPad` (size 304) | `probes` (`GHookList` incorporata) | 104 | lista probe del pad |
| `_GstPad` | `num_probes` (`guint`) | 272 | 1..64 |
| `_GHookList` (size 28) | `hook_size` (`guint16`) | 4 | 32..512 |
| `_GHookList` | `is_setup` (`guint8`) | 6 | deve essere 1 |
| `_GHookList` | `hooks` (`GHook*`) | 8 | nonnull, allineato ≥4 |
| `_GHook` (size 32) | `next` | 4 | allineato ≥4 o NULL |
| `_GHook` | `hook_id` (`gulong`) | 16 | nonzero |
| `_GHook` | `flags` (`guint`) | 20 | `G_HOOK_FLAG_ACTIVE=1`; `mask = flags >> G_HOOK_FLAG_USER_SHIFT(4)` |
| `_GHook` | `func` | 24 | `dladdr((void*)((uintptr_t)func & ~1u), &Dl_info)` (Thumb) |

La validazione runtime blocca tutto prima di leggere la lista: target a 32 bit, `num_probes` 1..64,
puntatori allineati almeno 4, `hook_size` 32..512, `is_setup==1`, `hooks` nonnull. La traversata ha
limite 64, rileva cicli tramite puntatori già visitati, richiede `walked == num_probes` (lista
stabile) e valida ogni hook (`func`/`hook_id` nonzero, `next` allineato o NULL). Ogni hook viene
loggato con `session=N renderer probe id=%lu mask=0x%x callback=%p module=%s symbol=%s` (modulo e
simbolo da `dladdr`, `?` se sconosciuti).

**Gli hook senza `G_HOOK_FLAG_ACTIVE` (`flags & 1 == 0`) vengono solo loggati e non rimossi.** Sono
candidati alla rimozione solo gli hook attivi con `(mask & 0x40) != 0` (EVENT_DOWNSTREAM) e callback
diverso dalla nostra `on_event`: le probe nostre e quelle downstream con maschera diversa restano
intatte. **Tutti gli ID candidati vengono raccolti durante la traversata**; la lista viene chiusa e
solo dopo si chiama la pubblica `gst_pad_remove_probe()` per ciascun ID, loggando
`removed renderer event probe id=%lu module=%s`: la lista non viene mai mutata mentre viene letta.

Se almeno una probe è stata rimossa, `renderer_probe_suppressed=1` e il ready può scattare (con gli
altri quattro fatti). Se non c'è ancora nessuna probe esterna downstream, il flag
`renderer_probe_absent_seen=1` registra che quell'evento ha raggiunto davvero il renderer: uno
`stream-start` precoce valido viene così conteggiato (`sink_stream_start_seen`) anche se la probe
compare dopo. Il ready resta comunque bloccato finché una ritentativa non imposta
`renderer_probe_suppressed`. Il layout invalido resta un caso a parte, loggato come
`probeclean layout invalid: ...` con fail-closed immediato. L'harness host non crea il trigger:
sostituisce le due funzioni con fake che non fanno I/O e non inventano layout finti, e verifica che
senza trigger la neutralizzazione non venga mai chiamata, che un "nessun candidato" venga ritentato
e che un layout invalido rifiuti.
