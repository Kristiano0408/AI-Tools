# AI-Tools --- Registro delle problematiche tecniche

**Repository:** https://github.com/Kristiano0408/AI-Tools\
**Ambito:** revisione statica della versione pubblica `master` esaminata
durante la code review.\
**Scopo:** raccogliere le problematiche, i rischi e i miglioramenti
individuati, organizzandoli per priorità.

> **Nota sulla verifica:** questo documento riporta i rilievi emersi
> dall'ispezione statica dei sorgenti. Non è stata eseguita in questa
> sede una compilazione completa né la suite di test. I punti descritti
> come bug sono quindi problemi dedotti dal flusso del codice, da
> confermare con test di regressione prima della correzione. I
> suggerimenti architetturali sono distinti dai difetti osservati.

> **Addendum (2026-11-25):** il rilievo IDX-04 nasce invece da una
> prova runtime del server MCP in esecuzione e dal riscontro diretto
> sul database di conoscenza persistito (`knowledge.db` per
> repository). Per quel punto la dinamica è stata riprodotta e
> verificata sui dati reali, non solo dedotta dall'ispezione statica.

------------------------------------------------------------------------

# 1. Riepilogo delle priorità

| ID     | Priorità                            | Area               | Problema |
|--------|-------------------------------------|--------------------|----------|
| IDX-01 | Risolto                             | Indicizzazione     | Un'indicizzazione parziale può essere interpretata come indicizzazione completa |
| DEP-01 | Risolta                             | Dipendenze/cache   | I dipendenti vengono raccolti prima delle modifiche agli archi |
| DEP-02 | Risolta                             | Dipendenze/cache   | Propagazione BFS ricorsiva con protezione dai cicli e limite esplicito |
| DEP-03 | Risolta                             | Dipendenze/cache   | Le modifiche esterne possono aggiornare un file senza invalidare i suoi dipendenti |
| IDX-02 | Risolta                             | Indicizzazione     | I file eliminati possono restare nell'indice |
| DB-01  | Risolto                             | SQLite             | Gli errori nelle operazioni di indicizzazione non sono propagati/gestiti in modo robusto |
| IDX-03 | Risolta                             | Consistenza        | Parser e calcolo hash leggono il file in momenti distinti |
| IDX-04 | Risolto                             | Indicizzazione     | Freshness per contenuto e diagnostica esplicita se il gate resta stale dopo la scansione |
| SUM-01 | Risolto                             | Knowledge store    | Le summary sono a livello di file, non di funzione/simbolo |
| SUM-02 | Risolto                             | Knowledge store    | La repository summary non è legata a una versione effettiva dei contenuti |
| SUM-04 | Risolto                             | Knowledge store    | Summary senza provenienza, timestamp o stato di verifica esplicito |
| MCP-01 | Risolto                             | Tool API           | Alcuni parametri dichiarati nello schema non vengono applicati |
| MCP-02 | Risolto                             | Tool API           | La descrizione di alcune ricerche non corrisponde al comportamento effettivo |
| MCP-03 | Risolto                               | Context efficiency | `file_content` restituisce il file intero se non vengono specificati intervalli |
| PAR-01 | Risolto                             | Parser             | Il fallback regex per linguaggi non riconosciuti non risulta raggiungibile nel flusso ordinario |
| PAR-02 | Risolto (risoluzione statica dichiarata) | Call graph | Receiver `this`/dichiarati, identità qualificate e basi dichiarate; limiti semantici espliciti |
| PAR-03 | Risolto                             | Call graph         | Tier SQL etichettati e short-circuit; `substring` solo ultimo fallback, mai silenzioso |
| FS-01  | Media                               | Filesystem         | La scansione incrementale continua a dover attraversare e verificare i file |
| FS-02  | Media                               | Filesystem         | Le esclusioni delle directory non equivalgono a una gestione completa di `.gitignore` |
| SEC-01 | Risolto (isolamento OS escluso)   | Sicurezza          | `execute` ora bounded (limiti, timeout, cap output) ma resta non sandbox |
| SEC-02 | Risolto                             | Sicurezza          | Interpretazione dell'exit status: terminazione classificata esplicitamente |

------------------------------------------------------------------------

# 2. Indicizzazione e consistenza dell'indice - DONE

## IDX-01 --- Indicizzazione parziale interpretata come completa

**Priorità: Critica**

### Comportamento osservato

Il percorso di indicizzazione di un singolo file aggiorna
`indexing_state`. La funzione `ensure_repo_indexed()` verifica la
presenza di una riga in tale tabella e, se la trova, può considerare il
repository già indicizzato.

Il controllo non distingue chiaramente tra: - repository sottoposto a
indicizzazione completa; - repository in cui è stato indicizzato
soltanto un file; - indicizzazione completa ancora in corso o fallita.

### Scenario problematico

1.  Un agente richiede informazioni su un file.
2.  AI-Tools indicizza soltanto quel file.
3.  Viene creata la riga in `indexing_state`.
4.  In seguito l'agente esegue una ricerca globale.
5.  `ensure_repo_indexed()` trova la riga e può saltare il full index.
6.  La ricerca opera su un indice incompleto e può restituire risultati
    parziali senza segnalarlo.

### Intervento suggerito

Rappresentare esplicitamente lo stato e la copertura dell'indice. Per
esempio: - `full_index_completed`; - `indexing_in_progress`; -
`last_full_index_at`; - stato di eventuali indicizzazioni
incrementali; - eventuale errore dell'ultima scansione.

La presenza di dati indicizzati non deve essere usata come prova della
completezza dell'indice.

### Test di regressione

-   Creare un repository con più file.
-   Indicizzare un solo file.
-   Richiedere una ricerca globale.
-   Verificare che venga avviata o richiesta una scansione completa.
-   Verificare che un indice parziale sia identificabile come tale.

------------------------------------------------------------------------

## IDX-02 --- I file eliminati possono restare nell'indice DONE 

**Priorità: Alta**

### Comportamento osservato

Lo schema prevede `is_deleted`, ma nel flusso di `index_repository()`
esaminato non risulta una fase completa di riconciliazione tra: - file
presenti nel filesystem; - file registrati nel database.

### Conseguenze

Dopo la cancellazione di un file dal filesystem, il database può
conservare: - record del file; - simboli estratti; - dipendenze; -
summary; - risultati di ricerca riferiti a un percorso inesistente.

Questo può indurre l'agente a credere che una funzione o un file esista
ancora.

### Intervento suggerito

Durante una scansione completa: 1. raccogliere i file effettivamente
trovati; 2. confrontarli con i record del repository; 3. marcare come
eliminati i file non più presenti; 4. rimuovere o invalidare simboli,
dipendenze e summary associate; 5. mantenere eventualmente tombstone per
audit/debug.

La rimozione deve essere transazionale e non deve cancellare dati di
altri repository.

### Test di regressione

Indicizzare un file, eliminarlo dal filesystem, eseguire una nuova
scansione e verificare che non compaia più nelle ricerche e nel grafo.

------------------------------------------------------------------------

## IDX-03 --- Hash e parsing possono riferirsi a versioni diverse del file DONE

**Priorità: Media**

> **Risolto.** Il flusso di indicizzazione ora fissa il contenuto in un unico
> buffer: `indexer::index_snapshot(store, file_path, repo_id, content)` è l'unico
> punto che scrive la conoscenza derivata di un file e deriva hash (`compute_string_hash`),
> parsing (`parse_file(path, language, content)`), simboli, dipendenze, `size_bytes` e
> `line_count` tutti dallo stesso snapshot; `index_file()` legge il file una sola
> volta e delega. Il loop di `index_repository()` consuma l'hash già letto da
> `needs_indexing()` e rilegge al massimo una volta (retry bounded) se il file è
> cambiato tra confronto e lettura. Coperto da `tests/test_snapshot_consistency.cpp`
> (invariante deterministica + modifica concorrente con writer thread, voce T-12).

### Comportamento osservato

Il flusso esaminato esegue il parsing del percorso e successivamente
calcola l'hash rileggendo il file.

### Rischio

Se il file viene modificato tra le due letture: - il parser può produrre
simboli dalla versione A; - il database può associare quei simboli
all'hash della versione B.

L'indice risulterebbe internamente incoerente.

### Intervento suggerito

Leggere il contenuto una sola volta in un buffer immutabile e utilizzare
lo stesso snapshot per: - calcolo dell'hash; - parsing; - estrazione di
simboli e dipendenze; - eventuale estrazione di summary o metadati.

In alternativa, verificare che il file non sia cambiato durante
l'elaborazione e ripetere l'operazione se necessario.

### Test di regressione

Simulare una modifica concorrente del file durante l'indicizzazione e
verificare che hash e dati estratti appartengano sempre allo stesso
contenuto.

------------------------------------------------------------------------

## IDX-04 --- Reindicizzazione completa che non raggiunge mai `full_fresh`: tool di ricerca a livello di repository silenziosamente vuoti

**Priorità: Alta**

> **Risolto (2026-11-25).** Aggiunto `files.content_verified_at`, distinto da
> `last_indexed_at`: le scansioni complete marcano anche i file invariati
> verificati dall'hash. `touched_records()` usa il timestamp come fast path e,
> quando il file e' piu' recente o il marcatore manca, confronta l'hash corrente
> con `content_hash` prima di dichiarare stale (limite 2.000 hash per controllo).
> Il gate espone i record touched e, se una scansione termina ma la copertura
> resta non fresca, risponde con `index_status=index_stale_after_scan` e un hint
> invece di un envelope vuoto. Regressioni: test store IDX-04 e test MCP in
> `tests/test_tools.cpp`; build e suite complete passano.

**Verificato runtime:** questo punto non è dedotto solo dall'ispezione
statica. È stato riprodotto interrogando il server MCP in esecuzione e
confrontando i record del database persistito con lo stato reale dei
file su disco.

### Comportamento osservato (prima del fix)

Interrogando il server MCP con i tool che leggono l'indice a livello di
repository (`symbol_search`, `repository_search`, `dependency_graph`),
la chiamata esegue la gate-verification prevista da IDX-01: quando la
copertura non è `full_fresh`, `ensure_repo_indexed()` avvia una
scansione completa e poi rivalida la copertura. La scansione termina
con esito positivo — lo stato nel database riporta `status=full` e un
snapshot di copertura coerente (tutti i file indexati, nessuno stale) —
ma il calcolo di copertura immediatamente successivo alla scansione
ritorna di nuovo `index_stale`. L'handler dei tool di ricerca esce di
fronto al gate e restituisce un envelope privo di risultati: contiene
solo `repo_id`, `index_status` e `index_coverage`, senza `files`, senza
`symbols` e senza `callers`.

Il risultato è una loop invisibile: ogni query a livello di repository
riesegue una scansione completa, la scansione non migliora mai la
copertura, la query ritorna vuota. Nessun errore viene segnalato; il
tool sembra semplicemente non trovare nulla. Simmetricamente, i tool
per-file (`file_content`, `summary`) continuano a funzionare, perché
non passano dal gate di copertura repository: la loro disponibilità può
mascherare il problema.

### Dinamica verificata sul database (prima del fix)

Confronto record per record tra `last_indexed_at` nel DB e mtime su
disco per i file vivi non stale dell'indice del repository in esame:
11 file risultano con mtime **più recente** del proprio
`last_indexed_at`, pur avendo `content_hash` identico all'hash SHA-256
calcolato sui byte attuali su disco. In altri termini il contenuto di
quei file non è cambiato; è solo più vecchio del timestamp scritto
dall'ultima scansione che li ha indicati.

Il meccanismo che produce l'incoerenza è questo:

1.  La scansione completa è dichiaratamente incrementale (IDX-03):
    `needs_indexing()` confronta l'hash e i file il cui contenuto non è
    cambiato vengono saltati (`unchanged_skipped`). Un file saltato non
    riceve alcuna scrittura, quindi il suo `last_indexed_at` resta
    fermo alla scansione precedente.
2.  A fine scansione lo stato viene certificato `full` e la copertura
    rivalidata. `touched_records()` considera "toccato" — quindi non
    provabilmente fresco — ogni record vivo il cui mtime su disco è
    **maggiore** di `last_indexed_at`, senza controllare se l'hash è
    cambiato. Per i file saltati al punto 1 la condizione è vera per
    costruzione: un file scritto prima della scansione ha mtime
    successivo alla sua ultima indicizzazione.
3.  Anche un solo record "toccato" porta la copertura a `full_stale`.
    Il gate ritorna il risultato vuoto con `index_status=index_stale`,
    e lo stesso ciclo si ripresenta a ogni query successiva.

La freshness richiesta dal gate di rivalidazione non è una proprietà
che la scansione incrementale può stabilire: il gate pretende che ogni
record sia indicato a o dopo l'ultima scrittura del file, ma la scanning
skip deliberately quei record senza aggiornarne il timestamp. La
condizione non si auto-risolve mai, e i tool di ricerca repository-level
restano disabilitati finché un file touched esiste nell'indice.

### Conseguenze

-   I tool che dovrebbero essere i più preziosi per un agente — ricerca
    simboli, ricerca file, grafo delle dipendenze, call graph —
    restituiscono risultati vuoti su repository con indice pieno e
    coerente, senza segnalare alcun errore.
-   L'agente non può distinguere "nessuna corrispondenza" da "l'indice
    è completo ma il gate lo ritiene non attendibile": l'envelope vuoto
    ha la stessa forma di una ricerca senza hit.
-   Ogni query sprecata esegue una scansione completa del repository
    (walk più reconciliation) con costo ripetuto e mai conclusivo.
-   La disponibilità dei tool per-file maschera il malfunzionamento:
    l'indice sembra sano dall'esterno.
-   Il problema è silenzioso anche nei log: la scansione riporta
    esito ok, lo stato nel DB dichiara copertura `full`, eppure ogni
    query a livello repository fallisce il gate.

### Intervento suggerito (storico; sostituito dall'intervento sopra)

Rendere coerenti le due nozioni di freshness usate dal gate, scegliendo
una sola strada (non servono entrambe):

1.  **Freshness per contenuto, non per tempo.** In
    `touched_records()`, quando l'hash corrente su disco coincide con
    il `content_hash` memorizzato nel record, il record è fresco per
    contenuto e non va contato come "toccato": il confronto mtime ha
    senso solo come scorciatoia quando l'hash diverge. Il gate di
    copertura deve rispondere alla domanda "la conoscenza derivata
    corrisponde ai byte attuali?", non "il file è stato scritto dopo
    l'ultima scansione?".
2.  **Timestamp di verifica del contenuto.** In alternativa, la
    scansione completa — che già legge e confronta l'hash di ogni file
    visitato — deve aggiornare un marcatore di verifica (`last_indexed_at`
    o un nuovo `content_verified_at`) anche per i record saltati come
    invariati, così che la rivalidazione immediatamente successiva
    possa certificare `full_fresh` senza riparsare nulla.

In entrambi i casi aggiungere una guardia sul gate: quando una scansione
appena completata non produce copertura `full_fresh`, il tool deve
restituire un errore esplicito o un hint operativo (ad esempio
`index_status=index_stale_after_scan` con la lista dei record touched),
non un risultato vuoto indistinguibile da una ricerca senza hit. Un
fallimento del gate che si ripete a ogni chiamata è una condizione da
segnalare, non da reiterare.

### Test di regressione

-   Indicizzare un repository completo, toccare (mtime) alcuni file senza
    modificarne il contenuto — o equivalentemente simulare la situazione
    osservata: file con hash invariato e `last_indexed_at` anteriore al
    mtime — e verificare che una query repository-level ritorni i
    risultati attesi dopo una singola scansione, non un envelope vuoto.
-   Verificare che dopo `index_repository()` lo stato di copertura sia
    `full_fresh` senza alcuna ulteriore scrittura sui file: la scansione
    appena completata deve essere auto-evidente.
-   Verificare il caso opposto (regressione negativa): un file davvero
    modificato nel contenuto tra due scansioni non deve mai essere
    considerato fresco dal gate.
-   Assert sulla forma dell'envelope: quando il gate blocca la query, la
    risposta deve contenere un segnale distinguibile da "nessun
    risultato" (stato, hint, o lista dei record touched).

------------------------------------------------------------------------

# 3. Dependency graph e invalidazione

## DEP-01 --- Ordine errato nell'invalidazione degli header DONE

**Priorità originale: Critica — Risolto**

`CacheManager::invalidate()` ora raccoglie i dipendenti prima di toccare
la cache o il grafo. `handle_edit()` usa questa operazione prima di
reindicizzare l'header. Gli archi necessari alla propagazione non vengono
cancellati in anticipo; le relazioni del file modificato vengono
ricostruite durante l'indicizzazione dello snapshot aggiornato.

Il tool `edit` restituisce anche il numero e i percorsi dei file
invalidati. La verifica end-to-end in `tests/test_tools.cpp` modifica un
header incluso da più sorgenti e controlla che i dipendenti vengano
segnalati e poi reindicizzati dalla scansione.

------------------------------------------------------------------------

## DEP-02 --- Invalidazione transitive non ricorsiva DONE

**Priorità originale: Alta — Risolto**

La raccolta dei dipendenti ora attraversa il grafo inverso con una BFS e
un insieme `visited`, così le catene di include/import vengono percorse
senza ripetere nodi o bloccarsi in presenza di cicli. La ricerca copre
gli archi `include` e `import`, ma esclude le chiamate tra funzioni,
che non sono dipendenze di file da invalidare. Un limite di sicurezza
impedisce di accumulare un numero illimitato di dipendenti; la risposta
indica quando la raccolta è stata interrotta.

La regressione in `tests/test_store.cpp` verifica una catena a tre
livelli, import Python, esclusione delle chiamate e rispetto del limite.
La stessa suite verifica che una scansione successiva reindicizzi i file
marcati come obsoleti.

------------------------------------------------------------------------

## DEP-03 --- Modifiche esterne senza invalidazione dei dipendenti DONE

**Priorità originale: Alta — Risolta**

> **Risolto (2026-11-26).** L'invalidazione dei dipendenti è diventata una
> proprietà del flusso di reindicizzazione, non un compito degli handler. Il
> punto d'ingresso unico è `indexer::index_snapshot()`: l'unico punto che scrive
> la conoscenza derivata di un file ora decide anche se quella conoscenza è
> superata (confronto hash con il record live) e, se lo è, raccoglie i dipendenti
> transitivi PRIMA di qualsiasi cancellazione e li invalida (drop simboli,
> invalida summary, `stale = 1`) dentro la STESSA transazione che scrive il nuovo
> snapshot. `index_file()` delega a quel flusso, quindi è sicuro per costruzione
> in ogni call site: l'handler `edit` non chiama più `CacheManager::invalidate()`
> a mano, e i percorsi per-file (`index` mono-file, self-heal di `file_content`,
> `summary`, `code_analysis`) propagano come `edit`. `index_dependent_chain()`
> forza la propagazione anche a hash invariato (riconcilia una catena i cui
> dipendenti sono già stale). `index_repository()` aggiunge una passata di
> stabilizzazione bounded (`kMaxStabilizationPasses = 4`): reindicalizza i
> dipendenti che la sua own propagazione ha marcato stale prima di certificare
> la copertura, risolvendo il caso in cui il walk visita un includer prima
> dell'header che cambia. La raccolta transitiva è una sola implementazione
> condivisa (`cache_manager::collect_dependents`), usata da `invalidate()`,
> `index_snapshot()` e `has_dependents()` (la BFS duplicata in `indexer.cpp` è
> stata eliminata). Un snapshot invariato non propaga nulla (nessuna BFS, nessun
> reap: re-verificare byte identici non deve cestare conoscenza ancora valida).
> Regressioni: blocchi "external change propagates through index_file (DEP-03)",
> "mutual include cycle", "full scan stabilizes dependents visited out of order",
> "single-file change ignores call edges" in `tests/test_store.cpp`; blocco MCP
> DEP-03 in `tests/test_tools.cpp` (index mono-file, file_content, summary,
> full scan, symbol_search). Build e suite completa passano.

### Comportamento osservato (prima del fix)

Alcuni percorsi possono invocare direttamente `index_file()` quando
rilevano o ricevono contenuto aggiornato, senza passare dalla stessa
logica di invalidazione usata dal tool `edit`.

### Rischio

La correttezza della cache dipende dal percorso con cui la modifica
viene rilevata. Una modifica effettuata da un editor esterno, da Git o
da un altro processo può aggiornare il file ma lasciare obsoleti i dati
derivati dei dipendenti.

### Intervento applicato

Centralizzato il flusso di aggiornamento in una singola operazione ad
alto livello (`index_snapshot`) che gestisce: acquisizione dello
snapshot; confronto hash; raccolta dei dipendenti transitivi (collect
before delete); invalidazione; reindicizzazione; aggiornamento del
grafo; commit dello stato — tutto in un'unica transazione con rollback.
La logica di invalidazione non è più duplicata negli handler MCP: `edit`
usa lo stesso punto d'ingresso degli altri tool. La copertura espone ora
i record stale con un hint operativo (`index_coverage.hint`) quando una
reindicizzazione mono-file ne ha lasciati, così l'effetto è visibile e
non silenzioso.

------------------------------------------------------------------------

# 4. Database e transazioni

## DB-01 --- Errori SQLite non gestiti in modo robusto durante l'indicizzazione DONE

**Priorità: Alta**

### Comportamento osservato

`KnowledgeStore::execute()` registra gli errori e restituisce un
risultato, ma nel percorso di indicizzazione alcune operazioni vengono
eseguite senza controllare sistematicamente il valore restituito.

La transazione può comprendere: - `BEGIN`; - aggiornamento del record
file; - eliminazione dei vecchi simboli; - inserimento dei nuovi
simboli; - inserimento delle dipendenze; - `COMMIT`.

### Rischio

Se una query fallisce e l'errore non viene propagato: - il chiamante può
non sapere che l'indicizzazione è fallita; - può essere lasciato uno
stato incompleto; - il codice può proseguire come se l'operazione fosse
riuscita.

### Intervento suggerito

Introdurre una transazione RAII: - inizio automatico; - commit
esplicito; - rollback automatico in caso di errore o eccezione; -
propagazione dell'errore al livello superiore.

Ogni operazione necessaria alla consistenza deve essere verificata.

### Test di regressione

Forzare un errore SQLite durante l'inserimento dei simboli e verificare
che: - la transazione venga annullata; - il vecchio indice resti
coerente; - l'errore arrivi al chiamante; - non venga registrato uno
stato di successo.

### Risoluzione (DB-01)

Implementata `KnowledgeStore::Transaction`: inizio RAII, commit esplicito,
rollback automatico e savepoint per scope annidati. Le scritture necessarie
all'indicizzazione, alla riconciliazione, all'invalidazione della cache e al
salvataggio delle summary controllano gli esiti e propagano la causa al
chiamante; le scansioni fallite non certificano la copertura e registrano
`indexing_state.last_error`. L'hook deterministico `set_sql_fault()` consente
di provare gli errori SQLite senza dipendere da permessi o condizioni di gara.

Copertura: `run_db_transaction_tests()` (T-08a..T-08f, atomicità summary e
fault hook) verifica rollback, conservazione dell'indice precedente, errore
visibile e assenza di falsa copertura; `run_tools_tests()` verifica l'envelope
MCP di scansione fallita. Suite completa: `ALL TESTS PASSED`.

------------------------------------------------------------------------

## DB-02 --- Coerenza tra schema, vincoli e dati derivati

**Priorità: Da verificare**

Il modello dati contiene entità collegate: repository, file, simboli,
dipendenze e summary. La correttezza dipende dal fatto che aggiornamenti
e cancellazioni mantengano coerenti tutte queste relazioni.

### Verifiche da aggiungere

-   Vincoli `FOREIGN KEY` effettivamente attivi su ogni connessione.
-   Indici sulle colonne usate frequentemente nei join e nelle ricerche.
-   Comportamento delle cancellazioni: cascade, invalidazione o
    tombstone.
-   Unicità delle identità di file e simboli nel rispettivo repository.
-   Migrazioni dello schema e compatibilità con database già esistenti.

Questo punto richiede un audit specifico dello schema e delle migrazioni
prima di classificarlo come bug.

------------------------------------------------------------------------

# 5. Summary e memoria semantica

## SUM-01 --- Summary soltanto a livello di file DONE

**Priorità originale: Alta rispetto agli obiettivi del progetto — Risolta**

> **Risolto (2026-11-27).** Introdotta la granularità per simbolo con una tabella dedicata, `symbol_summaries`, speculare a `summaries` nel modello di validità. Identità di una claim: `(file_id, symbol_key, symbol_type)` dove `symbol_key` è la nuova colonna `symbols.qualified_name` (separatore `::` per C++/CUDA, `.` per Python, come nei parser; `symbol_id` AUTOINCREMENT non è mai usato come identità, perché viene ricreato a ogni reindicizzazione). Freschezza: la nuova colonna `symbols.body_hash` è l'hash SHA-256 della slice `start_line..end_line` dello **stesso snapshot** da cui i simboli sono estratti (IDX-03), quindi il riassunto di una funzione è vincolato ai byte di quella funzione, non del file: una modifica confinata a `alpha()` non tocca il riassunto di `beta()` nello stesso file. Validità doppia, come per le summary di file (`is_valid` **e** hash live del corpo), con stati distinti e comunicati: `ok`, `no_summary`, `stale_symbol_body` (con le righe live del simbolo per rigenerarlo), `stale_file_index`, `ambiguous_symbol` (mai indovinato: risponde `candidates[]`), `symbol_not_indexed`, `file_not_indexed`. L'UNIQUE composito `(file_id, symbol_key, symbol_type, body_hash)` con ON CONFLICT DO UPDATE rende la scrittura idempotente per versione: reindicizzazione di contenuto invariato non duplica e non invalida nulla; un rollback del contenuto **resuscita** il riassunto della versione ripristinata alla prima reindicizzazione (revival hash-driven speculare alla reinvalidazione per hash a livello file). Invalidazione via il flusso unico DEP-03: `index_snapshot()` invalida i symbol summaries di questo file e il reap condiviso (`cache_manager::reap_dependent`) invalida quelli dei dipendenti transitivi; `reconcile_deleted_files()` (IDX-02) invalida quelli dei tombstone. DB-01: la scrittura passa da una transazione (`Transaction tx`), un fallimento riporta `stored:false` con `status` e motivo, mai un falso `stored:true`. Nuovo tool MCP `symbol_summary` (lettura/scrittura/inventario per file/lista repo-wide attraverso il gate di copertura IDX-01) con provenienza `model_version`/`prompt_version` (copre anche una parte di SUM-04: colonne `model_version`, `prompt_version`, `verification_state`, `created_at` su ogni riga). Migrazione: un DB pre-SUM-01 viene aperto in posto — `PRAGMA table_info` aggiunge le colonne e crea la tabella; `qualified_name` è backfillato con il separatore del linguaggio, `body_hash` **no** (la validità resta hash-driven: un body non memorizzato non è mai assunto valido; l'inventario lo marca `body_hash_verified:false` finché il file non è reindicizzato). Regressioni: `tests/test_symbol_summaries.cpp` (T-06 e oltre: summaries indipendenti per simboli dello stesso file, modifica confinata che preserva la sorella, rollback che resuscita, reindicizzazione invariata che non invalida nulla, ambiguità con candidati, simbolo cancellato, catena header→includer con revival e reap esplicito, tombstone, hash mai assunto, inventario per-file e repo-wide, rollback DB-01 di una scrittura e di una reindicizzazione, migrazione pre-SUM-01) più il blocco `symbol_summary` in `tests/test_tools.cpp` (round-trip MCP qualificato, ambiguità in lettura e scrittura, stati onesti, confine path, limite/offset, gate di copertura). Build, suite completa e `ctest` passano.

### Comportamento osservato (prima del fix)

La tabella `summaries` associa la summary a `file_id` e `content_hash`.
Il flusso di scrittura invalida la summary attiva del file e ne
inserisce una nuova.

Non risulta implementata una persistenza equivalente a livello di
singolo simbolo/funzione.

### Limite rispetto alla visione di AI-Tools

L'obiettivo è permettere all'agente di chiedere informazioni su una
funzione senza dover leggere ogni volta il suo intero corpo.

Una summary per file non è abbastanza granulare: - un file può contenere
molte funzioni; - una modifica a una funzione può rendere obsoleta la
summary dell'intero file; - l'agente può dover leggere comunque molto
codice per ottenere un'informazione circoscritta.

### Intervento suggerito

Introdurre summary per simbolo, con: - identità del simbolo; - hash del
corpo o della regione rilevante; - testo della summary; - versione del
modello; - versione del prompt; - timestamp; - stato di validità; -
provenienza e stato di verifica.

La summary del file può restare come livello aggregato.

### Intervento applicato

Tutti gli elementi elencati sono implementati: identità
(`file_id, symbol_key=qualified_name, symbol_type`), hash del corpo
(`symbols.body_hash`, derivato dallo stesso snapshot dei simboli),
testo, `model_version`, `prompt_version`, `created_at`, `is_valid` +
`invalidated_at`, `verification_state`. La summary di file resta il
livello aggregato; la lettura per simbolo non richiede mai di rileggere
il corpo quando il riassunto è valido, e quando non lo è lo stato lo
dichiara con l'azione di recupero (righe live da rileggere).

------------------------------------------------------------------------

## SUM-02 --- Repository summary non legata alla versione dei contenuti

**Priorità: Media**

### Comportamento osservato

La repository summary esaminata usa `repo_id` come valore di
`content_hash` e il recupero verifica lo stesso identificatore.

### Rischio

La summary generale può rimanere valida anche quando cambiano file,
simboli o dipendenze che ne modificano il contenuto semantico.

### Intervento suggerito

Associare la repository summary a una versione della conoscenza del
repository, per esempio: - generazione dell'indice; - revision ID; -
hash aggregato dei contenuti rilevanti; - versione del grafo.

Invalidare o rigenerare la summary quando cambiano i dati da cui
dipende.

> **Risolto (2026-11-28).** Le righe repository-level (`file_id=0`) sono
> ancorate a `knowledge_revision`, SHA-256 deterministico dei record file
> live (`path`, `content_hash`) ordinati, mai a `repo_id`. La revisione è
> misurata a ogni lettura/scrittura; un repository senza record live non ha
> revisione e non accetta summary. Le modifiche ai contenuti e i tombstone
> cambiano l'anchor; una claim superseduta risponde
> `stale_repository_knowledge` con anchor salvato e revisione corrente, senza
> restituire testo. Se il contenuto torna a una revisione già riassunta, la
> claim corrispondente rivive. Le letture non forzano una scansione: riportano
> `index_coverage` separatamente, così la corrispondenza summary↔indice non è
> confusa con indice↔filesystem. I dati legacy con `content_hash=repo_id` non
> sono backfillati né considerati validi: restano storia stale finché una
> summary viene rigenerata. Verifiche: `tests/test_repo_summary.cpp`, il blocco
> MCP SUM-02 in `tests/test_tools.cpp` e fault injection DB-01 in
> `tests/test_db_transactions.cpp`.

------------------------------------------------------------------------

## SUM-03 --- La generazione della summary è responsabilità dell'agente esterno

**Priorità: Informativa / scelta architetturale**

### Comportamento osservato

Il server espone operazioni per recuperare e scrivere summary. Il testo
della summary viene fornito dal client MCP: è quindi l'agente esterno a
leggere il codice e a produrre il contenuto semantico.

### Valutazione

Non è necessariamente un difetto. Mantiene AI-Tools indipendente dal
provider LLM e consente di usare modelli locali o remoti.

È però importante che il protocollo renda chiaro: - quando una summary
manca; - quando è obsoleta; - quale sorgente deve essere letta; - come
salvare la nuova summary; - quale versione del modello/prompt l'ha
generata.

Non introdurre una dipendenza obbligatoria da un provider specifico solo
per automatizzare la generazione.

------------------------------------------------------------------------

## SUM-04 --- Mancanza di provenienza e livello di affidabilità delle summary

**Priorità: Media, miglioramento progettuale**

> **Completato (2026-11-28; SUM-01 aveva già coperto il livello simbolo).** Le righe
> `symbol_summaries` portano già `model_version`, `prompt_version`,
> `hash esatto` (`body_hash` del contenuto analizzato), `created_at`,
> `verification_state` (`unverified` alla scrittura) e la coppia di stati
> `is_valid`/hash live: un'agente legge da una summary per simbolo se è
> aggiornata, obsoleta o mai verificata, e lo stato `stale_symbol_body`
> include le righe live da rileggere (recupero del sorgente previsto).
> Anche le summary di **file** e **repository** in `summaries` portano ora
> `model_version`, `prompt_version`, `verification_state` e `created_at`.
> Il tool `summary` accetta/riporta la provenienza e le letture espongono
> anchor, stato e timestamp; una claim non verificata resta esplicitamente
> `unverified`. La migrazione aggiunge le colonne mancanti senza inventare
> provenienza per le righe storiche. Regressioni in `tests/test_repo_summary.cpp`
> e nel blocco MCP di `tests/test_tools.cpp`.

Una summary generata da un LLM è una descrizione derivata, non una fonte
di verità equivalente al codice.

### Intervento suggerito

Memorizzare almeno: - modello e versione; - prompt/versione del
formato; - hash esatto del contenuto analizzato; - timestamp; -
eventuale validazione; - stato `valid`, `stale`, `unverified` o
equivalente.

L'agente deve poter distinguere una summary aggiornata da una summary
non verificata o obsoleta. In caso di dubbio deve poter recuperare il
sorgente.

------------------------------------------------------------------------

# 6. Tool MCP e consumo del context window

## MCP-01 --- Parametri dichiarati ma non applicati

**Priorità: Media**

### Comportamento osservato

Alcuni JSON Schema dei tool dichiarano parametri come `symbol_type`, ma
gli handler esaminati non li utilizzano effettivamente nelle query.

### Conseguenza

L'agente può inviare un filtro credendo che venga applicato, mentre il
server restituisce risultati non filtrati.

### Intervento suggerito

Per ogni tool: 1. confrontare JSON Schema e parametri letti
dall'handler; 2. implementare ogni parametro dichiarato oppure
rimuoverlo dallo schema; 3. aggiungere test per ogni filtro; 4.
verificare che i valori non supportati producano un errore esplicito.

### Risoluzione (MCP-01)

I JSON Schema pubblicati da `tools/list` sono ora la fonte di verità per la
validazione; una tabella separata dichiara gli argomenti letti dagli handler e i
test confrontano le due liste per tutti gli 11 tool. Un argomento sconosciuto o
dichiarato senza handler viene rifiutato come errore del tool, prima della
risoluzione del repository; tipi ed enum errati sono nominati esplicitamente.
I filtri `symbol_type`, `scope`, `file_type`, `analysis_type` e `depth` sono
applicati nei percorsi single-repository e cross-repository o inversi cui si
riferiscono. `path` è dichiarato come routing comune per la root del repository;
`repo_id` resta obbligatorio dove lo schema o il modello di sicurezza lo richiede.

Regressioni in `tests/test_tools.cpp`: guardia schema-handler, nome sconosciuto,
tipo errato, enum fuori dominio, filtri per tipo/file type, ricerca
cross-repository, modalità di `code_analysis`, reverse BFS e `depth` non
applicato al call graph.

------------------------------------------------------------------------

## MCP-02 --- Descrizione dei tool non sempre coerente con il comportamento

**Priorità: Media**

### Comportamento osservato

Alcuni tool sono descritti come capaci di accettare pattern o ricerche
flessibili, mentre il percorso di recupero dei dettagli utilizza un
confronto esatto sul nome del simbolo.

### Conseguenza

Gli agenti scelgono i tool sulla base delle descrizioni. Una discrepanza
può produrre chiamate inappropriate e risultati vuoti o inattesi.

### Intervento suggerito

Allineare: - nome del tool; - descrizione in linguaggio naturale; - JSON
Schema; - comportamento dell'handler; - test.

Distinguere chiaramente ricerca per pattern, ricerca esatta e recupero
tramite ID stabile.

### Risoluzione (MCP-02)

`symbol_search` implementa e dichiara l'ordine `qualified_name` esatto, nome bare
esatto, quindi substring; restituisce solo la tier più forte per repository e
riporta `match_mode`. Un match substring è esplicitamente approssimativo e
include un hint; il qualified name compare nell'output quando differisce dal
nome bare. Le descrizioni di `repository_search`, `dependency_graph` e
`code_analysis`, i JSON Schema e `docs/05-tools.md` sono stati riallineati al
comportamento. Il call graph resta name-based e la descrizione dichiara che non
risolve overload semanticamente (PAR-02). *(Aggiornato poi dallo step sintattico
PAR-02 del 2026-12-01: la formulazione attuale del call graph è quella di PAR-02.)*

------------------------------------------------------------------------

## MCP-03 --- `file_content` restituisce il file intero per default DONE

**Priorità originale: Media rispetto all'obiettivo di ridurre i token — Risolta**

> **Risolto (2026-11-30).** `file_content` ristrutturato a consumo progressivo:
> l'omissione di `mode` e di range ora restituisce la modalità `outline` (DEFAULT economico:
> metadati, simboli con identità MCP-04 e range, `body_hash`, stato dei riassunti per simbolo
> `symbol_summary_states` e `summary_status`, con `content_omitted: true` e 0 token di sorgente).
> I livelli espliciti dichiarati nell'enum sono: `outline`, `metadata` (solo dimensioni/hash/status),
> `signature` (identità + firma dichiarata per simbolo, nessun corpo), `summary` (include testo
> riassunti file e simboli), `source` (testo del file o dell'intervallo richiesto) e `full` (tutto
> contemporaneamente, opt-in). La regola di selezione (`resolve_read_mode()`, condivisa) garantisce
> retrocompatibilità: una chiamata con `start_line`/`end_line` senza `mode` implica `source`
> (`decided_by: "line_range"`). Output protetto da cap onesto `AI_TOOLS_FILE_CONTENT_MAX_BYTES`
> (default 262144 byte; disabilitabile con 0): in caso di troncamento espone `content_truncated: true`,
> `content_bytes_total`, `content_bytes_returned` e un hint con la riga di resume (`start_line=N`).
> Paginazione `limit`/`offset` uniforme su `symbols` e `symbol_summary_states` (`<arr>_total/_returned/_truncated/_next_offset`).
> Test: `tests/test_tools.cpp` ("file_content inspect with MCP-03 retrieval modes", matrice dei livelli,
> troncamento configurabile con riga di resume, paginazione); TEST-01: T-23, T-24.

### Comportamento osservato (prima del fix)

Se non vengono forniti `start_line` ed `end_line`, il tool può
restituire l'intero file. La presenza di una summary non impedisce
necessariamente la restituzione del sorgente completo.

### Conseguenza

L'agente può consumare molte più informazioni del necessario, anche
quando gli basterebbero firma o summary.

### Intervento suggerito

Offrire modalità esplicite e distinte: - `metadata`; - `signature`; -
`summary`; - `source` di un simbolo o intervallo; - `full` per il file
completo.

La modalità predefinita dovrebbe essere quella meno costosa e più
circoscritta, purché non nasconda informazioni necessarie.

### Intervento applicato

Implementato il resolver uniforme `resolve_read_mode()`, lo schema con enum delle 6 modalità,
la separazione tra payload di metadati/identità (`outline`) e testo del codice (`source`/`full`),
il troncamento con contatori onesti e ripresa garantita via riga, e la paginazione uniforme per gli inventari.

------------------------------------------------------------------------

## MCP-04 --- Identità e riferimenti ai simboli da rendere stabili DONE

**Priorità originale: Media, miglioramento progettuale — Risolta**

> **Risolto (2026-11-30).** Stabilita l'identità del simbolo come **chiave composta**
> `file_path + qualified_name + symbol_type`, senza ricorrere a ID surrogati fragili alle
> reindicizzazioni. La versione dell'identità è vincolata al `body_hash` (SHA-256 del corpo live estratto
> dal parser, IDX-03). Aggiunto il **nuovo 12° tool `symbol_source`**: permette la lettura chirurgica del corpo
> (`mode: "source"`, default) o dei metadati/firma (`mode: "metadata"`) di **esattamente un simbolo**.
> Garanzie di freschezza: verifica per hash (IDX-04) da un solo buffer in memoria (IDX-03), mai per timestamp;
> un indice non aggiornato risponde `stale_file_index` senza consegnare corpi indovinati; l'ambiguità su nomi bare
> rifiuta sempre l'ipotesi e restituisce l'elenco `candidates[]` qualificati; separati gli stati vuoti
> `symbol_not_indexed` (con `available_symbols[]`), `file_not_indexed`, `file_unindexable` e `read_failed`.
> `symbol_search` dichiara nelle descrizioni e nei docs che la grafia `qualified_name` mostrata è l'argomento
> `symbol` esatto da usare in `symbol_summary` e `symbol_source`. Self-healing per-file integrato con report
> di invalidazione dipendenti (DEP-03).
> Test: engine `read_symbol_source` in `tests/test_store.cpp` (match qualificato, candidati su ambiguità,
> stati vuoti, staleness by hash, righe legacy pre-SUM-01 con hash misurato `body_hash_verified:false`,
> esclusione tombstone); layer MCP in `tests/test_tools.cpp` (risoluzione qualificata, default `source`,
> ambiguità con candidati, modalità `metadata`, boundary, cap troncamento); TEST-01: T-25, T-26, T-27.

### Comportamento osservato (prima del fix)

Per sostenere summary per funzione e recupero preciso, è opportuno che i
tool possano riferirsi a un simbolo in modo non ambiguo.

Un semplice nome non basta in presenza di: - overload; - metodi omonimi
in classi diverse; - namespace; - template; - funzioni anonime o locali.

### Intervento suggerito

Introdurre un ID del simbolo o una chiave composta stabile, accompagnata
da qualified name e firma.

### Intervento applicato

Adottata la chiave composta `file_path + qualified_name + symbol_type` versionata da `body_hash`
in tutti i tool per-simbolo (`symbol_summary`, `file_content outline`, `symbol_source`). Creato il
12° tool `symbol_source` per la lettura del corpo singolo a costo token minimo con verifica hash rigida.

------------------------------------------------------------------------

# 7. Parser e call graph

## PAR-01 --- Fallback regex non raggiungibile per estensioni non riconosciute

**Priorità: Media**

> **Risolto (2026-12-01).** La causa del rilievo era una doppia definizione di
> "estensione indexabile": `parser::get_language_from_extension()` e un elenco
> `supported_source_extensions()` tenuto in `indexer.cpp`, usati separatamente
> dal dispatch del parser e dal walk/dai gate dell'indicizzatore. L'elenco
> dell'indexer escludeva ogni estensione che il parser riportava a `unknown`,
> incluso ogni file che il ramo `default` di `parse_file()` sapeva già estrarre
> col fallback regex: il fallback esisteva ed era esercitato solo dalla chiamata
> diretta di `parse_file` nei test.
>
> Correzione (approccio ibrido, come suggerito): il vocabolario estensione→linguaggio
> è ora **unico** in `parser::get_language_from_extension`, con tre livelli distinti:
> (1) grammar tree-sitter (`c|cpp|cuda|python`); (2) `regex` — livello dichiarato in
> `parser::regex_source_extensions()` (`.js .jsx .ts .tsx .java .go .rb .rs`), gli
> unici linguaggi che raggiungono il fallback regex; (3) `unknown` — nessun parser
> possiede il file (testo, dati, binari, linguaggio sorgente fuori lista), escluso
> dall'indice con `skipped_language` prima ancora della lettura da disco.
> `indexer::indexable_extension()` delega ora a quella tabella e l'elenco duplicato
> è stato rimosso; i gate di `index_snapshot()`/`index_file()` scattano su `unknown`,
> non più su "nessuna grammar". `fill_basic_metadata` deriva `file_type` (source/header/
> cuda/other) dalla stessa tabella; il fallback regex non estrae simboli su snapshot
> binari (coerente con i rami tree-sitter); le dipendenze regex sono registrate con
> `dep_type = 'import'`. Documentazione README/docs allineata al comportamento reale
> (inclusa la correzione della frase "Graceful fallback se tree-sitter fallisce →
> regex", che non corrisponde al comportamento: un fallimento tree-sitter produce solo
> metadati base, senza ri-estrazione regex — scelta di mantenere il comportamento e
> correggere la doc, non l'inverso). Coperto da nuove regressioni in
> `tests/test_parsers.cpp` (vocabolario, estrazione, end-to-end `index_file`) e
> `tests/test_store.cpp` (walk `index_repository` + `repo_coverage` + gate single-file
> su un repo con `.js`/`.go`/`.ts` e `.md`/`.json`, incluso il refresh di un file
> fallback aggiunto fuori dal server). Suite completa verde.

### Comportamento osservato (prima del fix)

Il README descrive un fallback regex per altri linguaggi. Tuttavia, il
riconoscimento dell'estensione restituisce `unknown` per i linguaggi non
supportati e il flusso ordinario di `index_file()` può interrompersi
prima di raggiungere il fallback.

### Conseguenza (prima del fix)

La copertura effettiva dei linguaggi può essere inferiore a quella
suggerita dalla documentazione.

### Intervento suggerito

-   Definire esplicitamente i linguaggi supportati.
-   Separare parser Tree-sitter, fallback regex e linguaggi sconosciuti.
-   Aggiungere test per ogni estensione dichiarata.
-   Aggiornare il README in base al comportamento effettivo.

------------------------------------------------------------------------

## PAR-02 --- Call graph non semanticamente risolto

**Priorità: Media**

> **Risolto (2026-12-02) — risoluzione statica leggera, senza dipendenze nuove.**
> L'indexer persiste fatti single-file (callee scritto, receiver/kind, riga, arità,
> tipi dichiarati, alias e basi dichiarate); `call_resolver` li risolve a query time solo
> contro simboli live. Nessuna risoluzione cross-file persistita: DEP-03 resta invariato.
> C/C++/CUDA possono risolvere `this`, receiver dichiarati, identità qualificate e basi
> dichiarate con BFS limitata. Una sola candidata può risolvere; più candidate producono
> identità in `candidates[]`, mai una scelta. L'arità può restringere (`narrowed_arity`)
> ma non seleziona per tipo argomento.
> L'API MCP mantiene gli array `callers`/`callees` e aggiunge `resolution`, `match_mode`,
> `ambiguous`, `candidates`, `unresolved_reasons`, `limitation`; `include_edges=true`
> aggiunge i fatti strutturati per edge. `symbol_search` mantiene `callers` e aggiunge
> `caller_edges` con tier e stato per ogni edge.
> Limiti dichiarati: niente overload per tipo argomento, deduzione `auto`/typedef/template,
> function pointer, receiver calcolati o dispatch oltre basi dichiarate; Python/regex
> spelling-only; niente call graph transitivo. Clang e `compile_commands.json` restano
> opzionali e fuori scope.
> Copertura: `test_call_graph_quality.cpp`, `test_store.cpp`, `test_tools.cpp`.

### Comportamento osservato

L'estrazione delle chiamate tramite Tree-sitter individua le call
expression, ma non dispone necessariamente delle informazioni di tipo
necessarie per risolvere il destinatario reale.

### Esempio

``` cpp
objectA.execute();
objectB.execute();
```

Le due chiamate possono essere registrate con lo stesso nome `execute`,
anche se i metodi appartengono a tipi differenti.

### Limiti da considerare

-   overload;
-   metodi omonimi;
-   namespace;
-   dispatch virtuale;
-   function pointer;
-   function object/lambda;
-   template;
-   chiamate indirette.

### Intervento suggerito

Mantenere Tree-sitter per l'estrazione sintattica e introdurre
gradualmente: - qualified names; - scope e class scope; - signature
hash; - informazioni sul receiver; - risoluzione opzionale basata su
`compile_commands.json` e Clang.

Non presentare il grafo corrente come call graph semanticamente
completo.

### Intervento applicato

La risoluzione dichiarata e i tier sono implementati e misurati. Il grafo non
viene presentato come semanticamente completo; i limiti non implementati sono
restituiti nell'envelope e restano documentati nei tool e nel README.

------------------------------------------------------------------------

## PAR-03 --- Query `LIKE` potenzialmente ambigue

**Priorità: Media**

### Comportamento osservato

Alcune query del grafo usano confronti `LIKE` con wildcard per
individuare i simboli chiamati.

### Rischio

Il matching può includere simboli omonimi o corrispondenze parziali non
desiderate.

### Intervento suggerito

Usare, quando possibile: - ID del simbolo; - qualified name; - firma
normalizzata; - tipo di relazione esplicito.

Se il matching approssimativo resta necessario, il risultato dovrebbe
indicare il livello di confidenza e non essere confuso con una
risoluzione certa.

### Intervento applicato (2026-12-02)

Rimosso il predicato misto `col = ? OR col LIKE ?` dal call graph. I tier sono
separati e short-circuit (`exact_call_site_spelling`, `qualified_identity`,
`bare_exact`, `declaration_resolved`, `base_declared`, `by_tail`, `substring`);
`substring` è ultimo, nominato in `match_mode` e accompagnato da hint. La query
bare non entra nel tier di identità qualificata e non può fermarsi su un solo
edge bare nascondendo gli altri caller esatti. Il fixture misura `execute`:
legacy `TP=5 FP=1 FN=0` (precisione 0,8333, recall 1,0); finale `TP=5 FP=0 FN=0`
(precisione/recall 1,0).

------------------------------------------------------------------------

# 8. Filesystem e indicizzazione incrementale

## FS-01 --- Scansione del filesystem ancora necessaria a ogni controllo

**Priorità: Media / dipendente dalla dimensione dei repository**

### Comportamento osservato

L'indicizzazione evita di riparsare i file invariati, ma
`index_repository()` deve comunque attraversare i percorsi e verificare
i file.

### Distinzione importante

Il sistema è incrementale nel parsing e nell'aggiornamento dei record,
ma non necessariamente nella scoperta delle modifiche.

### Intervento suggerito

Per repository molto grandi valutare: - filesystem watcher; - registro
delle modifiche; - controllo incrementale per directory; - scansione
completa periodica come riconciliazione; - fallback alla scansione
quando il watcher perde eventi.

Non introdurre watcher prima di avere misurato il costo reale della
scansione.

------------------------------------------------------------------------

## FS-02 --- Esclusioni directory e `.gitignore`

**Priorità: Media**

### Comportamento osservato

Il codice esclude alcune directory note, ma non risulta equivalente a
una gestione completa delle regole `.gitignore`. Inoltre, escludere file
dopo averli raggiunti non evita necessariamente di attraversare
directory generate o molto grandi.

### Intervento suggerito

-   Integrare una libreria o un parser affidabile per le regole ignore.
-   Applicare le esclusioni durante la traversata delle directory.
-   Consentire configurazioni per repository.
-   Documentare le differenze tra esclusioni predefinite e `.gitignore`.

------------------------------------------------------------------------

# 9. Sicurezza

## SEC-01 --- `execute` non è un sandbox

**Priorità: Alta se il server è usato con agenti non fidati o autonomi**

> **Risolto (2026-11-29) — nel modello "esecuzione bounded", non "isolata".**
> `std::system` è stato sostituito da un wrapper interno `process_runner`
> (`src/utils/process_runner.{h,cpp}`): `fork` + `execv("/bin/sh", {sh, -c, cmd})`
> con le guardie applicate nel figlio prima di `exec`. Scelta di scope esplicita:
> timeout, limiti di risorsa e cap di output vengono applicati; l'isolamento OS
> (seccomp/namespaces/bubblewrap, restrizioni filesystem/rete) è deliberatamente
> escluso e dichiarato nella documentazione. Questo contiene le conseguenze "consumare
> risorse senza limiti" e "processo che sopravvive alla richiesta" elencate sotto,
> ma NON rende `execute` una sandbox: la risposta del tool ora lo dichiara in un
> campo `isolation` esplicito.

**Intervento applicato**

- `process_runner::run_shell(command, options)` è ora l'unica via di esecuzione;
  `execute_shell`, `shell_quote` e `make_temp_file` sono rimossi dal layer tool
  (la cattura avviene su fd privati creati con `mkstemp`+unlink, non su path
  quoted passate a una shell).
- Working directory: `chdir` nel figlio — il confine resta la root del repo
  (`repo_id` obbligatorio).
- **Timeout wall-clock** con watchdog: `waitpid(WNOHANG)` periodico fino al
  deadline; scaduto, `kill(-pgid, SIGKILL)` — il comando e i suoi discendenti
  muoiono, nessun orfano sopravvive alla richiesta. stdin è `/dev/null`: un
  comando non può bloccare il tool chiedendo input.
- **Limiti di risorsa** (`setrlimit`, mai più larghi dell'hard limit esistente):
  `RLIMIT_NOFILE` attivo di default (4096); `RLIMIT_AS` / `RLIMIT_CPU` /
  `RLIMIT_FSIZE` opt-in via ambiente (`RLIMIT_AS` romperebbe build pesanti
  legittime, quindi non è di default).
- **Cap di output**: stdout/stderr limitati a un numero di byte dichiarato, con
  la dimensione reale sempre riportata (`*_bytes_total`) e flag `*_truncated`.
  Un producer impazzito non può far esplodere l'envelope MCP.
- **Limiti solo dall'ambiente**: gli argomenti MCP non possono impostarli;
  l'unico argomento accettato è `timeout_ms`, che può solo abbassare il bound
  dell'operatore o estenderlo entro un cap duro (100..600000 ms, clamped). Un
  agente non può indebolire la guardia a cui è soggetto.
- **Kill switch**: `AI_TOOLS_ALLOW_EXECUTE=0|false|off|no` disabilita il tool con
  un rifiuto esplicito e distinguibile.
- Variabili d'ambiente: `AI_TOOLS_EXECUTE_TIMEOUT_MS` (default 120000),
  `AI_TOOLS_EXECUTE_MAX_OUTPUT_BYTES` (262144), `AI_TOOLS_EXECUTE_MAX_OPEN_FILES`
  (4096), `AI_TOOLS_EXECUTE_MAX_MEMORY_MB` / `_MAX_CPU_SECONDS` / `_MAX_FILE_MB`
  (off), `AI_TOOLS_ALLOW_EXECUTE`.

**Verifica**: regressioni in `tests/test_tools.cpp` (kill switch, clamp di
`timeout_ms`, timeout senza processi orfani dopo la chiamata, cap con truncation
onesta); via server reale: `AI_TOOLS_ALLOW_EXECUTE=0` rifiuta il tool,
`AI_TOOLS_EXECUTE_MAX_MEMORY_MB=128` produce `MemoryError` nel comando test,
`AI_TOOLS_EXECUTE_MAX_FILE_MB=1` limita le scritture, `cmake --build` + suite
restano verdi con i default. Resta escluso e documentato: nessun isolamento
filesystem/rete, nessun allowlist o conferma per comando.

### Comportamento osservato (prima del fix)

Il tool esegue comandi tramite `std::system()` dopo aver cambiato
directory nel repository.

### Problema

Il cambio di directory non limita i permessi del processo. Il comando
può potenzialmente: - leggere file esterni al repository; - modificare
file esterni; - accedere alla rete; - terminare o interferire con altri
processi; - consumare risorse senza limiti.

(Le ultime due conseguenze — consumo senza limiti e output senza limiti, più il
processo che sopravvive alla richiesta — sono ora contenute da timeout, rlimit e
cap con process-group kill. Le prime tre — lettura/scrittura di file esterni,
rete, altri processi — restano possibili per scelta di scope: `execute` non è
una sandbox, e il tool ora lo dichiara nel campo `isolation` di ogni risposta,
nel README e in `docs/05-tools.md` §7.)

### Intervento suggerito (storico; applicato in parte)

In base al modello di minaccia: - non eseguire comandi non fidati; -
richiedere conferma esplicita per operazioni sensibili; - impostare
timeout e limiti di output; - applicare limiti di risorse; - isolare il
processo tramite strumenti OS appropriati; - limitare filesystem e rete
quando necessario.

La documentazione deve dichiarare chiaramente che `execute` esegue
comandi con i permessi del processo che ospita AI-Tools, salvo
isolamento aggiuntivo.

(Applicati: timeout, limiti di risorse, limiti di output, kill switch per "non
eseguire comandi non fidati", e la dichiarazione documentale — quest'ultima ora
soddisfatta alla lettera. Escluso deliberatamente e dichiarato: isolamento OS,
restrizioni filesystem/rete, conferma interattiva per operazione.)

------------------------------------------------------------------------

## SEC-02 --- Interpretazione dell'exit status

**Priorità: Bassa/Media**

> **Risolto (2026-11-29).** Il wait status è classificato, non dedotto. Il nuovo
> `process_runner::run_shell` esamina l'esito di `waitpid` con `WIFSIGNALED` /
> `WIFEXITED`, e la distinzione completa richiesta è ora nell'envelope MCP:
>
> | Condizione | `termination` | Campi |
> |---|---|---|
> | errore di avvio (fork/exec/chdir falliti) | `spawn_failed` | `errno`, `errno_message`, `hint` |
> | terminazione normale | `exited` | `exit_code` (`WEXITSTATUS`, letto solo qui) |
> | terminazione tramite segnale | `signaled` | `signal`, `signal_name` (`WTERMSIG` + nome) |
> | timeout | `timed_out` | `signal`/`signal_name` (SIGKILL del watchdog), `hint` |
>
> L'errno di una `exec` fallita arriva al parent attraverso una pipe di
> handshake `FD_CLOEXEC`: la chiusura implicita dell'estremità di scrittura da
> parte dell'`exec` riuscita è il segnale di successo (il parent legge EOF);
> una `exec`/`chdir` fallita ci scrive l'errno prima di `_exit(127)` (il parent
> legge un int). Il fallimento della spawn non è più dedotto da un exit code.
> Se `waitpid` non osserva nulla, la risposta è onesta (`spawn_failed` con
> motivo), mai uno status derivato da un `int` non inizializzato.
>
> **Verifica**: regressioni in `tests/test_tools.cpp` — `kill -TERM $$` →
> `signaled` con `SIGTERM` (15) e `exit_code: null` (prima `WEXITSTATUS` su uno
> status signaled produceva un exit code inventato); `sleep` oltre il bound →
> `timed_out` con SIGKILL; shell inesistente via la seam di test
> `set_shell_path_for_tests` (stesso ruolo deterministico di `set_sql_fault` di
> DB-01) → `spawn_failed` con `errno == ENOENT`. Coperte anche dal tool reale
> via JSON-RPC (signal, timeout, exit≠0) nel smoke-test MCP.

### Comportamento osservato (prima del fix)

Il codice esaminato usa `WEXITSTATUS(rc)` dopo aver controllato soltanto
il caso `rc == -1`.

### Problema (prima del fix)

`WEXITSTATUS` deve essere utilizzato dopo aver verificato
`WIFEXITED(rc)`. Un processo può terminare anche a causa di un segnale.

### Intervento suggerito (applicato)

Distinguere: - errore di avvio; - terminazione normale e relativo exit
code; - terminazione tramite segnale; - eventuale timeout.

Restituire queste condizioni in modo esplicito al client MCP.

------------------------------------------------------------------------

# 10. Testing e qualità

## TEST-01 --- Test mancanti sui percorsi di regressione critici

**Priorità: Alta**

La suite esaminata copre diverse funzionalità, ma non intercetta tutti i
problemi individuati.

### Test da aggiungere

| ID   | Test | Priorità |
|------|------|----------|
| T-01 | Indicizzazione di un singolo file seguita da ricerca globale | Critica |
| T-02 | Modifica di header tramite tool `edit` e invalidazione dipendenti | Critica |
| T-03 | Modifica esterna di header e invalidazione dipendenti | Critica |
| T-04 | Eliminazione di un file e rimozione dei suoi simboli | Critica |
| T-05 | Catena di dipendenze a tre o più livelli | Alta |
| T-06 | Due summary distinte per due funzioni dello stesso file (DONE: `run_symbol_summary_tests`, SUM-01) | Alta |
| T-07 | Repository summary dopo modifica dei sorgenti (DONE: `run_repo_summary_tests`, SUM-02 MCP e revival per revisione) | Alta |
| T-08 | Errore SQLite durante una transazione (DONE: `run_db_transaction_tests`) | Alta |
| T-09 | Overload e metodi omonimi: arity narrowing dichiarato, stessa arità ambigua, receiver distinti e query exact site (DONE: `run_call_graph_quality_tests`, `test_tools.cpp`; scelta per tipo argomento resta fuori scope) | Media |
| T-10 | Directory generate e regole `.gitignore` | Media |
| T-11 | Processo `execute` terminato da un segnale (DONE: test_tools "termination classified as signaled", SEC-02; con timeout/orfani, spawn_failed e kill switch SEC-01) | Media |
| T-12 | Modifica concorrente durante parsing/hash (DONE: run_snapshot_consistency_tests) | Media |
| T-13 | Mtime piu' recente ma hash invariato; la copertura resta `full_fresh` e una scansione marca il record verificato (IDX-04) | Alta |
| T-14 | Timestamp di verifica arretrato con hash invariato; una scansione raggiunge `full_fresh` senza riscrivere il file (IDX-04) | Alta |
| T-15 | Modifica reale del contenuto rilevata dal gate e corretta dalla scansione (IDX-04) | Alta |
| T-16 | Timestamp di verifica mancante: freshness decisa dall'hash, mai presunta dal solo timestamp (IDX-04) | Media |
| T-17 | Modifica esterna di un header riindicizzato con `index_file` invalida i dipendenti transitivi e ne droppa i simboli (DEP-03, DONE: test_store "external change propagates through index_file") | Critica |
| T-18 | Reindicizzazione di contenuto invariato non propaga nulla e non marca stale il file stesso (DEP-03 idempotenza, DONE) | Alta |
| T-19 | Ciclo di include mutuo A↔B: la propagazione termina e riporta il dipendente una sola volta (DEP-03, DONE) | Alta |
| T-20 | Scansione completa assesta la catena di un header cambiato (main loop + stabilizzazione), nessun record stale residuo, copertura `full_fresh` (DEP-03, DONE) | Alta |
| T-21 | Modifica mono-file non invalida un chiamante (solo archi include/import propagano) (DEP-03, DONE) | Media |
| T-22 | Tool MCP mono-file (`index` con `file_path`, `file_content`, `summary`) riportano i dipendenti invalidati e la copertura stale con hint; scansione completa li assesta (DEP-03, DONE: test_tools DEP-03) | Alta |
| T-23 | Default `file_content` in modalità `outline` senza corpo file + identità MCP-04 e body hash dei simboli (MCP-03/MCP-04, DONE: test_tools "file_content inspect with MCP-03 retrieval modes") | Alta |
| T-24 | Troncamento controllato `AI_TOOLS_FILE_CONTENT_MAX_BYTES` con `content_truncated`, total bytes e riga di resume (MCP-03, DONE: test_tools "oversized file_content response") | Media |
| T-25 | `symbol_source` risolve identità qualificata con hash del corpo; rifiuta ambiguità con `candidates[]` (MCP-04, DONE: test_store / test_tools "symbol_source") | Alta |
| T-26 | `symbol_source` rifiuta file modificato con `stale_file_index` per hash (IDX-04); self-heal o reindicizzazione ripristina la freschezza (MCP-04, DONE: test_store / test_tools) | Alta |
| T-27 | Riga pre-SUM-01 senza hash memorizzato: hash calcolato ma `body_hash_verified:false`, certificato al re-index (MCP-04, DONE: test_store "legacy row") | Media |
| T-28 | Fixture call graph: exact site, `this`, receiver calcolato, overload narrowing/ambiguità, Python spelling-only, precision/recall (DONE: `run_call_graph_quality_tests`) | Alta |
| T-29 | Envelope call graph: `resolution`, `match_mode`, ambiguity, candidates, unresolved reasons e limitation (DONE: `test_tools.cpp`) | Alta |
| T-30 | `include_edges=true` restituisce facts strutturati; argomento con tipo errato rifiutato (DONE: `test_tools.cpp`) | Alta |
| T-31 | `symbol_search` conserva `callers` e annota ogni edge in `caller_edges` (DONE: `test_tools.cpp`) | Media |

### Nota sui test esistenti

È presente un test che documenta l'ordine corretto tra invalidazione
transitive e cancellazione degli archi. Il percorso `handle_edit()`
esaminato sembra però eseguire le operazioni in ordine opposto. È un
esempio di test unitario corretto che non viene ancora tradotto in una
garanzia sul flusso integrato.

------------------------------------------------------------------------

# 11. Piano di intervento consigliato

L'ordine seguente evita di costruire nuove funzionalità sopra uno stato
di indicizzazione potenzialmente incoerente.

## Fase 1 --- Correttezza e consistenza

1.  Correggere la distinzione tra indicizzazione parziale e completa.
2.  Correggere l'ordine di invalidazione degli header.
3.  Implementare la propagazione ricorsiva delle invalidazioni.
4.  Applicare la stessa logica alle modifiche esterne. (DEP-03: risolto — invalidazione centralizzata in `index_snapshot`, tutti i percorsi di reindicizzazione propagano.)
5.  Riconciliare i file eliminati.
6.  Rendere atomico e verificabile il flusso SQLite.
7.  Rendere coerente la rivalidazione della copertura dopo una scansione
    completa (IDX-04), così che i tool di ricerca repository-level non
    restino silenziosamente disabilitati.
8.  Aggiungere i test T-01--T-08.

**Criterio di completamento:** il database non deve presentare dati
apparentemente validi quando l'indice è parziale, obsoleto o incompleto.
Una query repository-level su un indice completo e coerente non deve
restituire un risultato vuoto senza spiegare il motivo.

## Fase 2 --- Knowledge per simbolo

1.  Introdurre identità persistenti dei simboli.
2.  Memorizzare summary per funzione/metodo.
3.  Associare ogni summary all'hash del contenuto analizzato.
4.  Memorizzare modello, prompt e provenienza.
5.  Invalidare selettivamente le summary quando cambia il simbolo.
6.  Mantenere summary di file e repository come livelli aggregati.

**Criterio di completamento:** una modifica a una funzione non deve
obbligare a rigenerare indiscriminatamente la conoscenza di tutto il
file o repository.

## Fase 3 --- Ottimizzazione del context window

1.  Separare metadata, signature, summary e source.
2.  Rendere possibile il recupero del corpo di un singolo simbolo.
3.  Rendere esplicito il livello di dettaglio richiesto.
4.  Allineare descrizioni, schema e comportamento dei tool MCP.
5.  Misurare token restituiti e numero di letture evitate.

**Criterio di completamento:** l'agente deve poter rispondere a
richieste comuni utilizzando firma e summary, recuperando il sorgente
soltanto quando serve.

## Fase 4 --- Precisione del grafo

1.  Migliorare la qualificazione dei simboli.
2.  Ridurre le ambiguità del matching `LIKE`.
3.  Gestire overload e scope.
4.  Valutare un backend Clang opzionale.
5.  Misurare precisione e recall del call graph.

**Criterio di completamento:** il sistema deve distinguere chiaramente
relazioni certe, probabili e non risolte.

## Fase 5 --- Performance misurabile

1.  Misurare il costo della scansione filesystem.
2.  Misurare parsing e hashing separatamente.
3.  Misurare query SQLite e tempi MCP.
4.  Valutare watcher soltanto se la scansione è un collo di bottiglia.
5.  Misurare il risparmio di token con scenari riproducibili.

------------------------------------------------------------------------

# 12. Benchmark da realizzare

Per dimostrare il valore di AI-Tools non basta misurare quanto
velocemente indicizza. Il suo obiettivo è ridurre il lavoro ripetuto
dell'agente mantenendo l'accuratezza.

Registrare almeno:

| Metrica | Cosa misura |
|---------|-------------|
| Full indexing time | Tempo per costruire l'indice iniziale |
| Incremental indexing time | Costo di una modifica |
| Filesystem scan time | Costo della scoperta delle modifiche |
| Parse time | Tempo Tree-sitter |
| Hash time | Tempo di hashing |
| DB query latency | Latenza delle query |
| MCP response bytes/tokens | Dimensione delle risposte |
| Source reads avoided | Letture del sorgente evitate |
| Summary hit rate | Frequenza di recupero summary valida |
| Summary staleness rate | Frequenza di summary obsolete |
| Answer accuracy | Correttezza delle risposte dell'agente |
| Graph precision/recall | Qualità delle relazioni estratte |

Confrontare almeno tre modalità: 1. Agente senza AI-Tools. 2. Agente con
indicizzazione e ricerca strutturale. 3. Agente con indicizzazione,
summary persistenti e recupero progressivo.

Usare gli stessi task, lo stesso modello e lo stesso repository.
Registrare token in input/output, numero di chiamate ai tool e
correttezza del risultato.

------------------------------------------------------------------------

# 13. Conclusione

La struttura generale di AI-Tools è una base ragionevole: parser
strutturali, database persistente, dependency graph, cache e interfaccia
MCP sono componenti coerenti con l'obiettivo.

Le criticità principali non richiedono una riscrittura completa.
Richiedono soprattutto di rendere affidabile il ciclo:

``` text
filesystem change
       |
       v
snapshot del contenuto
       |
       v
hash + parsing
       |
       v
dependency invalidation
       |
       v
database update
       |
       v
knowledge refresh
       |
       v
MCP retrieval
```

La direzione di prodotto più promettente è una **cache semantica
gerarchica del repository**: conoscenza a livello repository, modulo,
file e simbolo, con validità verificabile e recupero progressivo.

Il principio fondamentale deve restare questo:

> La summary è una rappresentazione compatta e derivata del codice, non
> una fonte di verità superiore al codice stesso.

Prima di ampliare il numero di tool o aggiungere altre funzionalità,
conviene rendere affidabili indicizzazione, invalidazione e consistenza
dei dati. Su queste fondamenta la memoria semantica per funzione potrà
diventare una caratteristica realmente utile e misurabile.
