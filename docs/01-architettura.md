# 01 — Architettura

## 1. Idea di fondo

AI-Tools è un **motore di conoscenza di repository** esposto come server MCP. Il principio guida: l'agente AI non deve mai ricostruire la conoscenza da zero; il server la possiede, la mantiene aggiornata in modo incrementale e la serve già pronta.

Cinque principi e come sono implementati:

| Principio | Implementazione |
|---|---|
| Conoscenza posseduta dal server | Ogni tool legge da SQLite (`knowledge_store`), mai dal filesystem quando i dati sono freschi |
| Incrementale > completo | `index_repository()` riprocessa solo i file il cui hash è cambiato |
| Validità via hash | Ogni artefatto (simboli, edge, riassunti) salva l'hash del contenuto all'indicizzazione |
| Isolamento repository | Un database per repo; `repo_id` = SHA-256 del path canonico della root |
| Degradazione graziosa | Un file che non si parsifica non ferma l'indicizzazione del resto del repo |

## 2. I livelli

```mermaid
graph TD
    A[Agente AI / client MCP] -->|JSON-RPC su stdio| B[server.cpp: trasporto]
    B --> C[server.cpp: handle_request dispatch metodi]
    C --> D[tools.cpp: call_tool router]
    D --> E[repository.cpp: risoluzione repo + confine]
    D --> F[indexer.cpp: indicizzazione]
    D --> G[symbol_index / dependency_graph / summary_store: query]
    F --> H[parser.cpp: dispatch linguaggio]
    H --> I[parser/cpp_parser.cpp]
    H --> J[parser/cuda_parser.cpp]
    H --> K[parser/python_parser.cpp]
    H --> L[parser.cpp: fallback regex]
    F --> M[content_hasher.cpp]
    F --> N[knowledge_store.cpp SQLite]
    G --> N
    E --> N
    D --> O[cache_manager.cpp invalidazione]
    O --> N
```

### Livello 1 — Trasporto (`src/main.cpp`, `src/server/server.cpp`)

`main()` fa solo due cose: `server::init()` e `server::run()`.

`run()` è il loop del trasporto stdio MCP: legge una riga alla volta da stdin. Due framing accettati:
- **newline-delimited JSON** (standard MCP stdio): ogni riga è un messaggio JSON-RPC completo;
- **Content-Length framing** (stile LSP): legge l'header, scarta le righe di header fino alla riga vuota, legge esattamente N byte di body.

Ogni messaggio passa a `handle_request()`, che fa il dispatch dei metodi MCP:

| Metodo | Risposta |
|---|---|
| `initialize` | `protocolVersion`, `capabilities` (tools, resources, prompts), `serverInfo` |
| `notifications/initialized` | nessuna risposta (notifica) |
| `ping` | risultato vuoto |
| `tools/list` | array dei 12 tool con schema JSON |
| `tools/call` | invoca `tools::call_tool` e incapsula il risultato in `result` |
| `resources/list` / `resources/templates/list` / `resources/read` | contesto del repository come risorse MCP (vedi `src/server/resources.cpp`) |
| `prompts/list` / `prompts/get` | template di workflow pronti per l'agente (vedi `src/server/prompts.cpp`) |
| metodo sconosciuto | errore `-32601` |
| JSON malformato | errore `-32600` |

Le risposte sono sempre JSON su una riga con `id` eco della richiesta. Le notifiche (senza `method` o con `method` `notifications/*`) non producono output.

### Livello 2 — Router dei tool (`src/server/tools.cpp`)

`call_tool(name, arguments)` è il cuore del livello tool. Prima di ogni operazione:

1. **Risoluzione repository** (`resolve_repo`): se l'argomento contiene `repo_id`, cerca il repo nel registry globale e apre il suo database; altrimenti se contiene `path`, deduce la root (directory stessa o parent del file) e crea/riapre il repository. Da qui in poi ogni query è vincolata a `repo_id`.
2. **Guardia di confine** (`guarded_path`): ogni path utente viene canonizzato (`weakly_canonical`) e verificato dentro la root del repository (`path_utils::is_within_repository`). Un path che esce dal confine (es. `../../etc/passwd`) produce un errore del tool, non un accesso.
3. **Dispatch su nome tool** → handler dedicato (vedi [05-tools.md](05-tools.md)).
4. **Confezionamento MCP**: ogni handler ritorna `tool_result(payload)` o `tool_error(messaggio)`, cioè:

```json
{"content":[{"type":"text","text":"<payload JSON serializzato>"}],"isError":false}
```

Il server (`server.cpp`) aggiunge poi `structuredContent` con il payload JSON completo. I campi "bulk" (il corpo del file in `content`) viaggiano **una sola volta**: restano in `structuredContent` e vengono rimossi dal text block, che conserva i metadati più un marcatore `<field>_omitted`.

### Livello 3 — Motore (`src/engine/`)

#### repository.cpp — identità e isolamento
Ogni repository ha un'identità **deterministica**: `repo_identity(root)` = primi 16 hex di SHA-256 del path assoluto canonico. Il database del repo vive in `~/.ai-tools/repos/<identity>/knowledge.db`. Un registry globale (`~/.ai-tools/registry.db`) mappa `repo_id → root_path`, così i tool possono cercare tra tutti i repository conosciuti. La stessa tabella `repositories` è replicata anche nel database del repo, così l'indexer può risolvere `repo_id → root_path` localmente.

#### knowledge_store.cpp — SQLite
Wrapper sottile su sqlite3: `open()` crea lo schema (6 tabelle, vedi [04-data-model.md](04-data-model.md)), imposta `WAL`, `busy_timeout=5000`, `foreign_keys=ON`. `execute()`/`query()` usano **prepared statement in cache** (`prepare_cached`: mappa SQL→stmt, con `reset`+`clear_bindings` a ogni riuso) per evitare di ricompilare SQL a ogni chiamata. I parametri sono legati tutti come testo (la variadic template converte gli integrali in stringa).

#### content_hasher.cpp — SHA-256
`compute_file_hash()` legge il file in blocchi da 4096 byte e aggiorna l'hash **anche sull'ultimo blocco parziale** (bug storico corretto: `read()` restituisce false sull'ultimo read corto, ma `gcount()` conta i byte letti). `compute_string_hash()` per l'identità dei repository e per l'hash dello snapshot di indicizzazione (IDX-03: le due funzioni producono lo stesso hash sulla stessa sequenza di byte).

#### parser.cpp + parser/* — parsing
`get_language_from_extension()` è il **vocabolario unico** estensione→linguaggio (PAR-01): viene interrogato dal dispatch di `parse_file()`, dal walk `indexer::scan_indexable_files()`, dai conteggi di copertura e dal gate di `index_snapshot()`/`index_file()` — non esistono più due elenchi di estensioni che possano divergere (era quella divergenza a rendere il fallback regex irraggiungibile dal flusso ordinario). `parse_file()` (overload con byte-snapshot, IDX-03: il parser consuma il buffer del chiamante senza riaprire il file; la variante da-disco legge una volta e delega) dispatcha:
- `c`/`cpp` → `parse_cpp()` (tree-sitter-c o tree-sitter-cpp a seconda dell'estensione)
- `cuda` → `parse_cuda()` (grammar cpp + riconoscimento qualificatori `__global__`/`__device__`/`__host__`/`__shared__`)
- `python` → `parse_python()` (tree-sitter-python)
- `regex` (estensioni **dichiarate** in `regex_source_extensions()`: `.js .jsx .ts .tsx .java .go .rb .rs`) → **fallback regex** (`regex_extract_symbols` / `regex_extract_dependencies`): pattern basilari per class/function/import, nessun understanding semantico; snapshot binario → nessun simbolo
- `unknown` (qualsiasi altra estensione) → nessun parser possiede il file: resta fuori dall'indice (l'indexer lo salta **prima** di leggere da disco)

Ogni parser tree-sitter visita l'AST e produce `FileMetadata`:
- **simboli**: namespace, class, struct, union, enum, function, typedef, variable, kernel, decorator — con `signature`, `start_line`/`end_line`, `scope` (es. `app::Widget`), `is_declaration` vs `is_definition`
- **dipendenze file**: `#include` / `import` / `from ... import`
- **dipendenze simbolo**: edge `caller → callee` estratti dai nodi AST `call_expression` (C/C++/CUDA) e `call` (Python), con caller qualificato (`indexer::index_file`, `Config.validate`) e riga della chiamata.

Fallimenti isolati: file mancante → metadati vuoti senza crash; AST rotta → l'AST parziale viene comunque usata; ABI tree-sitter incompatibile → metadati base.

#### indexer.cpp — orchestrazione
- `needs_indexing(store, path, repo)`: confronta hash corrente con hash salvato nella tabella `files`.
- `index_snapshot(store, path, repo, content, force_propagate=false)`: **unico punto che reindicizza un file e propaga ai dipendenti** (DEP-03). Gate di linguaggio → hash dello snapshot → gate di supersessione (il contenuto sostituisce la conoscenza memorizzata? hash diverso dal record live o tombstone). Se sì (o `force_propagate`), raccoglie i dipendenti transitivi con la BFS condivisa `cache_manager::collect_dependents` **prima** di ogni cancellazione, poi li invalida (`reap_dependent`) **nella stessa transazione RAII**; ogni statement fallito avvelena lo scope e impedisce il commit, mentre la distruzione dello scope esegue rollback. Gli scope annidati usano savepoint. Snapshot invariato → nessuna BFS e nessun reap (evita una traversata a ogni self-heal e il ping-pong nelle catene di include). Ritorna `UpdateReport`, incluso `error` quando l'aggiornamento fallisce.
- `index_file(store, path, repo)`: wrapper (legge il file **una sola volta**) che delega a `index_snapshot` → la propagazione è garantita per costruzione in ogni call site. Ritorna `UpdateReport`.
- `index_dependent_chain(...)`: `index_snapshot(..., force_propagate=true)` — riconcilia i dipendenti anche a hash invariato.
- `has_dependents(...)`: wrapper diagnostico sottile su `collect_dependents` (BFS duplicata eliminata).
- `index_repository()`: walk ricorsivo (skip `build/`, `.git/`, `node_modules/`, `third_party/`), **salta i file già freschi** (`needs_indexing()==false`); dopo il loop, una **passata di stabilizzazione bounded** (`kMaxStabilizationPasses=4`) re-indicizza i dipendenti marcati stale dalla sua stessa propagazione, prima di certificare la copertura. Un errore interrompe la scansione, azzera la copertura certificata ed è esposto in `FullScanResult.error` e `indexing_state.last_error`. `FullScanResult` espone inoltre `dependents_invalidated`, `dependents_refreshed`, `stabilization_passes`.

#### cache_manager.cpp — invalidazione
- `collect_dependents(store, path, repo, truncated)`: BFS transitiva **sola lettura** sul grafo inverso (edge `include`/`import`, `dep_type != 'call'`), visited-guard contro i cicli + safety cap. Condivisa da `CacheManager::invalidate()` e `indexer::index_snapshot()` (DEP-03): la propagazione è calcolata da **una sola** implementazione di traversata.
- `reap_dependent(tx, repo, path)`: `reap` condiviso — esegue tramite la transazione le cancellazioni di simboli, invalidazioni summary e il marcatore `stale=1`, **senza toccare gli edge** (lazy: il grafo resta per scoprire i dipendenti al prossimo accesso). Il fallimento avvelena la transazione; l'overload autonomo apre e chiude il proprio scope.
- `invalidate(path, repo)`: raccoglie prima i dipendenti e applica tutti i reap in una transazione RAII; ritorna `InvalidationResult` (`success`, `dependents`, `truncated`, `error`), senza dichiarare invalidati i dipendenti se il commit fallisce.
- `invalidate_transitive(path)`: wrapper di compatività deprecato (`invalidate()` raccoglie già i dipendenti transitivi).
- `get_stale_files()`: confronta l'hash a disco con quello salvato per ogni file live indicizzato.

#### dependency_graph.cpp / symbol_index.cpp / summary_store.cpp — query
- `get_dependencies`/`get_dependents`: edge file-level (escludono `dep_type='call'`).
- `get_all_dependencies`: BFS transitivo con `ankerl::unordered_dense::set` visited.
- `get_callees`/`get_callers`: wrapper sul `call_resolver` query-time; tier PAR-03 separati e labelizzati, stati per edge, ambiguità con candidati e risoluzione dichiarata live.
- `symbol_index::*`: ricerca per nome pattern, per tipo, per file, dettagli completi.
- `summary_store::*`: riassunti associati all'hash; `get_file_summary` ritorna solo riassunti con `is_valid=1` **e** `content_hash == hash corrente`.

### Livello 4 — Utils (`src/utils/`)

- `path_utils::is_within_repository`: canonicalizza entrambi i path e verifica che il secondo inizi per il primo con confine di segmento (`/` o uguale) — resiste a `..` e prefissi ingannevoli (`/repo2` non è dentro `/repo`).
- `file_utils::read_lines(path, start, end)`: lettura righe 1-based con end=-1 = fino alla fine; `write_file`, `read_file`, `walk_directory` (skip directory non-source).

## 3. Ciclo di vita completo di una richiesta (esempio reale)

Richiesta: `tools/call` con `dependency_graph` su `symbol="compute_file_hash", direction="in"`, `repo_id="a386c17ff522c568"`.

```
client ──JSON──▶ run() legge riga
  └▶ handle_request(): parse, method="tools/call"
      └▶ call_tool("dependency_graph", args)
          ├▶ resolve_repo(): lookup_repository(repo_id) nel registry.db
          │     └▶ apre ~/.ai-tools/repos/a386.../knowledge.db
          ├▶ args contiene "symbol" → ramo symbol-level
          │     └▶ dependency_graph::get_call_graph(..., outbound=false)
          │           └▶ call_resolver::query_call_graph: labelled tier ladder + live resolution
          │                JOIN files (is_deleted=0); substring is a named final fallback
          └▶ tool_result({symbol, callers:[...]}) → JSON
  └▶ make_result(result, id) → cout << JSON << "\n"
```

## 4. Ciclo di vita dell'indicizzazione

```
index tool (repo_id o path)
  ├ primo uso: get_or_create_repository() → registry + knowledge.db creati
  ├ index_repository():
  │     walk file con estensioni supportate
  │     per ogni file: needs_indexing()?
  │        ├ NO (hash invariato) → skip  ← il cuore dell'incrementale
  │        └ SÌ → index_snapshot() (via index_file(), una sola lettura):
  │              gate supersessione → se cambiato:
  │                collect_dependents() (BFS transitiva, PRIMA di cancellare)
  │              parse (tree-sitter o regex)
  │              hash SHA-256
  │              BEGIN
  │                reap_dependent() per ogni dipendente (simboli/summary/stale)
  │                files upsert · symbols replace · include edges replace
  │                call edges replace · indexing_state stamp   [FS-01: no COUNT(*) per-file]
  │              COMMIT  (rollback se una qualunque scrittura fallisce)
  │     passata di stabilizzazione bounded: re-indicizza i dipendenti
  │        marcati stale dalla propagazione (max kMaxStabilizationPasses=4)
  └ ritorna {files_indexed, files_total, dependents_invalidated,
             dependents_refreshed, stabilization_passes}
```

Misura reale su questo repository: full index ≈ 2.0 s, re-index incrementale con tutto fresco ≈ 0.2 s.

> **FS-01 (2026-12-05)**: il full index era dominato da una `COUNT(*)` per-file sull'intera tabella `files` (O(N²), 80 % del SQL). Dopo la rimozione, il cold scan su un fixture da 5000 file è passato da 7565 ms a **1173 ms** (6,4 ×) e lo scaling è tornato lineare (210 µs/file costante su 1k/2k/4k file). Vedi `notes/FS-01-baseline.md` e `notes/TODO.md` §3.

## 5. Dipendenze esterne

| Libreria | Uso | Dove |
|---|---|---|
| tree-sitter runtime | parsing AST | `third_party/tree-sitter/usr/lib/.../libtree-sitter.a` |
| grammars c/cpp/python | grammars AST | `third_party/grammars/*/src/parser.c` (scanner.c per cpp/python) |
| sqlite3 | knowledge store | sistema (`pkg_check_modules`) |
| openssl | SHA-256 | sistema |
| nlohmann/json | JSON-RPC e payload | `third_party/usr/include` |
| ankerl unordered_dense | mappe/set hash | `third_party/ankerl-unordered_dense` |
