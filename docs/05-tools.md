# 05 — I 12 tool MCP: specifiche e esempi reali

## Formato del canale

Il server legge JSON-RPC 2.0 da **stdin** (una riga = un messaggio) e scrive su **stdout**. Ogni risposta ecoa l'`id`.

Chiamare un tool:
```json
{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"<tool>","arguments":{...}}}
```

Risposta (payload MCP standard):
```json
{"jsonrpc":"2.0","id":1,"result":{"content":[{"type":"text","text":"<JSON stringificato>"}],"isError":false}}
```
`isError:true` = errore del tool (il testo è il messaggio). Errori di trasporto: `-32600` (richiesta malformata), `-32601` (metodo sconosciuto), `-32602` (parametri mancanti).

Convenzione repository: i tool accettano `repo_id` oppure `path` (root del repository, usata per risolverlo); se mancano entrambi, le ricerche senza repository esplicito usano i workspace root MCP o tutti i repository registrati. `path` non sostituisce un `repo_id` esplicitamente richiesto da `execute` o dai tool summary. Gli argomenti non dichiarati e i valori di tipo/enum errati vengono rifiutati come errori del tool, non ignorati.

---

## 1. `index` — indicizzazione full o incrementale

**Input**: `repo_id` **oppure** `path` (root del repo; crea il repository se nuovo). Opzionale: `file_path` (file specifico).
**Output**: `{repo_id, status:"indexed", files_indexed, files_total}` oppure `{indexed:"<path>"}`.

```bash
# Prima indicizzazione di un repository (deduce repo_id dal path)
{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"index","arguments":{"path":"/home/me/progetto"}}}
# → {"files_indexed":37,"files_total":903,"repo_id":"a386c17ff522c568","status":"indexed"}

# Re-run: riprocessa solo i file cambiati
{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"index","arguments":{"repo_id":"a386c17ff522c568"}}}
# → {"files_indexed":0,...}   ← nessun file riprocessato (tutti freschi)

# Solo un file
{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"index","arguments":{"repo_id":"a386c17ff522c568","file_path":"src/engine/indexer.cpp"}}}
```

**Note**: estensioni supportate `.c .cpp .cc .cxx .h .hpp .cu .cuh .py`; skip `build/`, `.git/`, `node_modules/`, `third_party/`. Un file non supportato non è indicizzato ma è contato in `files_total`.

---

## 2. `file_content` — inspect e lettura progressiva di un file (MCP-03 / MCP-04)

**Input**: `file_path` (obbligatorio), `repo_id?`, `path?`, `mode?` (`outline` default, `metadata`, `signature`, `summary`, `source`, `full`), `start_line?`, `end_line?` (1-based, inclusivo), `limit?`, `offset?`.

**Modalità di recupero (`mode`)**:
- `outline` (**default**): economico (nessun testo del file, `content_omitted: true`). Restituisce metadati del file, elenco dei simboli con la loro identità stabile (nome qualificato, tipo, righe, `body_hash`), stato dei riassunti per simbolo (`symbol_summary_states`) e stato del riassunto del file (`summary_status`). Permette all'agente di orientarsi senza consumare token di codice.
- `metadata`: solo metadati essenziali (`path`, `language`, `file_type`, `size_bytes`, `content_hash`, `index_status`).
- `signature`: come `outline`, ma include anche la firma (`signature`) di ciascun simbolo senza restituire il corpo del file.
- `summary`: include il testo del riassunto semantico del file e i riassunti dei simboli memorizzati.
- `source`: restituisce il testo del file (`content`), o l'intervallo `start_line..end_line`.
- `full`: opt-in esplicito per avere contemporaneamente metadati, inventario simboli, firme, riassunti e corpo completo del file.

**Regola di risoluzione del livello (`decided_by`)**:
1. Un `mode` esplicito ha sempre la precedenza (`decided_by: "explicit"`).
2. L'omissione di `mode` in presenza di `start_line` o `end_line` implica `source` (`decided_by: "line_range"`): le chiamate con intervallo mantengono piena retrocompatibilità.
3. In assenza di `mode` e di intervallo, si applica il default economico `outline` (`decided_by: "default"`).

**Contratto d'identità dei simboli (MCP-04)**:
Nessun ID surrogato artificiale o fragile al re-index. L'identità di un simbolo è la **chiave composta**:
`file_path + qualified_name + symbol_type`
La versione del simbolo è determinata dal suo `body_hash` (SHA-256 del corpo estratto dal parser). Ogni elemento di `symbols[]` espone `symbol` (nome qualificato, es. `indexer::index_file`), `name`, `qualified_name`, `symbol_type`, `type`, `start_line`, `end_line`, `scope`, `body_hash` e `body_hash_verified` (impostato a `false` per record pre-SUM-01 non ancora re-indicizzati).

**Troncamento e protezione token**:
La lettura del corpo (`mode: "source"` o `"full"`) è protetta dalla variabile d'ambiente `AI_TOOLS_FILE_CONTENT_MAX_BYTES` (default 262.144 byte / 256 KiB; `<=0` disabilita il limite). In caso di superamento, la risposta riporta `content_truncated: true`, `content_bytes_total`, `content_bytes_returned` e un `hint` con il numero di riga esatto da cui riprendere la lettura (`start_line=N`) con un'altra chiamata mirata.

**Paginazione simboli (11b)**:
Con `limit` e `offset`, l'array `symbols` e l'array `symbol_summary_states` utilizzano il prefisso uniforme: `<nome_array>_total`, `<nome_array>_returned`, `<nome_array>_truncated` e `<nome_array>_next_offset`.

```json
// Chiamata di default (outline economico, nessun codice sorgente sprecato)
{"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"file_content","arguments":
  {"repo_id":"a386c17ff522c568","file_path":"src/engine/indexer.h"}}}
```
Risposta reale (outline):
```json
{"path":"/home/franco/Documents/GitHub/AI-Tools/src/engine/indexer.h",
 "language":"cpp","file_type":"header","size_bytes":544,"line_count":19,
 "content_hash":"d868b85c...","index_status":"fresh",
 "mode":"outline","mode_decided_by":"default","content_omitted":true,"returned_lines":0,
 "symbols":[{"symbol":"indexer","name":"indexer","qualified_name":"indexer","symbol_type":"namespace","type":"namespace","start_line":8,"end_line":19,"scope":"","body_hash":"a1b2..."},
            {"symbol":"indexer::index_file","name":"index_file","qualified_name":"indexer::index_file","symbol_type":"function","type":"function","start_line":11,"end_line":11,"scope":"indexer","body_hash":"c3d4..."}],
 "summary_status":"no_summary",
 "hint":"No file text returned (mode 'outline'): metadata, symbol identities with their line ranges and body hashes... Ask mode 'source' with start_line/end_line for a range, symbol_source for one symbol's body..."}
```

```json
// Chiamata mirata al sorgente con intervallo
{"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"file_content","arguments":
  {"repo_id":"a386c17ff522c568","file_path":"src/engine/indexer.h","start_line":1,"end_line":10}}}
// → mode "source", mode_decided_by "line_range", content presente (10 righe)
```
**Errori**: `start_line < 1`, `end_line < start_line`, `mode` non valido (rifiutato elencando i valori ammessi), path fuori confine, file inesistente.

---

## 3. `repository_search` — ricerca file + simboli

**Input**: `query` (obbligatorio), `repo_id?`, `path?` (root per risolvere il repository), `scope?` (sottotree directory), `file_type?`, `symbol_type?` (`class`, `function`, `async_function`, `namespace`, `enum`, `struct`, `union`, `typedef`, `using`, `variable`, `decorator`, `kernel`, `device_function`, `host_function`), `limit?`, `offset?`.
**Output**: `{files:[{path,language,line_count}], symbols:["name (type) in path:line", ...]}`.
`scope` e `file_type` filtrano sia i file sia i simboli; `symbol_type` filtra i soli simboli. I filtri sono applicati anche alla ricerca cross-repository senza `repo_id`. La risposta elenca i filtri usati in `filters_applied`; una directory `scope` inesistente non produce risultati e viene segnalata. La ricerca usa path e nomi indicizzati, non il contenuto dei file.

```json
{"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"repository_search","arguments":{"query":"indexer"}}}
```
Risposta reale (cross-repo):
```json
{"files":[{"path":".../src/engine/indexer.cpp","language":"cpp","line_count":189},
          {"path":".../src/engine/indexer.h","language":"cpp","line_count":19}],
 "symbols":["indexer (namespace) in .../src/engine/indexer.cpp:10",
            "indexer (namespace) in .../src/engine/indexer.h:8"]}
```
**Nota**: la ricerca è su path e simboli indicizzati, **non** sul contenuto dei file.

---

## 4. `symbol_search` — dettagli simbolo + callers

**Input**: `name` (obbligatorio), `repo_id?`, `path?`, `symbol_type?` (stessi valori tipizzati di `repository_search`), `limit?`, `offset?`.
**Output**: `{symbols:[blocco testo con qualified name/signature/file/scope], match_mode, callers:["symbol (file)", ...], caller_edges:[...]}`. `callers` resta compatibile; `caller_edges` annota ogni edge con `resolution`, `match_mode`, call line, via e candidati. È presente solo con `repo_id`.

La risoluzione applica una sola tier, dalla più forte: `exact_qualified` (qualified name esatto), `exact_name` (nome bare esatto), `substring` (parte del nome bare o qualified). `match_mode` dichiara quale tier ha prodotto i risultati; i match `substring` sono approssimativi e accompagnati da un hint. Un qualified name è incluso nell'output quando differisce dal nome bare.

**Regola d'uso identità (MCP-04)**: la grafia qualificata mostrata nell'output (`qualified_name`, es. `indexer::index_file`) è l'argomento `symbol` esatto da passare a `symbol_summary` e `symbol_source` per selezionare univocamente il simbolo; i match di tier `substring` sono indizi, non riferimenti certi. Il call graph riusa i tier PAR-02/PAR-03 e gli stati del resolver; i dettagli e i limiti sono nella sezione `dependency_graph`.

```json
{"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"symbol_search","arguments":
  {"repo_id":"a386c17ff522c568","name":"index_repository"}}}
```
Risposta reale:
```json
{"symbols":["index_repository (function)\n  Signature: void index_repository(knowledge_store::KnowledgeStore& store, const std::string& repo_id)\n  File: .../src/engine/indexer.cpp:127-187\n  Scope: indexer",
            "index_repository (function)\n  Signature: void index_repository(...);\n  File: .../src/engine/indexer.h:14-14\n  Scope: indexer"],
 "callers":[...]}
```

---

## 5. `dependency_graph` — grafo file o call graph simboli

**Input**: `file_path` **oppure** `symbol`; `repo_id?` (obbligatorio per query symbol); `path?`; `direction` (`in`|`out`|`both`, default `both`); `depth` (default 1; >1 = BFS transitivo per file in entrambe le direzioni); `include_edges?` (default false); `limit?`, `offset?`.
**Output file**: `{dependencies:[...], dependents:[...], traversal}`. **Output symbol** conserva `{symbol, callees:[...], callers:[...]}` e aggiunge `resolution`, `match_mode`, `ambiguous`, `candidates`, `unresolved_reasons`, `limitation`; `edges[]` compare solo con `include_edges=true`. Gli edge sono diretti; `depth>1` è dichiarato non applicato. Le traversate file-level riportano se il limite di sicurezza è stato raggiunto.

Tier call graph PAR-03 con short-circuit al primo hit: `exact_call_site_spelling`, `qualified_identity`, `bare_exact`, `declaration_resolved`, `base_declared`, `by_tail`, `substring`. `match_mode` nomina il tier; substring è ultimo e ha un hint. Risoluzione dichiarata C/C++/CUDA: `this`, receiver tipizzato da dichiarazioni, basi dichiarate con visita limitata e narrowing per arità. Più candidate producono identità complete, mai una scelta. Python/regex restano `spelling`. `limitation` elenca ciò che resta fuori: overload per tipo argomento, deduzione auto/typedef/template, function pointer, chiamate indirette e dispatch oltre basi dichiarate.

```json
{"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"dependency_graph","arguments":
  {"repo_id":"a386c17ff522c568","file_path":"src/engine/indexer.cpp","direction":"out"}}}
```
→ dipendenze include del file (target risolti a path reali quando esistono).

```json
{"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"dependency_graph","arguments":
  {"repo_id":"a386c17ff522c568","symbol":"compute_file_hash","direction":"in"}}}
```
Risposta reale:
```json
{"symbol":"compute_file_hash",
 "callers":["indexer::needs_indexing (.../src/engine/indexer.cpp)",
            "indexer::index_file (.../src/engine/indexer.cpp)",
            "tools::call_tool (.../src/server/tools.cpp)",
            "run_store_tests (.../tests/test_store.cpp)"]}
```
**Note**: i path relativi sono normalizzati ai path canonici assoluti usati nel DB. Le query symbol accettano nomi bare, qualificati o la grafia esatta di un call site (`oggetto.metodo`); il resolver applica i tier PAR-02/PAR-03 e gli stati dichiarati documentati sopra, senza affermare una risoluzione semantica completa.

---

## 6. `edit` — modifica lineare sicura

**Input**: `file_path`, `repo_id`, `start_line`, `end_line`, `new_content` (tutti obbligatori).
**Effetti**: sostituisce esattamente le righe `[start,end]`; scrive il file; invalida cache; re-indicizza il file; se header invalida transitivamente i dipendenti.
**Output**: `{path, replaced_lines:[start,end], new_line_count, cache_invalidated:true}`.

```json
{"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"edit","arguments":
  {"repo_id":"a386c17ff522c568","file_path":"src/engine/indexer.h","start_line":11,"end_line":11,
   "new_content":"void index_file(knowledge_store::KnowledgeStore& store, const std::string& file_path, const std::string& repo_id);"}}}
```
**Errori**: `start_line<1`, `end_line<start_line`, `start_line` oltre EOF, path fuori confine.

---

## 7. `execute` — build/test nella root del repo

**Input**: `command` (obbligatorio), `repo_id` (**obbligatorio** — la cwd è la root del repo, mai un path arbitrario), `timeout_ms?` (100..600000; può solo **abbassare** il bound impostato dall'operatore, o estenderlo fino al cap duro di 600 s).
**Output**: `{command, working_directory, termination, duration_ms, stdout, stdout_truncated, stdout_bytes_total, stderr, stderr_truncated, stderr_bytes_total, limits, isolation, exit_code?, signal?, signal_name?, errno?, errno_message?, hint?}`.

```json
{"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"execute","arguments":
  {"repo_id":"a386c17ff522c568","command":"cmake --build build -j"}}}
```

**Not a sandbox (SEC-01).** Il comando gira con i privilegi del processo che ospita AI-Tools: nessun isolamento filesystem o rete. Applicati invece, nel figlio prima di `exec`:

| Guardia | Default | Configurazione |
|---|---|---|
| timeout wall-clock (poi `kill(-pgid, SIGKILL)`: nessun orfano) | 120000 ms | `AI_TOOLS_EXECUTE_TIMEOUT_MS`, `timeout_ms` per chiamata |
| cap stdout/stderr per stream (con `*_bytes_total` reale e `*_truncated`) | 262144 byte | `AI_TOOLS_EXECUTE_MAX_OUTPUT_BYTES` |
| `RLIMIT_NOFILE` | 4096 | `AI_TOOLS_EXECUTE_MAX_OPEN_FILES` |
| `RLIMIT_AS` / `RLIMIT_CPU` / `RLIMIT_FSIZE` | **off** (RLIMIT_AS rompe build pesanti legittime) | `AI_TOOLS_EXECUTE_MAX_MEMORY_MB` / `_MAX_CPU_SECONDS` / `_MAX_FILE_MB` |
| stdin = `/dev/null` | sempre | — un comando non può bloccare il tool chiedendo input |
| kill switch del tool | abilitato | `AI_TOOLS_ALLOW_EXECUTE=0|false|off|no` |

I limiti arrivano **solo** dall'ambiente, mai dagli argomenti: un client non può indebolire la guardia a cui è soggetto. Il campo `limits` ecconta i valori in vigore; `isolation` dichiara che l'esecuzione è limitata ma non isolata.

**Exit status onesto (SEC-02).** `termination` è classificata — `WEXITSTATUS` è letto solo su terminazione normale:

| `termination` | Campi aggiuntivi | Significato |
|---|---|---|
| `exited` | `exit_code` (solo qui) | terminazione normale: un exit ≠ 0 è il **risultato** del comando, non un errore del tool (gli errori non sono mai inghiottiti) |
| `signaled` | `signal`, `signal_name` | il comando è stato ucciso da un segnale: nessun exit code inventato (`exit_code: null`) |
| `timed_out` | `signal`/`signal_name` (SIGKILL), `hint` | bound scaduto: ucciso il processo **e il suo process group** |
| `spawn_failed` | `errno`, `errno_message`, `hint` | fork/exec falliti: l'errno del figlio arriva al parent via pipe `CLOEXEC`; il run non è avvenuto |

```json
{"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"execute","arguments":
  {"repo_id":"a386c17ff522c568","command":"sleep 30","timeout_ms":1000}}}
```
→ `{"termination":"timed_out","signal":9,"signal_name":"SIGKILL","exit_code":null,"limits":{"timeout_ms":1000,...},"hint":"The command exceeded the 1000 ms bound ..."}`

---

## 8. `summary` — riassunti semantici

**Input**: `repo_id` (obbligatorio), `file_path?`, `write?` (testo da memorizzare).
**Output lettura**: `{path|repo_id, summary, valid}` — il riassunto è restituito solo se l'hash del file coincide con quello della scrittura.
**Output scrittura**: `{stored:true}`.

```json
{"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"summary","arguments":
  {"repo_id":"a386c17ff522c568","file_path":"src/engine/indexer.cpp","write":"Orchestratore di indicizzazione full e incrementale"}}}
```
Dopo una modifica al file, la stessa lettura ritorna `{"summary":"","valid":false}`.

---

## 9. `symbol_summary` — riassunti semantici per simbolo (SUM-01)

**Input**: `repo_id` (obbligatorio); `file_path?`, `symbol?`, `symbol_type?`, `write?` (testo da memorizzare), `model_version?`, `prompt_version?`, `limit?`, `offset?`.
La conoscenza per-symbol vive in `symbol_summaries` (vedi [04-data-model.md](04-data-model.md)): identità `(file_id, symbol_key, symbol_type)`, freschezza garantita dall'hash del **corpo** del simbolo (`symbols.body_hash`), valida doppia speculare a `summary`.

Quattro modalità:

| Chiamata | Modalità |
|---|---|
| solo `repo_id` | lista repo-wide dei riassunti per simbolo (passa dal gate di copertura IDX-01; paginata) |
| `file_path` | inventario dei simboli del file con lo stato di ciascuno (`valid`/`stale`/`none`) |
| `file_path` + `symbol` | lettura di un riassunto (con provenienza e `body_hash`) o lo stato onesto del suo absence |
| `file_path` + `symbol` + `write` | scrittura di un riassunto per quel simbolo |

I nomi simbolo sono **qualificati** con il separatore del linguaggio (`indexer::index_file` per C++/CUDA, `Config.save` per Python); il nome bare funziona se univoco. Un nome ambiguo (sovraccarichi, stesso nome in scope diversi) **non viene mai indovinato**: la risposta porta `status:"ambiguous_symbol"` + `candidates[]`.

```json
{"jsonrpc":"2.0","id":12,"method":"tools/call","params":{"name":"symbol_summary","arguments":
  {"repo_id":"a386c17ff522c568","file_path":"src/engine/indexer.cpp","symbol":"indexer::index_file",
   "write":"Unica entry point di aggiornamento: snapshot atomico + propagazione ai dipendenti"}}}
```
→ `{"stored":true,"symbol":"indexer::index_file","body_hash":"9f2c…","valid":true,…}`

```json
{"jsonrpc":"2.0","id":13,"method":"tools/call","params":{"name":"symbol_summary","arguments":
  {"repo_id":"a386c17ff522c568","file_path":"src/engine/indexer.cpp","symbol":"indexer::index_file"}}}
```
→ `{"status":"ok","summary":"…","valid":true,"body_hash":"9f2c…","start_line":…,"end_line":…,"model_version":…}`

Stati di lettura (nessuno e' mai un vuoto indistinguibile da un altro):

| `status` | Significato e recupero |
|---|---|
| `ok` | riassunto leggibile (`valid:true`) |
| `no_summary` | mai scritto: leggi la regione e scrivi uno |
| `stale_symbol_body` | un riassunto esiste ma il corpo del simbolo e' cambiato: la risposta porta le righe live `start_line..end_line` per rigenerarlo |
| `stale_file_index` | l'indice del file non coincide con i byte su disco: re-indicizzare il file |
| `ambiguous_symbol` | candidati in `candidates[]`: ripete con un simbolo qualificato o `symbol_type` |
| `symbol_not_indexed` | nessun simbolo indicizzato con quel nome nel file: scelti tra `available_symbols` |
| `file_not_indexed` | il file non ha una riga live nell'indice: re-indicizzare |

**Invarianti**: una modifica confinata a una funzione non tocca i riassunti delle sorelle (body-hash indipendente); un rollback del contenuto resuscita il riassunto della versione precedente alla ri-indicizzazione; una re-indicizzazione di contenuto invariato non invalida e non duplica nulla; il reap dei dipendenti (DEP-03) invalida anche i `symbol_summaries`; i tombstone (IDX-02) non servono riassunti. Boundary e self-heal (re-parse del file stale) valgono come per `summary`.

---

## 10. `file_tree` — struttura directory

**Input**: `path` (obbligatorio, directory), `max_depth?` (default 4).
**Output**: `{path, tree:[{name,type:"directory",children:[...]} | {name,type:"file"}]}` — directory prima, poi ordine alfabetico. Skip `.git`, `build`, `node_modules`, `__pycache__`.

```json
{"jsonrpc":"2.0","id":14,"method":"tools/call","params":{"name":"file_tree","arguments":
  {"path":"/home/me/progetto","max_depth":2}}}
```

---

## 11. `code_analysis` — statistiche file

**Input**: `file_path` (obbligatorio), `repo_id?`, `path?`, `analysis_type?` (`stats`|`symbols`; default entrambi).
**Output**: con `stats`: `{total_lines, code_lines, comment_lines, blank_lines}`; con `symbols`: `{symbols:{tipo:conteggio,...}}`; senza `analysis_type` restituisce entrambe le sezioni. `stats` legge il file su disco; `symbols` usa l'indice vivo del repository.

```json
{"jsonrpc":"2.0","id":15,"method":"tools/call","params":{"name":"code_analysis","arguments":
  {"repo_id":"a386c17ff522c568","file_path":"src/engine/knowledge_store.cpp"}}}
```

---

## 12. `symbol_source` — corpo o metadati di UN singolo simbolo (MCP-03 / MCP-04)

**Input**: `repo_id`, `file_path`, `symbol` (obbligatori), `path?`, `symbol_type?` (`class`, `function`, `async_function`, `namespace`, `enum`, `struct`, `union`, `typedef`, `using`, `variable`, `decorator`, `kernel`, `device_function`, `host_function`), `mode?` (`source` default, `metadata`).

**Obiettivo**:
Recuperare il sorgente di **esattamente un simbolo** (la sua implementazione/corpo con `mode: "source"`, oppure la sola identità, firma e righe con `mode: "metadata"`), selezionato mediante l'identità stabile composta `file_path + qualified_name + symbol_type` (MCP-04). Risolve il problema del recupero chirurgico senza richiedere all'agente di calcolare o conoscere numeri di riga arbitrari per `file_content`.

**Garanzie e comportamento**:
1. **Verifica per hash, mai per timestamp (IDX-04)**: il file su disco viene letto una sola volta (`detail::read_file_content`), il suo hash viene confrontato con il `file_content_hash` indicizzato, e il corpo del simbolo viene estratto con `slice_lines` dallo stesso identico buffer (IDX-03). Se i byte su disco differiscono dall'indice, risponde `status: "stale_file_index"` senza restituire righe indovinate o scorrette.
2. **Nessun guessing su ambiguità (PAR-03)**: se `symbol` è un nome bare che compare più volte nello stesso file (overload o metodi omonimi in classi diverse), il tool rifiuta la richiesta restituendo `status: "ambiguous_symbol"` e l'elenco completo `candidates[]` (con `symbol` qualificato, `name`, `symbol_type`, `start_line`, `end_line`), invitando a ripetere con il nome qualificato o con il filtro `symbol_type`.
3. **Stati vuoti distinti**:
   - `symbol_not_indexed`: il file è indicizzato ma non contiene quel simbolo. Riporta `available_symbols[]` (fino a 25 nomi qualificati disponibili).
   - `file_not_indexed`: il file non è presente nell'indice live (es. tombstonato da una scansione o cancellato).
   - `file_unindexable`: il file ha un'estensione non supportata da alcun parser (es. `.txt`, `.json`), con hint di usare `file_content mode source`.
   - `file_index_stale`: il file su disco è stato modificato rispetto all'indice.
4. **Self-healing automatico (DEP-03)**: se il file richiede reindicizzazione (`needs_indexing`), il tool lo ri-parsifica al volo aggiornando l'indice e propagando l'invalidazione ai file dipendenti (`dependents_invalidated`), esattamente come `file_content`.
5. **Protezione token**: il corpo è soggetto a `AI_TOOLS_FILE_CONTENT_MAX_BYTES` come `file_content`. Se troncato, riporta `content_truncated: true`, `content_bytes_total`, `content_bytes_returned` e un hint per completare la lettura.

```json
// Lettura del corpo con nome qualificato
{"jsonrpc":"2.0","id":16,"method":"tools/call","params":{"name":"symbol_source","arguments":
  {"repo_id":"a386c17ff522c568","file_path":"src/engine/indexer.cpp","symbol":"indexer::index_file"}}}
```
Risposta reale:
```json
{"found":true,"status":"ok","path":"src/engine/indexer.cpp","repo_id":"a386c17ff522c568",
 "symbol":"indexer::index_file","name":"index_file","qualified_name":"indexer::index_file",
 "symbol_type":"function","scope":"indexer","start_line":11,"end_line":25,
 "signature":"indexer::UpdateReport indexer::index_file(knowledge_store::KnowledgeStore& store, const std::string& path, const std::string& repo_id)",
 "body_hash":"7e4a1b...","body_hash_verified":true,"match_type":"exact_qualified",
 "symbol_mode":"source","mode_decided_by":"default",
 "content":"indexer::UpdateReport index_file(...) {\n    ...\n}",
 "returned_lines":15,"index_status":"fresh"}
```

```json
// Richiesta ambigua con nome bare
{"jsonrpc":"2.0","id":17,"method":"tools/call","params":{"name":"symbol_source","arguments":
  {"repo_id":"a386c17ff522c568","file_path":"tests/sample.cpp","symbol":"handle"}}}
// → {"found":false,"status":"ambiguous_symbol","candidates":[{"symbol":"Left::handle",...},{"symbol":"Right::handle",...}],
//    "hint":"Several symbols match this name (overload, same name in different scopes). Repeat with one qualified symbol from candidates..."}
```

---

## Test boundary e sicurezza (comportamento verificato)

| Tentativo | Esito |
|---|---|
| `file_content` con `../../etc/passwd` | errore del tool: "Path escapes repository boundary" |
| `execute` senza `repo_id` | errore: richiede repo_id |
| `execute` con `AI_TOOLS_ALLOW_EXECUTE=0` | errore esplicito: il tool è disabilitato (non un fallimento silenzioso) |
| `execute` con `timeout_ms: 1` o `timeout_ms: 9999999` | clamp a 100 / 600000 ms (il clamp è riportato in `limits`) |
| `edit` con `start_line=3,end_line=1` | errore: range invalido |
| `symbol_summary` con `../../etc/passwd` | errore del tool: boundary violato |
| `symbol_summary` con `write` senza `symbol` | errore: write richiede file_path + symbol |
| Tool sconosciuto | errore: "Unknown tool: ..." |
| Richiesta non-JSON | JSON-RPC error `-32600` |
| Metodo inesistente | JSON-RPC error `-32601` |

## Script di smoke-test rapido

```bash
printf '%s\n' \
 '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}' \
 '{"jsonrpc":"2.0","method":"notifications/initialized"}' \
 '{"jsonrpc":"2.0","id":2,"method":"tools/list"}' \
 '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"index","arguments":{"path":"'$PWD'"}}}' \
 | ./build/ai-tools
```

---

## Oltre i tool: Resources e Prompts

Il server espone anche le interfacce MCP **Resources** e **Prompts** (non sono tool, non passano da `tools/call`):

- **Resources** (`resources/list`, `resources/templates/list`, `resources/read`): il contesto del repository — file, riassunti semantici, overview dell'indice — è leggibile come risorsa `repo://<repo_id>/...` senza consumare chiamate di tool. Specifiche complete in [03-moduli.md](03-moduli.md) (layer `resources`) e nel README (sezione *MCP Resources*).
- **Prompts** (`prompts/list`, `prompts/get`): template di workflow pronti (`explain-architecture`, `impact-analysis`, `refactor-symbol`) che il client inietta nella conversazione; ogni template istruisce l'agente a usare gli strumenti indicizzati (index overview, `dependency_graph`, call graph) prima di rispondere. Specifiche in [03-moduli.md](03-moduli.md) (layer `prompts`) e nel README (sezione *MCP Prompts*).

```bash
# Smoke-test prompts
printf '%s\n' \
 '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}' \
 '{"jsonrpc":"2.0","id":2,"method":"prompts/list"}' \
 '{"jsonrpc":"2.0","id":3,"method":"prompts/get","params":{"name":"impact-analysis","arguments":{"target":"src/engine/indexer.cpp"}}}' \
 | ./build/ai-tools
```
