# Migliorie server MCP `ai-tools` — piano di intervento

Deriva dalla sessione di test del 2026-11-28: tutti i 10 tool MCP exercitati sul repo stesso (`repo_id: a386c17ff522c568`, 61 file, `index_full`). Test integrati: `ALL TESTS PASSED`.

Priorità: **P1 =blocks Autonomous agent use**, P2 = degrado/quality-of-life, P3 = polish.

---

## P1 — `edit`: editing rigido e rischioso

**Problema.** `edit` è sostitutivo letterale su un intervallo di righe `[start_line, end_line]`. Senza validazione del contenuto, senza diff in output, senza rollback. Nella sessione di test ha prodotto tre errori distinti (riga cancellata, righe duplicate, header di funzione cancellato) e sono servite 4 edit + 3 letture per ripristinare l'originale. Un edit rotto passa comunque i test (duplicati innocui nel caso testato) e l'indice symbols si degrada in modo silenzioso (vedi punto P1-b).

**Modifiche proposte.**
- [ ] Modalità content-based: accetta `old_string`/`new_string` (esatti) come alternativa a line-range; fail chiaro su match ambiguo o assente.
- [ ] Output della diff risultante (unified, U3) nella risposta del tool.
- [ ] `dry_run: true` opzionale: mostra la diff senza applicare.
- [ ] Guardia: se `start_line..end_line` non corrisponde a un simbolo coerente (tag match con l'indice tree-sitter), warning nella risposta.

## P1 — Propagazione invalidation su header/dipendenze non osservata

**Problema.** After editing `src/engine/summary_store.cpp`:
- `dependency_graph(direction: "in")` su `summary_store.h` ritorna `dependents: []`, despite summary_store.cpp e main.cpp includendolo.
- Ogni edit reportizza `dependents_invalidated: 0`, despite i file che includono l'header.

**Modifiche proposte.**
- [ ] Popolare gli edge include/import inversi (header → includer) nell'indice; oggi sembra risolti solo in direzione `out`.
- [ ] Estendere la propagazione a includer e verificabili transitivamente nella risposta di `edit` (conta, non solo lista).
- [ ] Test in `tests/test_snapshot_consistency.cpp` che asserisca che una modifica a un header invalida i summaries/cache dei file che lo includono.

## P1-b — Indice symbols degrada silenziosamente su contenuto rotto

**Problema.** Dopo un edit marcio, `file_content` mostrava simboli top-level inventati (`probe_file` a riga 252, `query` a 259, `size` ×2): call-site promossi a simboli perché il parser tree-sitter incontra codice sintatticamente rotto. `index_status: "fresh"` dava falsa fiducia.

**Stato (PAR-03, parziale).** Il parser non emette dichiarazioni o basi da un sottoalbero con `ERROR`/`MISSING`; i call-site restano spelling-only e non vengono promossi a risoluzioni dichiarate. Diagnostica dettagliata `parse_diagnostics` e `index_partial` restano aperti.

**Modifiche proposte.**
- [ ] Esporre i flag `ERROR`/`MISSING` in `parse_diagnostics` con riga.
- [x] Non derivare tipi o basi da sottoscheletri con errore.

## P2 — Scope dei simboli privati in anonymous namespace

**Problema.** Simboli in `namespace {}` interno a `namespace summary_store` producono qualificazioni malformate: `summary_store::::Probe` (doppio separatore vuoto per lo scope anonimo) e `symbol_type: namespace` con `name: ""`. Difficili da usare come input `symbol` in `symbol_summary`.

**Stato (PAR-03, minimo).** Scope anonimo serializzato con marker deterministico `<unnamed>` (es. `summary_store::<unnamed>::Probe`); il matching non collassa più sullo scope globale.

**Modifiche proposte.**
- [x] Nomenclatura deterministica per scope anonimi.
- [x] I candidati usano lo stesso marker nello scope qualificato.

## P2 — Paginazione incoerente

**Problema.**
- `repository_search` con `offset` fuori range: ritorna array vuoti con `total: 0` e `files_truncated: false` — nessun segnale che l'offset è invalido (il totale reale andrebbe comunque riportato).
- `file_tree` ed `execute`: nessun supporto di offset/cap/truncation esplicita.

**Modifiche proposte.**
- [ ] Restituire sempre `files_total`/`symbols_total` reali anche quando l'offset è fuori range, più `offset_out_of_range: true`.
- [x] In `execute`, troncare stdout/stderr con limite dichiarato e flag `truncated: true` + `stdout_bytes_total`. **(risolto con SEC-01: cap da `AI_TOOLS_EXECUTE_MAX_OUTPUT_BYTES` (default 262144), `stdout_truncated`/`stderr_truncated` + `stdout_bytes_total`/`stderr_bytes_total` reali — vedi [05-tools.md](05-tools.md) §7).**

## P2 — `repo_id` non ispezionabile

**Problema.** Non esiste un tool per elencare i repo registrati. La risoluzione implicita (`path` / workspace roots / cwd) ha prodotto confusione: sessione corrente `a386c17ff522c568`, test interni vedono `f13dbf317ec78dac` per lo stesso workspace fisico. Impossibile per un agente verificare su quale repo sta operando.

**Modifiche proposte.**
- [ ] Tool `list_repos`: ritorna per ogni repo `repo_id`, `root_path`, `index_coverage`, `last_full_index_at`, `files_total`.
- [ ] Includere `repo_id` + `root_path` nella risposta di ogni tool (già presente in alcuni, mancante in `summary` write e `edit`).

## P2 — `verification_state` scrive ma non si raggiunge mai

**Problema.** Ogni `symbol_summary` scritta riporta `verification_state: "unverified"` e non esiste modo di portarla a "verified". O è dead field o manca il tool.

**Modifiche proposte.**
- [ ] `symbol_summary` con `verify: true` (marca verified dopo letura del corpo da parte del writer), oppure documentare nel tool description il flusso atteso.
- [ ] Se il campo è reserved, esporlo come `null`/assente invece di `"unverified"` ripetuto su ogni scrittura.

## P3 — `explain` sulla staleness

**Problema.** Quando un summary è `stale`, l'agente riceve due hash grezzi (stored vs live) senza spiegazione.

**Modifiche proposte.**
- [ ] In `symbol_summary` read con stato stale, aggiungere `stale_reason`: corpo modificato (righe ×→y), simbolo spostato, file non più indicizzato, DB query fallita — già distinti internamente da `symbol_status::{kStaleBody,kStaleFile,kNone}`.

## P3 — Latenza non trasparente

**Problema.** Solo `execute` ha `duration_ms`. Gli altri tool (incluso il primo `index` full-scan) non espongono tempi; impossibile capire dove si concentra il costo.

**Modifiche proposte.**
- [ ] Campo `duration_ms` uniforme in tutte le risposte dei tool.

---

## Verdetto sintetico della sessione di test

| Area | Stato |
|---|---|
| Lettura (index, search, symbol search, call-graph, summaries) | Pronto all'uso; superiore a grep come densità informativa |
| call-graph per simbolo (`symbol_search` callers) | Funziona, usato con successo su `store_symbol_summary` |
| Invalidation per simbolo dopo edit | Funziona (chirurgico: `get_symbol_summary` → `stale`, altri → `valid`) |
| Invalidation transitiva via header | Non osservata — da verificare/sistemare (P1) |
| `edit` autonomo | Non sicuro per un agente senza guardie (P1) |
| Build/test (`execute`) | Solido e limitato (vedi la nota SEC-01): timeout con kill del process group, `setrlimit`, cap di output, `termination` classificata. Resta **non isolato**: i comandi girano con i privilegi del processo server |
