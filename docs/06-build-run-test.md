# 06 — Build, run, test, troubleshooting

## Prerequisiti

| Dipendenza | Versione | nota |
|---|---|---|
| Compilatore C++23 | gcc 13+ (testato con gcc 15) | servono concepts, `std::filesystem` |
| CMake | 3.16+ | |
| libsqlite3 dev | qualunque recente | via pkg-config |
| libssl dev (OpenSSL) | qualunque recente | per SHA-256 |
| pkg-config | | usato da CMake |

Librerie vendorizzate in `third_party/` (nessun download):
- `third_party/tree-sitter/` — runtime tree-sitter statico + header
- `third_party/grammars/{tree-sitter-c,tree-sitter-cpp,tree-sitter-python}/src/` — `parser.c` (e `scanner.c` dove serve) pregenerati
- `third_party/usr/include/` — nlohmann/json
- `third_party/ankerl-unordered_dense/` — mappe hash header-only

## Build

```bash
cmake -S . -B build
cmake --build build -j
```

Target prodotti:
- `build/ai-tools` — il server MCP
- `build/run_tests` — la suite di test aggregata

Target extra: `tree-sitter-c`, `tree-sitter-cpp`, `tree-sitter-python` (librerie statiche delle grammars).

Flag attivi: `-Wall -Wextra -Wpedantic -O2` (Release `-O3`, Debug `-g`).

## Run

```bash
./build/ai-tools        # aspetta JSON-RPC su stdin, risponde su stdout
```

Smoke test (una sessione completa):

```bash
printf '%s\n' \
 '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}' \
 '{"jsonrpc":"2.0","method":"notifications/initialized"}' \
 '{"jsonrpc":"2.0","id":2,"method":"tools/list"}' \
 '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"index","arguments":{"path":"/home/franco/Documents/GitHub/AI-Tools"}}}' \
 | ./build/ai-tools
```

Atteso: risposta `initialize`, niente per la notifica, array di 12 tool, poi `{files_indexed:N, files_total:M, repo_id:"<16hex>", status:"indexed"}`.

Configurazione come server MCP in un client (es. VS Code / Claude Desktop): comando `./build/ai-tools`, trasporto stdio.

## Test

```bash
cmake --build build          # build di run_tests
./build/run_tests            # output PASS/FAIL per asserzione
# oppure
ctest --test-dir build --output-on-failure
```

Suite (registrata in CMake come test `unit_tests`):

| Suite | Copre |
|---|---|
| `run_parser_tests()` (tests/test_parsers.cpp) | estrazione simboli C/C++/CUDA/Python, declaration vs definition, scope, include, call edges, degradazione, end-to-end indexer→store→query |
| `run_store_tests()` (tests/test_store.cpp) | hasher (blocco finale, file grande), store (params, errori), identità repository, isolamento, cache invalidation transitiva, stale detection, re-index incrementale; DEP-01/02 (catene di include transitive, safety cap); **DEP-03** (T-17..T-22): propagazione esterna via `index_file`, ciclo mutuo A↔B, stabilizzazione della full scan su dipendenti visitati fuori ordine, call edge esclusi dalla propagazione file-level; **MCP-03/MCP-04** (T-25..T-27): `read_symbol_source` (corpo di un singolo simbolo verificato per hash su slice da un solo buffer IDX-03/IDX-04, identità qualificata, ambiguità non indovinata con `candidates[]`, separazione stati vuoti `symbol_not_indexed`/`file_not_indexed`/`file_unindexable`, righe pre-SUM-01 con hash misurato `body_hash_verified:false` che si certifica al re-index, esclusione record tombstonati) |
| `run_snapshot_consistency_tests()` (tests/test_snapshot_consistency.cpp) | IDX-03/T-12: `index_snapshot` scrisce hash+simboli+size dallo stesso buffer; re-indicizzo coerente; hash-driven summary revalidation; writer thread che scambia versioni durante `index_file` (nessun accoppiamento hash/simboli di versioni diverse) |
| `run_db_transaction_tests()` (tests/test_db_transactions.cpp) | DB-01/T-08: errori in `index_snapshot` e `COMMIT`, rollback del vecchio indice, invalidazione cache atomica, scansione fallita senza copertura certificata, savepoint annidati, summary atomiche e fault hook |
| `run_symbol_summary_tests()` (tests/test_symbol_summaries.cpp) | SUM-01/T-06: `symbol_summaries` — riassunti indipendenti per simboli dello stesso file, modifica confinata che preserva la sorella, revival hash-driven di un rollback, reindicizzazione invariata che non invalida nulla, ambiguità con candidati (lettura e scrittura), cancellazione di un simbolo, catena header→includer (propagazione DEP-03 + revival + reap di `CacheManager::invalidate`), tombstone IDX-02, hash mai assunto (righe pre-SUM-01 decise dal hash, `body_hash_verified:false`), inventario per-file e repo-wide, rollback DB-01 di una scrittura e di una reindicizzazione (transazione intera, summary intatte), migrazione di un DB pre-SUM-01 (colonne + backfill `qualified_name` per linguaggio, `body_hash` mai backfillato) |
| `run_call_graph_quality_tests()` (tests/test_call_graph_quality.cpp) | PAR-02/PAR-03: fixture C++/Python, exact call-site, `this`, receiver calcolato, overload narrowing/ambiguità, Python spelling-only, precision/recall e baseline legacy `LIKE` |
| `run_tools_tests()` (tests/test_tools.cpp) | tutti i 12 tool via `tools::call_tool`, boundary enforcement, execute, ricerca cross-repo, symbol call graph, interfaccia Resources (`list`/`read`/`templates_list`, errori -32002/-32602, binary reject, traversal, paginazione cursor), server JSON-RPC; **SEC-01/SEC-02** (T-11): terminazione classificata (`signaled`+SIGTERM, `timed_out` con process group reapato e nessun orfano, `spawn_failed`+ENOENT via seam `set_shell_path_for_tests`), clamp `timeout_ms`, stdin `/dev/null`, cap output onesto (`*_truncated` + `*_bytes_total`), kill switch `AI_TOOLS_ALLOW_EXECUTE`; **DEP-03 MCP**: modifica esterna di un header → index mono-file riporta `dependents_invalidated` + hint di copertura, self-heal di `file_content` propaga, `summary` propaga, full scan assesta la catena (0 stale, `index_full`), `symbol_search` trova il simbolo nuovo; **DB-01**: envelope MCP di scansione fallita con causa e copertura non completa; **SUM-01 MCP** (`symbol_summary`): inventario per-file, ambiguità con candidati (lettura e scrittura rifiutata), round-trip qualificato con provenienza e body hash, stati onesti (`no_summary` vs `symbol_not_indexed` vs `stale_symbol_body` con righe live), lista repo-wide attraverso il gate IDX-01, limit/offset, confine path, scritture senza symbol rifiutate; **MCP-03/MCP-04** (T-23..T-27): `file_content` a consumo progressivo (`outline` default economico senza testo file, `metadata`, `signature`, `summary`, `source`, `full`), cap di troncamento configurabile `AI_TOOLS_FILE_CONTENT_MAX_BYTES` con hint resumabile `start_line`, paginazione uniforme `symbols_*`, e il nuovo 12° tool `symbol_source` (lettura corpo singolo simbolo per chiave composta `file_path + qualified_name + symbol_type`, `body_hash` verificato, ambiguità `candidates[]`, cap onesto sul corpo) |

Exit code = numero di asserzioni fallite (0 = tutto verde). Output atteso finale: `ALL TESTS PASSED`.

### Call graph quality (PAR-02/PAR-03)

Il fixture `tests/fixtures/callgraph/` contiene receiver distinti, chiamata implicita `this`, receiver calcolato, un callee il cui nome contiene il testo cercato e un controllo Python. La query bare `execute` ha 5 caller attesi. Il test riproduce la predicate legacy `target_symbol = ? OR target_symbol LIKE ?` sullo stesso indice e confronta TP/FP/FN:

| Query / metodo | TP | FP | FN | Precision | Recall |
|---|---:|---:|---:|---:|---:|
| `execute`, predicate legacy | 5 | 1 | 0 | 0.8333 | 1.0000 |
| `execute`, tier PAR-03 | 5 | 0 | 0 | 1.0000 | 1.0000 |

Il falso positivo legacy è `execute_extra`; il tier bare esatto lo esclude. L'harness verifica inoltre il match esatto di `objectA.execute`, la risoluzione di `this`, l'`indirect_receiver` per il receiver calcolato e lo stato spelling-only di Python.

Isolamento: `run_store_tests`/`run_tools_tests` reimpostano `HOME` su una directory temporanea → non toccano `~/.ai-tools` reale.

## Performance note (misurata su questo repo, 903 file, 37 sorgenti)

| Operazione | Tempo |
|---|---|
| Full index cold | ~2.0 s |
| Re-index incrementale (tutto fresco) | ~0.2 s |
| Suite test completa | < 1 s |

## Troubleshooting

| Sintomo | Causa probabile | Rimedio |
|---|---|---|
| `undefined reference to main` linkando run_tests | `tests/test_main.cpp` non presente al momento della prima configure | `cmake -S . -B build` di nuovo (i test sono GLOB) |
| Tool risponde "Unknown tool" | nome tool errato o typo | `tools/list` mostra i 10 nomi esatti |
| "Path escapes repository boundary" | path fuori dalla root del repo | usare path relativi alla root o assoluti interni |
| `index_status:"stale"` persistente | file modificato ma non re-indicizzato | chiamare `index` con `file_path` o `edit` (re-indicizza da solo) |
| Call graph vuoto per un simbolo | file non ri-indicizzato dopo l'aggiunta della feature call edges | `index` full del repo |
| DB "corrotto"/comportamento strano dopo upgrade | schema legacy con `repo_id` INTEGER | cancellare `~/.ai-tools` e ri-indicizzare |
| ABI mismatch tree-sitter (metadati base, nessun simbolo) | grammars incompatibili col runtime | verificare che `third_party/grammars` siano coerenzi con `libtree-sitter.a` |
| Server non risponde | client usa framing Content-Length con header errati | il server accetta entrambi i framing; verificare `Content-Length` esatto in byte |

## Limitazioni note (vedi anche README root)

1. Call graph: risoluzione statica dichiarata limitata a C/C++/CUDA; non seleziona overload per tipo argomento, non deduce `auto`/typedef/template, non risolve function pointer o chiamate indirette né dispatch oltre basi dichiarate. Python/regex restano spelling-only.
2. CUDA launch `<<<grid,block>>>` non genera call edge.
3. `#ifdef` indicizzati ma non valutati.
4. Template deduction non eseguita.
5. `is_exported` non popolato.
6. Ricerca non full-text sul contenuto.
7. Python via tree-sitter (non AST stdlib).
