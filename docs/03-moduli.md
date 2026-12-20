# 03 — Reference moduli: funzione per funzione

Formato per ogni funzione: **firma** → cosa fa, passo per passo; **ritorna**; **effetti collaterali**; **note**.

---

## `src/main.cpp`

### `int main()`
1. `server::init()` — hook di inizializzazione.
2. `server::run()` — loop del trasporto; ritorna solo quando stdin è chiuso (EOF).
- Ritorna: `0`.

---

## `src/server/server.cpp` — namespace `server`

### `void init()`
Hook vuoto riservato a inizializzazioni globali future. Nessun effetto.

### `std::string handle_request(const std::string& request)`
Processa **un** messaggio JSON-RPC e ritorna la risposta serializzata (o stringa vuota se non serve risposta).
1. `json::parse(request)`; se fallisce → `make_error(-32600, "Invalid request: ...")`.
2. Cattura `id` se presente (usato in ogni risposta).
3. Se manca `method` → stringa vuota (è una notifica/risposta del client).
4. Dispatch per `method`:
   - `"initialize"` → result con `protocolVersion: "2024-11-05"`, `capabilities.tools.listChanged:false`, `serverInfo{name,version}`.
   - `"notifications/initialized"` / `"initialized"` → `""` (notifica).
   - `"ping"` → result `{}`.
   - `"tools/list"` → result `{tools: [12 tool con inputSchema]}` via `tools::list_tools()`.
   - `"tools/call"` → richiede `params.name`; passa `params.arguments` (default `{}`) a `tools::call_tool`; il ritorno del tool (già in forma MCP `{content,isError}`) diventa `result`. Il server aggiunge `structuredContent` (payload JSON completo) e, per non duplicare i byte, sposta i campi bulk (`content`) solo in `structuredContent`, lasciando nel text block i metadati con un marcatore `<field>_omitted`.
   - `"resources/list"` / `"resources/templates/list"` / `"resources/read"` → delegates to `resources::list/templates_list/read` (see the Resources layer below); `resource_error` becomes a JSON-RPC error (`-32602` params, `-32002` not found, `-32603` internal). In `resources/read` the error `data` carries the requested `uri`.
   - `"resources/subscribe"` → `make_error(-32002, "Resource subscriptions are not supported")` (per spec: a non-subscribable resource surfaces as not found).
   - `"prompts/list"` / `"prompts/get"` → delegates to `prompts::list/get` (see the Prompts layer below); `prompt_error` becomes a JSON-RPC error (`-32602` params, `-32002` unknown prompt). In `prompts/get` the error `data` carries the requested `name`.
   - otherwise → `make_error(-32601, "Method not found: ...")`.
- Nota: ogni eccezione interna diventa `-32600`; il server non propaga mai eccezioni al loop (`resource_error` viene catturato prima del fallback generico).

### `void run()`
Loop del trasporto stdio:
1. `std::getline` su stdin; rimuove `\r` finale (CRLF); righe vuote ignorate.
2. Se la riga inizia per `Content-Length:` → framing LSP: estrae N, consuma le righe di header fino alla vuota, legge N byte esatti di body.
3. Altrimenti la riga intera è il messaggio (newline-delimited JSON, MCP stdio).
4. `handle_request(body)`; se la risposta non è vuota: `std::cout << risposta << "\n" << flush`.
- Effetti: legge stdin, scrive stdout. stdout è **solo** JSON-RPC (mai log: corromperebbe il canale).

### Helper anonimi
- `json make_error(int code, const std::string& message, const json& id)` → `{jsonrpc, error:{code,message}, id}`.
- `json make_result(const json& result, const json& id)` → `{jsonrpc, result, id}`.

---

## Layer server resources — namespace `resources`

`src/server/resources.h` + `src/server/resources.cpp` implementano l'interfaccia MCP **Resources**: il contesto del repository (file, riassunti semantici, overview dell'indice) viene esposto come risorsa di protocollo, così i client possono agganciarlo al contesto **senza consumare chiamate di tool**.

### `struct resource_error : std::runtime_error` — `code`
Fallimento del layer risorse con codice JSON-RPC già conforme alla spec: `-32602` (parametri), `-32002` (risorsa non trovata), `-32603` (errore interno). `server.cpp` lo traduce in risposta di errore.

### `json list(const json& params)` → `{resources:[...], nextCursor?}`
1. Risolve il repository_target: `repo_id` esplicito → `lookup_repository`; `path` → repository registrato contenente il path, altrimenti auto-registrazione; altrimenti repository registrato unico; altrimenti modalità "tutti".
2. Enumera (bound a 5.000 risorse, walk con `skip_permission_denied` che salta `.git`, `build*`, `node_modules`, `__pycache__`, `third_party`, `.ai-tools`, `dist`, `venv`):
   - `repo://<repo_id>/index`, `repo://<repo_id>/summary` (solo se un riassunto esiste), un `repo://<repo_id>/file/<rel>` per ogni file regular testuale, un `repo://<repo_id>/summary/<rel>` per ogni file con riassunto valido.
   - in modalità "tutti": anche `repo://registry/index` + enumerazione di ogni repository registrato.
3. Ogni entry è una `Resource` MCP: `uri`, `name`, `title`, `description`, `mimeType`, `size`, `annotations{audience,priority,lastModified}`.
4. Paginazione cursor-based offset numerico (`cursor`, `limit` default 200) → `nextCursor`.

### `json templates_list(const json& params)` → `{resourceTemplates:[...]}`
Sei URI template statici: `repo://{repo_id}/file/{path}`, `repo://{repo_id}/summary/{path}`, `repo://{repo_id}/summary`, `repo://{repo_id}/index`, `repo://registry/index`, `file:///{path}`.

### `json read(const json& params)` → `{contents:[content]}`
1. `uri` obbligatorio (stringa) → altrimenti `-32602`.
2. `parse_uri`: scheme `repo` (authority = `repo_id` o `registry`) o `file` (path assoluto); percent-decoding del path; scheme sconosciuto → `-32002`.
3. `repo://registry/index` → overview dei repository dal registry globale.
4. `repo://<id>/...`: `lookup_repository` (sconosciuto → `-32002`), apre lo store del repo (fallito → `-32603`); path dopo l'authority: vuoto o `index` → overview (file con path relativo + `uri` della risorsa, conteggi simboli/dipendenze, `index_status`); `summary` → riassunto repository; `summary/<rel>` → riassunto del file (non valido → `-32002`); `file/<rel>` → contenuto testo.
5. `read_repo_file`: `guarded_abs` (fuga dal root → `-32002`), file mancante → `-32002`, `is_binary` → `-32002`, testo con cap 1 MiB e marcatore di truncation; `mimeType` via estensione (`text/x-c`, `text/x-c++`, `text/x-python`, `text/markdown`, …).
6. `file:///<abs>`: `weakly_canonical`, poi `owner_of` (repository registrato contenente il path) → nessun owner → `-32002` (con hint); altrimenti stesso handler di `repo://<id>/file/<rel>`.
- Guardie: ogni path relativo URI passa da `guarded_abs` (niente traversal fuori dal root); binary mai esposti; letture limitate a 1 MiB.

### Helper anonimi
- `skipped_dir`, `encode_uri_path`/`decode_uri_path`, `parse_uri`, `iso8601`, `registered_ids`, `resolve`, `owner_of`, `guarded_abs`, `to_rel`, `mime_for`, `make_resource`, `enumerate_repo`, `enumerate_registry`, `page`, `read_repo_file`, `read_repo_summary`, `read_repo_index`, `read_registry_index`.

---

## Layer server prompts — namespace `prompts`

`src/server/prompts.h` + `src/server/prompts.cpp` implementano l'interfaccia MCP **Prompts**: template di workflow pronti che guidano l'agente a basarsi sulla conoscenza indicizzata (index overview, dependency graph, call graph) invece di improvvisare. La capability `prompts: {"listChanged": false}` è dichiarata nella risposta `initialize`.

### `struct prompt_error : std::runtime_error` — `code`
Fallimento del layer prompts con codice JSON-RPC già conforme alla spec: `-32602` (parametri), `-32002` (prompt sconosciuto). `server.cpp` lo traduce in risposta di errore; in `prompts/get` il campo `data` riporta il `name` richiesto.

### `json list(const json& params)` → `{prompts:[...], nextCursor?}`
Elenca i tre template con `name`, `title`, `description` e `arguments[]` tipizzati (`name`, `description`, `required`). Paginazione cursor-based identica a `resources/list` (`cursor`, `limit` default 50, cap 100).

### `json get(const json& params)` → `{description, messages:[...]}`
1. `name` obbligatorio (stringa) → altrimenti `-32602`; prompt sconosciuto → `-32002`.
2. Validazione del contratto argomenti: nome sconosciuto → `-32602` (un typo non viene mai ignorato in silenzio), valore non-stringa → `-32602`, argomento obbligatorio mancante → `-32602`.
3. Render del template in un array di messaggi MCP (`role: "user"` + content block `text`).

### Template
- `explain-architecture` (opz. `repo_id`): purpose, mappa moduli dall'inventario indicizzato, flussi di dipendenze, astrazioni chiave, entry point; ogni claim deve citare un file reale.
- `impact-analysis` (obbl. `target`, opz. `repo_id`): localizzazione del target, dependents (`dependency_graph` direction=in + caller del call graph), blast radius transittivo, classificazione del rischio, piano di verifica.
- `refactor-symbol` (obbl. `symbol`, opz. `intent`, `repo_id`): contratto corrente, lista completa dei caller dall'indice, piano di edit ordinato (albero compilabile a ogni passo), verifiche di coerenza.

### Helper anonimi
- `resolve_repo` (repo_id esplicito → workspace roots → unico repo registrato), `repo_context_block` (blocco di contesto condiviso: identità del repo + istruzioni operative grounded, o istruzione di risolvere il target quando nessun repo risolvibile), `render_explain_architecture`, `render_impact_analysis`, `render_refactor_symbol`, `templates`, `find_template`, `page`.

---

## Layer server tool — namespace `tools`

Il layer tool è separato in quattro file:

### `src/server/tools.cpp` — router
- `std::string list_tools()` → ritorna l'array JSON dei 12 tool con `name`, `description`, `inputSchema` (JSON Schema). Il contenuto è statico e deve restare allineato con il dispatch.
- `std::string call_tool(tool_name, arguments)`:
  1. Costruisce `KnowledgeStore store` e risolve il repository con `resolve_repo(arguments, store)` → `repo_id` (vuoto se non risolvibile).
  2. Se `repo_id` non vuoto: `repository::lookup_repository(repo_id)` → `RepoInfo repo`.
  3. Costruisce `ToolContext{store, repo_id, repo, arguments}` e fa dispatch su un solo `if` per tool verso l'handler in `tools_query.cpp` / `tools_actions.cpp`.
  4. Ritorna sempre un payload MCP: `tool_result(json)` o `tool_error(string)`.

### `src/server/tools_internal.h` — contratto condiviso
- `struct ToolContext { KnowledgeStore& store; const std::string& repo_id; const RepoInfo& repo; const json& arguments; }`.
- Dichiarazioni degli helper condivisi e degli 12 handler (`handle_<tool>(const ToolContext&)`).
- `struct ReadMode { std::string mode; std::string decided_by; };` — risoluzione delle modalità progressive di lettura (MCP-03).

### `src/server/tools_support.cpp` — helper condivisi
- `tool_result(json)` → `{"content":[{"type":"text","text":payload.dump()}],"isError":false}`; `tool_error(msg)` → stessa forma, `isError:true`.
- `resolve_repo(arguments, store)`: con `repo_id` usa `lookup_repository` e apre `info.db_path`; altrimenti con `path` (directory o parent del file) usa `get_or_create_repository`; poi fallback cwd; poi repository registrato unico; altrimenti `""`.
- `guarded_path(repo, file_path)`: assoluto diretto / relativo a `repo.root_path`; `weakly_canonical` (risolve `..`, non richiede esistenza); poi `path_utils::is_within_repository`; ritorna `""` se fuori confine.
- `ensure_repo_indexed(store, repo_id, repo, gate_reason)`: self-healing repo-level (walk limitato, soglia 10.000 file; auto-index sotto soglia, hint `index` sopra).
- `paginate_array(arr, arguments, result, prefix, default_limit)`: aggiunge `<prefix>_total/_returned/_truncated/_next_offset` solo quando il paging si applica.
- `resolve_read_mode(arguments, allowed, default_mode, range_mode)` (MCP-03): regola uniforme di selezione del livello (esplicito → range ⇒ `range_mode` → `default_mode`), ritorna `ReadMode` con `decided_by`.
- `output_byte_cap()` (MCP-03): cap su stdout/file/simbolo letto da `AI_TOOLS_FILE_CONTENT_MAX_BYTES` (default 262144, 256 KiB; <=0 disabilita).

### `src/server/tools_query.cpp` — handler di sola lettura
`handle_repository_search`, `handle_symbol_search`, `handle_file_content`, `handle_symbol_source`, `handle_dependency_graph`, `handle_file_tree`, `handle_code_analysis` (vedi [05-tools.md](05-tools.md) per input/output).

### `src/server/tools_actions.cpp` — handler con effetti
`handle_summary`, `handle_symbol_summary`, `handle_index`, `handle_edit`, `handle_execute`.
- `env_number(name, fallback)` → binding di variabili `AI_TOOLS_EXECUTE_*` (i limiti non arrivano mai dagli argomenti del tool: un client non può indebolire la guardia a cui è soggetto).
- `execute_allowed_by_environment()` → `AI_TOOLS_ALLOW_EXECUTE=0|false|off|no` disabilita `execute` con un rifiuto esplicito (kill switch SEC-01).
- `handle_execute` (SEC-01/SEC-02): clamp di `timeout_ms` (100..600000; può solo abbassare il bound impostato dall'operatore, o estenderlo fino al cap duro), delega a `process_runner::run_shell`, envelope con `termination` classificata (`exit_code` solo per `exited`), `signal`/`signal_name`, `errno`, `limits` ecoati, `*_truncated`/`*_bytes_total`, `hint` operativo e campo `isolation` che dichiara che l'esecuzione è limitata ma non isolata. Niente più `std::system`/`shell_quote`/`make_temp_file` in questo file (la logica è in `utils/process_runner.cpp`).

---

## `src/engine/repository.cpp` — namespace `repository`

### `std::string repo_identity(const std::string& root_path)`
`SHA-256(normalize(absolute(root_path)))` → primi 16 hex char. Deterministica: stesso path → stesso id, sempre.

### `std::string get_db_path(const std::string& root_path)`
`$HOME/.ai-tools/repos/<repo_identity>/knowledge.db` (fallback `/tmp/ai-tools/...` se `HOME` non impostata).

### `RepoInfo get_or_create_repository(const std::string& root_path)`
1. Canonicalizza root; calcola identità e db path.
2. Crea la directory e apre il DB del repo (inizializza lo schema) e vi replica l'identità (`INSERT OR IGNORE` in `repositories`) — così l'indexer può risolvere `repo_id→root_path` dal DB locale.
3. Apre il registry globale `~/.ai-tools/registry.db`.
4. Se il repo esiste → aggiorna `updated_at`, ritorna `RepoInfo` preservando `created_at`.
5. Altrimenti INSERT nuovo.
- `RepoInfo{repo_id, root_path, name, db_path, created_at, updated_at}`; `repo_id` vuoto = fallito.

### `RepoInfo lookup_repository(const std::string& repo_id)`
Apre il registry, `SELECT` per id; se non trovato ritorna `RepoInfo` con `repo_id` vuoto. Calcola `db_path` dal `root_path` memorizzato.

### `bool open_repo_store(const std::string& root_path, KnowledgeStore& store)`
Assicura la directory e apre il DB del repo. Usata dalla ricerca cross-repo.

### `bool repository_exists(const std::string& repo_id)`
`!lookup_repository(repo_id).repo_id.empty()`.

### Static
- `format_timestamp(time_t)` → `"YYYY-MM-DDTHH:MM:SSZ"` (UTC).
- `registry_path()` → `$HOME/.ai-tools/registry.db`.

---

## `src/engine/knowledge_store.cpp` — class `KnowledgeStore`

### `bool open(const std::string& db_path)`
1. No-op se già aperto.
2. `sqlite3_open`; errore → `error_` settato, `false`.
3. PRAGMA: `journal_mode=WAL`, `busy_timeout=5000`, `foreign_keys=ON`.
4. `init_schema()` → crea 6 tabelle + indici `IF NOT EXISTS` (vedi [04-data-model.md](04-data-model.md)).

### `void close()`
`sqlite3_finalize` su ogni statement in cache, `clear` della mappa, `sqlite3_close`. Chiamata anche dal distruttore.

### `sqlite3_stmt* prepare_cached(const std::string& sql)` *(private)*
Cache prepared statement: hit → riuso; miss → `sqlite3_prepare_v2` e memorizzazione. In ogni caso `sqlite3_reset` + `clear_bindings` prima dell'uso. `nullptr` su prepare fallito (con `error_`).

### `int execute(sql, params...)`
Prepara (cache), lega i parametri come testo, `sqlite3_step`, `reset`. Ritorna `SQLITE_OK`/`SQLITE_ROW` o il codice d'errore. Overloads: vector, 1–4 stringhe, e variadic template (`StringConvertible`: stringhe o integrali → convertiti con `to_string`).

### `std::vector<std::vector<std::string>> query(sql, params...)`
Prepara (cache), lega parametri, itera `SQLITE_ROW`; NULL → stringa vuota. `reset` finale. Su errore ritorna risultati parziali con `error_` settato (nessuna eccezione).

### `std::string get_error() const` / `bool is_open() const`
Ultimo messaggio sqlite; stato apertura.

---

## `src/engine/content_hasher.cpp` — namespace `content_hasher`

### `std::string compute_file_hash(const std::string& file_path)`
SHA-256 streaming in blocchi da 4096 byte. **Nota critica**: il ciclo è `while (read(...) || gcount()>0)` per hashare anche l'ultimo blocco parziale. File illeggibile → stringa vuota.

### `std::string compute_string_hash(const std::string& content)`
SHA-256 della stringa. Usata per l'identità dei repository.

### static `to_hex(hash, len)` → 64 hex char minuscoli.

---

## `src/engine/parser.cpp` — namespace `parser`

### `FileMetadata parse_file(path, language[, content])` *(IDX-03)*
Overload con byte-snapshot: `parse_file(path, language, content)` non riapre il file — parser e hash del chiamante descrivono quindi **la stessa versione**. La variante a 2 argomenti legge il file una volta (`detail::read_file_content`; fallito → metadati minimali, nessun crash) e delega all'overload con contenuto.
Dispatch: `c|cpp`→`parse_cpp(path, content)`, `cuda`→`parse_cuda(path, content)`, `python`→`parse_python(path, content)` (anch'essi con overload content e wrapper da-disco); per un linguaggio **dichiarato** nel fallback (`language == "regex"`, PAR-01) percorso fallback:
1. `detail::fill_basic_metadata`.
2. snapshot binario → `return` (nessun simbolo inventato, come nei rami tree-sitter).
3. `detail::regex_extract_symbols` + `regex_extract_dependencies` (pattern basilari, priorità 3).

### `std::string get_language_from_extension(ext)` *(PAR-01: vocabolario unico)*
Unica fonte della domanda "questo file appartiene all'indice?", interrogata dal dispatch del parser, dal walk `indexer::scan_indexable_files()`, dai conteggi di copertura e dal gate di `index_snapshot()`/`index_file()`: non esistono più due elenchi di estensioni che possano divergere (era quella divergenza a rendere il fallback regex irraggiungibile dal flusso ordinario). Tre livelli distinti:
- grammatica tree-sitter: `c`→c; `cpp|cc|cxx|c++|h|hpp|hxx|hh|h++`→cpp; `cu|cuh`→cuda; `py`→python;
- fallback regex dichiarato: `js|jsx|ts|tsx|java|go|rb|rs`→`regex` (estrazioni pattern-based, nessun claim semantico);
- `altro`→`unknown`: nessun parser possiede il file → resta fuori dall'indice (non "linguaggio sorgente non supportato", ma "file che questo indice non possiede": testo, dati, binari).

### `parser::tree_sitter_source_extensions()` / `parser::regex_source_extensions()` / `parser::supported_source_extensions()`
Estensioni in forma `".ext"`. `supported_source_extensions()` è l'unione delle due liste, costruita a partire da esse: un file è indexable esattamente quando la sua estensione è in quell'elenco. Aggiungere un linguaggio al fallback significa aggiungere la sua estensione a `regex_source_extensions()` e a nessun altro posto.

### `parser::detail::read_file_content(path, content)`
Lettura binaria completa del file. `false` se non apribile.

### `parser::detail::fill_basic_metadata(md, path, content)`
- `is_binary`: presenza di `\0` nei primi 8192 byte.
- `line_count`: numero di `\n` (+1 se il file non termina con newline).
- `file_type`: derivato dalla stessa tabella estensione→linguaggio (PAR-01): `header` (estensione cpp e spelling header: h/hpp/hxx/h++/hh), `cuda` (cu/cuh), `source` (qualsiasi linguaggio posseduto, incluso il livello fallback), altrimenti `other`.
- `size_bytes` = dimensione contenuto.

### `parser::detail::regex_extract_symbols(content)`
Per riga, due regex: `(class|struct|interface|enum) Nome` e `(function|def|func|fn) Nome` → `SymbolInfo{name, type, signature=riga, start=end=riga, is_declaration=true}`.

### `parser::detail::regex_extract_dependencies(content)`
Regex `(import|include|require|use|from) <target>` → vettore di target (quote/angle rimosse).

---

## `src/engine/parser/cpp_parser.cpp` — `parse_cpp` + visitor anonimi

### `FileMetadata parse_cpp(file_path[, content])`
1. Lettura + `fill_basic_metadata`; estensione `.c` → grammar tree-sitter-c, altrimenti tree-sitter-cpp. Overload con `content` (IDX-03): nessuna lettura, il parser consuma il snapshot del chiamante; la variante da-disco e' un wrapper read+delega (fallimento lettura → metadati minimali).
2. `is_binary` → ritorna metadati base.
3. Parser/tree RAII (`TsParser`/`TsTree`); ABI mismatch o parse null → metadati base (fallimento isolato).
4. Radice AST → `CppSymbolVisitor::visit(child, "")` per ogni figlio named.
5. `extract_includes(root)`.

### `CppSymbolVisitor`
- `visit(node, scope)` — dispatch per tipo nodo:
  - `namespace_definition` → SymbolInfo(namespace, definition) + visita body con scope `ns` o `parent::ns`.
  - `class|struct|union_specifier` → `emit_type` + visita body con scope `Scope::Type`.
  - `enum_specifier` → SymbolInfo(enum).
  - `function_definition` → `emit_function`.
  - `declaration`, `field_declaration`, `function_declaration`, `prototype_function_declaration` → `emit_declaration`.
  - `template_declaration` → attraversa (visita figli).
  - default → visita figli named.
- `emit_type(node, ts_type, scope)` — nome dal field `name` (anonimi saltati); tipo `class|struct|union`; `is_definition` se ha body.
- `emit_function(node, scope)` — scende la catena di declarator fino a `identifier|field_identifier|operator_name|destructor_name|qualified_identifier|template_function_id`; SymbolInfo(function, definition, signature = testo da inizio a inizio-body); poi `collect_calls(body, caller_qualificato)`.
- `collect_calls(node, caller)` — ricorsione sul body; salta `function_definition` nidificati (la funzione interna possiede i suoi call); su `call_expression` estrae callee via `callee_name` e pusha `SymbolDependency{caller, callee, line}`; continua a scendere (call annidati negli argomenti).
- `callee_name(fn)` — `identifier|qualified_identifier|field_identifier|destructor_name|operator_name|template_function_id` → testo; `field_expression` (`obj.m()` / `obj->m()`) → field `field` (solo il nome metodo).
- `emit_declaration(node, scope)` — testo normalizzato:
  - prototipo funzione (contiene `(` e finisce `;`) → SymbolInfo(function, is_declaration=true, nome prima della parentesi).
  - `typedef`/`using` → SymbolInfo(typedef|using, nome best-effort prima di `=`/`;`).
  - altrimenti → `collect_identifiers` sui declarator → SymbolInfo(variable).

### `extract_includes(node, source, metadata)`
Ricorsione; nodo `preproc_include` → field `path`, rimuove `"`/`<` e `"`/`>` → `metadata.dependencies`.

---

## `src/engine/parser/cuda_parser.cpp` — `parse_cuda`

Overload `parse_cuda(file_path[, content])` come `parse_cpp` (snapshot → nessun riaccesso al file; variante da-disco = wrapper read+delega). Identico a `parse_cpp` con grammar cpp e `CudaSymbolVisitor`:
- `cuda_qualifier(prefix)` — cerca nel testo prima del declarator: `__global__`→`kernel`, `__device__`→`device_function`, `__host__`→`host_function`, `__shared__`→`shared_variable`.
- `emit_function` — come cpp ma con tipo simbolo dal qualificatore (kernel/device/host/function); poi `collect_calls`.
- `declaration` con qualificatore CUDA (parser a volte produce declaration per kernel) → SymbolInfo con tipo dal qualificatore.
- Launch `<<<grid,block>>>` non è un `call_expression` tree-sitter → non genera edge (limitazione documentata).

---

## `src/engine/parser/python_parser.cpp` — `parse_python`

Overload `parse_python(file_path[, content])` come `parse_cpp` (snapshot → nessun riaccesso al file; variante da-disco = wrapper read+delega).
- `class_definition` → SymbolInfo(class, signature da header a body) + visita body con scope `Cls` (o `outer.Cls`).
- `function_definition` → SymbolInfo(function o **async_function** se la signature inizia per `async `); scope children `outer.func`; `collect_calls(body, caller_qualificato)`; poi visita body per def nidificate.
- `decorated_definition` → visita la `definition` sottostante.
- `decorator` → SymbolInfo(decorator, nome con `@`).
- `expression_statement` con `assignment|augmented_assignment|...` → `emit_assignment` (solo target `identifier`; tuple/attribute saltati) → SymbolInfo(variable).
- `extract_imports`:
  - `import_statement` → figli `dotted_name` o `aliased_import` (field `name`) → dependency.
  - `import_from_statement` → field `module_name`; relative `.utils`/`..pkg` → normalizzate a `utils`/`pkg`.
- `collect_calls(node, caller)` — salta `function_definition`/`class_definition` nidificati; su nodo `call` → field `function`: `identifier` o `attribute` (nome dopo l'ultimo `.`) → `SymbolDependency`.

---

## `src/engine/indexer.cpp` — namespace `indexer`

### `bool needs_indexing(store, file_path, repo_id[, out_hash])`
1. `SELECT content_hash, stale, is_deleted FROM files WHERE repo_id=? AND path=?` → vuoto = **true** (mai indicizzato).
2. Record `is_deleted=1` (tombstone IDX-02) → **true**: il file e' tornato su disco, va ri-indicizzato (e il record viene resuscitato).
3. Record `stale=1` → true.
4. Hash corrente (`compute_file_hash`) ≠ hash salvato → true. L'overload con `std::string* out_hash` restituisce l'hash letto da disco ("" se file illeggibile), così il loop di scansione può riusarlo senza rileggere il file (IDX-03).
- Nota: file cancellato da disco → hash vuoto ≠ salvato → true (stale).

### `UpdateReport index_snapshot(store, file_path, repo_id, content, force_propagate=false)` *(IDX-03, DEP-03)*
**Unico punto che scrive la conoscenza derivata di un file e propaga ai dipendenti.** `content` e' il byte-snapshot fornito dal chiamante: `content_hash` (`compute_string_hash`), parsing (`parse_file(path, language, content)`), simboli (`content_hash_at_index`), dipendenze, `size_bytes` (=`metadata.size_bytes`, non `filesystem::file_size`), `line_count` e `is_binary` derivano **tutti dallo stesso buffer**; il file non viene mai riaperto. `last_indexed_at` e `content_verified_at` ricevono lo stesso timestamp di scrittura: il primo registra quando e' stata scritta la conoscenza derivata, il secondo quando il contenuto del buffer e' stato verificato. Gate di estensione/linguaggio prima di usare il contenuto (`unknown` → skip, `skipped_language=true`).
**Gate di supersessione (DEP-03)**: `SELECT content_hash, is_deleted FROM files` — il file e' `changed` se aveva un record e l'hash dello snapshot differisce da quello memorizzato **o** il record era un tombstone (`is_deleted=1` → resurrezione). Se `changed || force_propagate`: `cache_manager::collect_dependents` (BFS transitiva sul grafo inverso, **prima** di qualunque cancellazione). Altrimenti nessuna traversata (counter `propagation_skipped_unchanged`): un re-indicizzo a contenuto invariato non propaga, altrimenti ogni self-heal di lettura pagherebbe una BFS e una catena di due include andrebbe in ping-pong.
**Transazione RAII** con commit esplicito e rollback automatico; gli scope annidati usano savepoint. Un errore di scrittura avvelena lo scope e impedisce il commit di un batch incompleto. La transazione contiene:
- `cache_manager::reap_dependent` per ogni dipendente raccolto (DELETE `symbols` del dipendente, `summaries is_valid=0`, `files stale=1`, **edge conservati** — lazy); ogni statement verificato, **ROLLBACK** di tutta l'invalidazione se una scrittura fallisce (`report.error`).
- `UPDATE files ...` (hash, language, file_type, size, line_count, `last_indexed_at=datetime('now')`, is_binary, `stale=0`) + `INSERT ...` se il record non esiste (`INSERT ... WHERE changes()=0`), mantenendo `file_id` stabile tra re-indicizzi e resuscitando i tombstones.
- re-validazione hash-driven delle summary precedentemente invalidate (hash dello snapshot = hash della summary → `is_valid=1`).
- `DELETE symbols WHERE file_id` + INSERT per ogni simbolo (con `content_hash_at_index`).
- `DELETE dependencies WHERE source_path` + INSERT `include|import`; il target viene **risolto a file reale** se esiste su disco (relative `./x`, `../x` dal parent del file; altrimenti path assoluto o parent) → abilita lookup inversi e invalidazione transitiva. Se il target e' un path risolto che il database conosce come **tombstone** (`is_deleted=1`), l'edge viene **droppato** (non si crea un arco verso un path inesistente).
- `DELETE dependencies WHERE dep_type='call'` + INSERT per ogni `SymbolDependency` con `source_symbol=caller`, `target_symbol=callee` (coda bare), call-site spelling/receiver/kind e, da PAR-03, `call_line`, `arg_count`, `receiver_kind`. La risoluzione resta query-time; colonne nuove NULL non sono backfillate.
- UPSERT `indexing_state` (`last_incremental_at`, status `partial` se non c'e' uno snapshot di copertura, altrimenti preservato). **FS-01**: `files_indexed` **non** viene piu' riscritto per-file — la `COUNT(*)` per-file era O(N²) e rappresentava l'80 % del SQL di una scansione completa (6700 ms su 8352 ms). La colonna resta aggiornata solo dalla scansione completa che certifica la copertura; i lettori che vogliono un numero vivo lo contano (vedi `read_repo_index` in `resources.cpp`).
Ritorna `UpdateReport{ indexed, changed, propagated, truncated, dependents, content_hash, error }`.

### `UpdateReport index_file(store, file_path, repo_id)` *(wrapper, IDX-03, DEP-03)*
1. Estensione → linguaggio; `unknown` → skip (**prima** di leggere: i file non indicizzabili non vengono letti da disco) → `skipped_language=true`.
2. `detail::read_file_content` — **una sola apertura**; fallito → skip (illeggibile, `unreadable=true`).
3. Delega a `index_snapshot(store, file_path, repo_id, content)`: hash, parsing **e propagazione** consumano lo stesso buffer letto qui. La propagazione ai dipendenti e' quindi garantita **per costruzione** in ogni call site (DEP-03), non per disciplina del chiamante.

### `UpdateReport index_dependent_chain(...)` *(DEP-03)*
Chiama `index_snapshot(..., force_propagate=true)`: riconcilia i dipendenti anche quando il contenuto e' invariato (una catena puo' essere gia' stale a meta') e ritorna `report.dependents`.

### `bool has_dependents(...)` *(diagnostico)*
Wrapper sottile: `!cache_manager::collect_dependents(...).empty()`. La BFS duplicata e' stata eliminata (DEP-03).

### `disappeared_files(store, repo_id, files_on_disk)` *(anonima)*
Confronta i record live (`is_deleted=0`) con il walk del filesystem (path canonici): un record la cui forma canonica non compare nel walk **e** il cui path canonico non esiste piu' su disco (guardia: un file non piu' indicizzabile per estensione non e' un file eliminato) → insieme di riconciliazione (IDX-02). Chiave: la **forma memorizzata** (quella riferita da `file_id`, summary ed edge), non quella canonica del walk.

### `mark_dependents_of_deleted(store, tx, repo_id, gone)` *(anonima)*
Per ogni file in `gone`, trova i dipendenti `dep_type != 'call'` ancora presenti nel grafo e li marca `stale=1`, **prima** che gli edge vengano cancellati: se un dipendente includeva un file cancellato, deve essere ri-parserizzato invece di conservare all'infinito simboli e edge derivati da un contenuto inesistente. Le scritture usano la transazione del chiamante; un errore di lettura o scrittura interrompe la riconciliazione senza commit.

### `reconcile_deleted_files(store, repo_id, gone)` *(anonima, IDX-02)*
In **un'unica transazione RAII** con ogni statement verificato e **rollback all-or-nothing** se uno fallisce o il commit fallisce; l'esito include la causa dell'errore:
1. `UPDATE files SET is_deleted=1, stale=0, last_indexed_at=datetime('now')` (tombstone, mantenuto per audit);
2. `DELETE FROM symbols WHERE file_id IN (...)`;
3. `UPDATE summaries SET is_valid=0, invalidated_at=datetime('now') WHERE file_id IN (...)`;
4. `DELETE FROM dependencies WHERE source_path=? OR target_path=?`.
Limitato al `repo_id` corrente; in caso di rollback i record restano live e `repo_coverage()` li segnala come copertura non verificata (mai una falsa claim `full`).

### `FullScanResult index_repository(store, repo_id)`
Restituisce: `ok`, `error`, `files_total`, `files_refreshed`, `files_verified` (file invariati verificati per hash e ri-stampati), `files_reconciled` (tombstone scritti), `dependents_invalidated` (dipendenti marcati stale dalla propagazione dei file cambiati o cancellati), `dependents_refreshed` e `stabilization_passes` (DEP-03). Se una scrittura fallisce, la scansione si ferma, registra `indexing_state.status='failed'` e `last_error`, e non certifica la copertura completa.
1. `SELECT root_path FROM repositories WHERE repo_id=?` (locale al DB del repo).
2. `scan_indexable_files(root, -1)`: walk ricorsivo illimitato, `skip_permission_denied`, solo estensioni possedute dall'indice (`indexable_extension()` delegation a `parser::get_language_from_extension() != "unknown"` — PAR-01: nessuna lista duplicata nell'indexer), skip path contenenti `/build/`, `/.git/`, `/node_modules/`, `/third_party/`. Errore walk → `status='failed'` + snapshot di copertura azzerato (`fail()`).
3. `disappeared_files` calcolato **prima** del loop incrementale.
4. Se l'insieme non e' vuoto: `mark_dependents_of_deleted` (invalidazione) e poi `reconcile_deleted_files` (tombstone transazionale).
5. Per ogni file su disco: `needs_indexing(..., &disk_hash)` → se invariato, aggiornare `content_verified_at` sul record senza ri-parsare (0 letture); altrimenti **una sola** `read_file_content` e `index_snapshot` (budget: 1 lettura per file cambiato, 0 per file invariato — IDX-03). Se l'hash del buffer letto ≠ `disk_hash` il file e' cambiato tra confronto e lettura: **retry bounded di una sola rilettura**; in ogni caso hash e simboli indicizzati derivano dallo stesso snapshot. Lettura fallita → skip (la riconciliazione del punto 4 gestisce il tombstone al prossimo scan). Ogni `index_snapshot` che sostituisce la conoscenza propaga ai dipendenti transitivi (DEP-03): i dipendenti marcati stale al punto 4 (e quelli marcati dalla propagazione dei file cambiati) vengono raccolti in `pending_dependents`. I dipendenti marcati stale al punto 4 vengono ri-parsed qui, ora che il tombstone esiste → i loro edge non puntano piu' al path cancellato.
6. **Passata di stabilizzazione bounded (DEP-03)**: un worklist `std::deque` re-indicizza i dipendenti marcati stale dalla propagazione della scansione stessa, quando il loop principale li ha visitati prima dei loro includer (l'ordine del walk non e' specificato) o quando il walk non li raggiunge. Limitata a `kMaxStabilizationPasses = 4` round e al safety cap sui dipendenti; `dependents_refreshed` conta i ri-parser, `stabilization_passes` i round consumati. Se il bound viene raggiunto, i record restano `stale=1` e la copertura li segnala (mai una falsa claim `full`).
7. UPSERT `indexing_state` con `status='full'`, `files_indexed`, `files_total`, `full_index_covered`, `last_error=NULL`: la copertura certificata da `repo_coverage()`.

### `repo_coverage()` / gate `ensure_repo_indexed()` (IDX-04)
Il walk confronta l'insieme dei file live indicizzati con quello su disco. Per i file presenti, `mtime <= content_verified_at` certifica il fast-path; se mtime e' piu' recente o il marcatore manca, `touched_records()` confronta l'hash corrente con `content_hash`. L'hash uguale e' freshness per contenuto; l'hash differente o non leggibile e' stale. Il controllo hash e' limitato a 2.000 file per verifica. Se una scansione completata resta non fresca, il gate blocca la query con `index_status="index_stale_after_scan"`, un `hint` e i campi diagnostici `index_coverage.touched_files` / `touched_paths`, anziche' restituire un envelope vuoto ambiguo. `coverage_certified_at` espone l'istante della certificazione della copertura.

> Un tombstone non e' conoscenza live: `repo_coverage()` lo conteggia in `tombstoned_records` (separato dai `files_indexed`), e le query symbol/dependency lo escludono. Se il file ritorna su disco, il prossimo re-indicizzo lo resuscita (vedi `index_file`).

---

## `src/engine/cache_manager.cpp` — class `CacheManager`

### `bool is_valid(file_path, current_hash)`
Confronta hash salvato (per path) con quello corrente.

### `InvalidationResult invalidate(file_path, repo_id="")` *(DEP-01/DEP-02)*
- `collect_dependents(store, file_path, repo_id, truncated)`: BFS transitiva **sola lettura** sul grafo inverso (edge `include`/`import`, mai `call`), collected **prima** di ogni cancellazione (DEP-01), visited-guard contro i cicli (DEP-02), safety cap `kMaxDependents=1000` (`truncated`).
- `reap_dependent` sul file modificato e su ogni dipendente: DELETE `symbols`, `summaries SET is_valid=0, invalidated_at=now`, `files SET stale=1` — **senza toccare gli edge** (invalidazione lazy: il grafo resta per scoprire i dipendenti al prossimo accesso).
- Ritorna `InvalidationResult{ success, dependents, truncated, error }`; se il reap o il commit fallisce non dichiara i dipendenti come invalidati. Un `repo_id` vuoto mantiene la legacy path-only scope.

### `std::vector<std::string> collect_dependents(store, file_path, repo_id, truncated)` *(free function, DEP-03)*
BFS condivisa della propagazione: usata da `CacheManager::invalidate()`, `indexer::index_snapshot()` e `indexer::has_dependents()`. Nessuna implementazione duplicata della traversata (DEP-03).

### `reap_dependent(tx, repo_id, path)` *(free function, DEP-03)*
`Reap` condiviso della invalidazione (vedi `invalidate`); tutte le scritture passano dalla transazione del chiamante. L'overload standalone crea una transazione dedicata.

### `void invalidate_transitive(file_path)` *(deprecato)*
Wrapper di compatibilità: `invalidate()` esegue gia' la raccolta transitiva, quindi nessun ordine di chiamata attorno ad esso conta.

### `std::vector<std::string> get_stale_files()`
Per ogni file `is_deleted=0`: hash a disco ≠ hash DB (o file sparito) → stale. I record tombstonati (`is_deleted=1`) non sono piu' files live da invalidare: la loro conoscenza derivata e' gia' stata rimossa dalla riconciliazione IDX-02 di `index_repository()`.

---

## `src/engine/dependency_graph.cpp` — namespace `dependency_graph`

### `std::vector<std::string> get_dependencies(store, repo_id, file_path)`
Edge file-level `out`: `target_path` con `dep_type != 'call'`.

### `std::vector<std::string> get_dependents(store, repo_id, file_path)`
Edge file-level `in`: `source_path` con `dep_type != 'call'`.

### `Traversed get_all_dependencies(store, repo_id, file_path)` / `get_all_dependents(...)`
BFS transitivo rispettivamente sugli archi file-level source→target e sul grafo inverso, con insieme discovered per evitare duplicati/cicli e cap di 10.000 nodi. `Traversed` contiene `paths` e `truncated`, così il tool non presenta una visita troncata come completa.

Le query symbol passano da `call_resolver::query_call_graph`: tier separati e short-circuit (`exact_call_site_spelling`, `qualified_identity`, `bare_exact`, `declaration_resolved`, `base_declared`, `by_tail`, `substring`). `substring` è ultimo e nominato; una query bare non entra nel tier qualificato. Il resolver usa solo simboli live e risolve `this`, receiver con tipo dichiarato, basi dichiarate con visita limitata e arità. Più candidate diventano ambiguità con identità complete, mai una scelta. Python/regex restano spelling-only.

### `call_resolver::query_call_graph(store, repo_id, query, options)`
Unico punto di lettura strutturata del grafo: `CallGraphResult` contiene edge, stato, tier, candidati, ragione unresolved e troncamento. Le facts di risoluzione sono query-time su record live; non persistono dipendenze semantiche cross-file e DEP-03 resta invariato.

### `get_callees` / `get_callers`
Wrapper di formattazione compatibili sopra `query_call_graph`. Mantengono `"symbol (file_path)"`, con `via <receiver>` o `via <base>` quando noto.

### `build_adjacency_list(store, repo_id)`
Mappa `source → [targets]` su tutti gli edge file-level del repo (`ankerl::unordered_dense::map`).

---

## `src/engine/symbol_index.cpp` — namespace `symbol_index`

### `search_symbols(store, repo_id, name, symbol_type="", scope_dir="", file_type="", limit=500)`
Usa FTS5 trigram (`symbols_fts MATCH`) quando il testo ha ≥3 codepoint e il probe trigram lo consente, altrimenti LIKE substring su nome bare o `qualified_name`; filtri opzionali esatti su tipo e `files.file_type` e prefisso di directory; scarta i file tombstoned. `limit` è push-down in SQL (`LIMIT n`, default 500; `≤0` disabilita) per evitare vettori illimitati su match ampi. Il risultato stringa mostra il qualified name quando diverso dal nome bare.

> **Deviazione dal piano**: il piano chiedeva `LIMIT ? OFFSET ?` bindati; il push-down è stato realizzato come letterale SQL (`LIMIT n`) perché `knowledge_store` binda tutti i parametri come testo e SQLite accetta un numerico letterale in LIMIT. OFFSET non è stato aggiunto: la paginazione MCP (`paginate_array`) vive già nel layer tool.

### `get_symbols_by_type(store, repo_id, symbol_type)`
Match esatto su tipo → `"name in path:line"`.

### `get_file_symbols(store, repo_id, file_path)`
Tutti i simboli di un file → `"type name at line N"`.

### `query_symbol_details(store, repo_id, query, symbol_type="")` / `format_symbol_details(regions)`
Per `symbol_search` risolve una sola tier, in ordine: `qualified_name` esatto, nome bare esatto, substring di uno dei due. Torna tutte le occorrenze della tier più forte come `SymbolRegion`; `format_symbol_details` mantiene l'output testuale e mostra la qualified name quando differisce dal nome bare. Il tool riporta `match_mode` e tratta i match substring come approssimativi.

### `list_file_symbol_regions(store, repo_id, file_path)` (SUM-01)
Regioni live dei simboli di un file (Ordinamento `s.start_line, s.symbol_id`; file non tombstoned) → vettore di `SymbolRegion{file_id, file_path, name, qualified_name, symbol_type, scope, start_line, end_line, has_body_hash, body_hash, file_content_hash}`. È la base dell'inventario per simbolo: la scelta se un riassunto è valido vive in `summary_store`, non qui.

### `list_file_symbol_regions_by_path(store, file_path)` (MCP-03)
Overload senza `repo_id` (risoluzione file per percorso assoluto in fallback cross-repo): condivide la stessa proiezione SQL `kRegionColumns` e le stesse regole di filtraggio (`is_deleted=0`) di `list_file_symbol_regions`.

### `find_symbol_regions(store, repo_id, file_path, query, symbol_type="")` (SUM-01)
Match per identità del simbolo, mai per pattern SQL (PAR-03): prima match **esatto** su `qualified_name` (vince sempre, anche con la query vuota); altrimenti match sul nome bare. Più simboli che rispondono → il chiamante deve disambiguare (`ambiguous_symbol`, candidati); match esatto qualificato → un solo candidato. Nessuna Guessing LIKE.

### `inspect_file_index(store, repo_id, file_path)` (MCP-03 / MCP-04)
Ritorna `SymbolFileIndex{has_live_record, indexable, language}`. Distingue chiaramente il caso di file senza record indicizzato ma con estensione parserizzabile da quello con estensione non supportata da alcun parser (`file_unindexable`), permettendo a `symbol_source` e agli altri tool di dare un hint appropriato.

### `read_symbol_source(store, repo_id, file_path, query, symbol_type="")` (MCP-03 / MCP-04)
Ritorna `SymbolSource{ok, staleness, match_type, name, scope, ref, body, candidates}`:
- `SymbolRef{file_path, qualified_name, symbol_type, start_line, end_line, body_hash, body_hash_verified, signature}` definisce l'identità stabile (chiave composta) del simbolo e la sua versione.
- Estrae il corpo del simbolo con budget rigido di 1 lettura disco: legge il file una volta (`detail::read_file_content`), ne calcola l'hash SHA-256 e lo confronta con `file_content_hash` memorizzato (IDX-03/IDX-04). Se non combacia, rifiuta la lettura con `staleness = file_index_stale` (nessuna riga indovinata). Se combacia, effettua lo slice delle sole righe `start_line..end_line` dallo stesso buffer in memoria.
- Ambiguità su nome bare senza match qualificato univoco → `staleness = ambiguous` con `candidates` popolati (mai scelta casuale).
- File senza record o non indicizzabile → `file_not_indexed` o `file_unindexable`.
- Righe pre-SUM-01 (senza `body_hash` persistito nel DB): l'hash viene calcolato live per la risposta ma accompagnato da `body_hash_verified: false`, diventando verificato solo al successivo re-index.

---

## `src/engine/summary_store.cpp` — namespace `summary_store`

### `store_file_summary(store, repo_id, file_path, summary, model_version, prompt_version)`
1. Recupera `file_id` e `content_hash` del file live (se non indicizzato → false).
2. In una transazione DB-01 invalida le righe valide precedenti e inserisce il nuovo claim con `model_version`, `prompt_version`, `verification_state="unverified"`, `created_at` e `is_valid=1`.

### `get_file_summary(store, repo_id, file_path)`
La riga è servita solo se `is_valid=1`, il suo `content_hash` coincide con quello del record file live **e** l'hash dei byte su disco coincide con l'indice. Le righe reaped con anchor corrente rispondono `summary_invalidated` e restano non servite finché una reindicizzazione non le riabilita; un anchor diverso risponde `stale_file_content`. Il risultato `FileSummaryInfo` conserva hash, provenienza e timestamp anche quando il testo non è servito.

### `store_repo_summary` / `get_repo_summary`
Riassunti repository-level con sentinella `file_id=0` e `content_hash=knowledge_revision`, mai `repo_id`. `indexer::repo_knowledge_revision()` calcola SHA-256 su una serializzazione canonica dei record `files` live ordinati per path e hash; una scansione che aggiorna solo `content_verified_at`, i flag stale o le dipendenze senza cambiare i record file non muove la revisione. Aggiunta, modifica o tombstone di file la cambia; nessun record live produce revisione vuota e la scrittura è rifiutata. La misura avviene a ogni lettura/scrittura, senza `ensure_repo_indexed()`: `index_coverage` accompagna la revisione e segnala separatamente quanto l'indice corrisponde al disco. Una claim di un'altra revisione risponde `stale_repository_knowledge` senza servirne il testo; tornando a una revisione storica, il claim corrispondente rivive.

### `namespace summary_status`
Stati comuni di file/repository: `ok`, `no_summary`, `stale_file_content`, `stale_repository_knowledge`, `summary_invalidated`, `no_indexed_records`, `file_not_indexed`, `storage_failure`, `read_failed`. I fallimenti di query non vengono confusi con una ricerca senza righe; il testo superseduto o invalidato non viene restituito.

Le righe `summaries` conservano `model_version`, `prompt_version`, `verification_state` (inizialmente `unverified`) e `created_at`; la migrazione aggiunge le colonne mancanti senza inventare provenienza per righe legacy. Un anchor legacy `content_hash=repo_id` viene segnalato stale e non servito.

### Stato di una lettura per simbolo (SUM-01)
`namespace symbol_status` — ogni valore è uno stato reale, mai la stand-in di un altro (lezione IDX-04 applicata alla conoscenza): `kOk="ok"`, `kNone="no_summary"`, `kStaleBody="stale_symbol_body"`, `kStaleFile="stale_file_index"`, `kAmbiguous="ambiguous_symbol"`, `kNotFound="symbol_not_indexed"`, `kNoFile="file_not_indexed"`.

### `get_symbol_summary(store, repo_id, file_path, symbol, [symbol_type,] out)` (SUM-01)
1. Risolve il simbolo via `symbol_index::find_symbol_regions` (nome qualificato o bare univoco; ambiguità → `candidates[]`).
2. Verifica il file su disco **in questo momento** (sonda fresca per ogni chiamata pubblica — la freschezza non è mai ricordata da una risposta precedente, IDX-04): hash del file live ≠ `region.file_content_hash` → `kStaleFile`.
3. Hash live del corpo: `symbols.body_hash` se presente; altrimenti slice delle righe live del file (sicuro solo perché l'hash del file combacia). Righe pre-SUM-01 senza hash memorizzato sono decise dal hash, mai assunte valide.
4. Testo servito solo se `is_valid=1` **e** il `body_hash` della riga == hash live del corpo (validità doppia). Una riga INVALIDA viene comunque letta per distinguere `no_summary` da `stale_symbol_body`.
Ogni chiamata costruisce una sola sonda sul disco e la riusa dentro la stessa chiamata (l'inventario di un file costa un solo passaggio di hash).

### `store_symbol_summary(store, repo_id, file_path, symbol, symbol_type, summary, model_version, prompt_version, out)` (SUM-01)
Testo vuoto → false. Risolve il simbolo (false con `out.status` su ambiguità/non indicizzato), poi in **una transazione** (`Transaction tx`, DB-01): invalida le righe valide precedenti dell'identità e INSERT ... ON CONFLICT `(file_id, symbol_key, symbol_type, body_hash) DO UPDATE` (re-write idempotente per versione; `verification_state="unverified"`). Un fallimento = nulla applicato, il chiamante deve riporta `stored:false` con il motivo.

### `list_symbol_summaries(store, repo_id, file_path)` (SUM-01)
Inventario per-file: regioni live + una query delle righe riassunto (più recente prima, dedup per identità in memoria) + verifica hash per regione → `SymbolSummaryRow{region, has_valid_summary, has_stale_summary, summary_text, provenienza}`. Vuoto ≠ 'niente qui': controllare `store.last_query_failed()`.

### `list_repo_symbol_summaries(store, repo_id)` (SUM-01)
JOIN singolo `symbol_summaries ⨝ symbols ⨝ files` sull'identità (stessi `(symbol_key, symbol_type, body_hash)`, file live non tombstoned). Non verifica il disco: chiamabile solo dietro il gate di copertura `ensure_repo_indexed()` (IDX-01), che è ciò che certifica che l'indice descrive il repository com'è su disco. `has_stale_summary` distingue la riga il cui join con il simbolo live combacia ma è stata invalidata da una reindicizzazione e non riattivata (`is_valid=0`) da una riassunto pienamente utilizzabile (`has_valid_summary`).

---

## `src/utils/process_runner.cpp` — namespace `process_runner` (SEC-01/SEC-02)

Modulo di esecuzione shell limitata che sostituisce il vecchio `std::system` inline del layer tool.

- `Options { cwd, timeout_ms (default 120000), max_output_bytes (default 262144), memory_mb / cpu_seconds / max_file_mb (0 = non applicati), max_open_files (default 4096) }`.
- `Report { termination, exit_code, signal_no/signal_name, errno_value/errno_message, hint, stdout_text/stdout_bytes_total/stdout_truncated, stderr_..., duration_ms }`.
- `run_shell(command, options)`: `mkstemp`+`unlink` (cattura tramite fd, invisibile e non prevedibile); pipe `FD_CLOEXEC` di handshake — il figlio la chiude implicitamente con `exec` riuscito (il parent legge EOF = comando avviato), una `exec`/`chdir` falliti ci scrivono l'errno (il parent legge un int = `spawn_failed`); `fork` → nel figlio `setpgid(0,0)`, `chdir(cwd)`, `setrlimit` (min con l'hard limit esistente: il processo può solo stringere), `dup2` (stdin `/dev/null`, 1/2 sui fd di cattura), `execv(shell, {shell,-c,command})`; nel parent `waitpid(WNOHANG)` con polling ~10 ms fino al deadline, scaduto il quale `kill(-child, SIGKILL)` (process group intero, nessun orfano) + `waitpid`. `read_capture`: restituisce al più i primi `max_output_bytes` byte, riporta sempre la dimensione reale (`*_bytes_total`) e il flag `*_truncated`. `EINTR` riprovato ovunque.
- Classificazione SEC-02: `WIFSIGNALED` → `signaled` (+ `signal_name_of`, `WCOREDUMP` dove disponibile); `WIFEXITED` → `exited` (`WEXITSTATUS` letto **solo** qui); nessuna osservazione (`waitpid` in errore) → report onesto `spawn_failed`, mai uno status inventato.
- `set_shell_path_for_tests(path)`: hook deterministica (analogo di `set_sql_fault` di DB-01) per riprodurre un fallimento di `exec` senza dipendere dallo stato macchina.
- Piattaforma: POSIX solo (Linux/macOS). Nessuna nuova dipendenza esterna.

---

## `src/utils/worker_pool.cpp` — namespace `worker_pool`

Pool di thread a dimensione fissa per lo stage CPU-bound della pipeline di indicizzazione.

- Contratto deliberato a costo zero: `using TaskFn = void (*)(void* ctx, int task_index)` — puntatore di funzione nudo + contesto `void*`, mai `std::function` o membro bound. Nessuna allocazione heap per task, nulla può lanciare attraverso il confine del pool.
- `Pool(int requested_size = 0)`: dimensione da `AI_TOOLS_INDEX_WORKERS`, altrimenti `hardware_concurrency()`. Size ≤ 1 = esecuzione inline: `run()` esegue i task in ordine di indice sul chiamante (risultati identici, deterministici — è l'escape hatch su cui si basano i test di equivalenza). `parallel()` dice se i thread esistono davvero.
- `run(task_fn, ctx, n_tasks)`: ogni task riceve il proprio indice e scrive SOLO nel proprio slot di risultato (il vettore è preallocato dal chiamante). I worker non toccano mai lo store SQLite: il pool parallelizza read/hash/parse, ogni scrittura resta sul thread chiamante. `run()` non lancia: un task che fallisce registra il fallimento nel proprio slot.

## `src/engine/text_search.cpp` — namespace `text_search`

Helper per la ricerca FTS5 trigram con fallback LIKE.

- `literal_trigram_query(text)`: il MATCH trigram di SQLite FTS5 tratta l'input come linguaggio di query; quotare come frase (raddoppiando le virgolette interne) protegge punteggiatura e operatori mantenendo il match per substring del testo fornito dall'utente.
- `can_use_trigram(store, text)`: true solo con ≥3 codepoint AND probe trigram del store superato (la sonda `temp._ai_tools_fts_probe` viene fatta una volta sola e memorizzata in `supports_fts_trigram_`). Query corte e build SQLite senza tokenizer restano sul percorso LIKE esistente.

## `src/engine/parser/ts_parser_cache.cpp` — `parser::thread_parser`

Cache thread-local dei parser tree-sitter.

- Creare un `TSParser` per file era la forma di ogni parser; sulla pipeline parallela lo stesso parser viene riusato su migliaia di file, quindi l'allocazione è sollevata dal percorso per-file. Un parser per thread per linguaggio, riusato su ogni parse di quel thread.
- `thread_parser(language)`: il parser del thread chiamante configurato per `language`, o `nullptr` quando l'ABI del linguaggio non combacia (il chiamante degrada con grazia, esattamente come un `ts_parser_set_language` fallito). Gli `TSLanguage` delle grammars statiche sono read-only e condivisibili tra thread; solo lo stato `TSParser` è thread-local.

## `src/utils/path_utils.cpp` — namespace `path_utils`

### `bool is_within_repository(repo_root, path)`
`weakly_canonical` di entrambi (no eccezioni, usa `error_code`); verifica `path` inizia per `root` **e** il carattere successivo è `/` (oppure uguaglianza) → `/repo2/x` non è dentro `/repo`.

### `resolve_path`, `get_absolute_path`, `file_exists`, `get_extension`, `get_basename`, `normalize_path`
Utility path: join con root, `std::filesystem::absolute`, ifstream `.good()`, estensione dopo l'ultimo `.` (senza punto), nome dopo l'ultimo `/`, path normalizzato.

---

## `src/utils/file_utils.cpp` — namespace `file_utils`

### `read_file(path)`
Lettura binaria completa (seek end → size → read).

### `write_file(path, content)`
Scrittura binaria completa; `false` su errore.

### `slice_lines(content, start_line, end_line = -1)`
Taglia 1-based inclusiva di un buffer già letto: righe `[start,end]`, esclude il newline terminale di `end_line`; `end_line<0` = fino alla fine; `start_line` oltre il contenuto → `""`. Usata da SUM-01 per calcolare `body_hash` dallo stesso snapshot dei simboli (nessuna riapertura del file, IDX-03).

### `get_file_size`, `get_modification_time`
`filesystem::file_size`; conversione `file_time` → `system_clock` (C++20).

### `read_lines(path, start_line=1, end_line=-1)`
Vettore di righe 1-based; `end_line=-1` = fino alla fine; si ferma oltre `end_line` (early break).

### `is_binary(path)`
Byte `\0` nei primi 1024.

### `walk_directory(dir, follow_symlinks=false)`
Ricorsione manuale: file raccolti; directory saltate se hidden (`.git`, `.venv`, ...) o note (`build`, `node_modules`, `__pycache__`, `venv`, `.tox`).

---

## `tests/` — struttura dei test

- `test_main.cpp::main()` — esegue `run_parser_tests()`, `run_store_tests()`, `run_tools_tests()`, `run_text_search_tests()`, `run_index_parallel_tests()`; exit code = numero di asserzioni fallite.
- `test_parsers.cpp` — fixture temporanei; verifica extraction simboli (namespace/class/struct/enum/function, declaration vs definition, scope), include, call edges C++/Python, CUDA kernel/device, degradazione (file mancante, AST rotta, linguaggio sconosciuto), end-to-end indexer→store→query→modifica→stale→re-index.
- `test_store.cpp` — hasher (blocco finale parziale, file grande, mancante), KnowledgeStore (params, binding integrali, query errata), repository (identità stabile, isolamento, registry), cache/indexer (transitive invalidation, stale via hash, call edges persistiti, skip `build/`, re-index incrementale "solo il file cambiato").
- `test_tools.cpp` — ogni tool via `tools::call_tool` con unwrap del payload MCP; boundary rejection; range invalidi; execute con exit code; ricerca cross-repo; symbol callers/callees; server JSON-RPC (initialize, tools/list, tools/call, -32601, notifiche, -32600); SEC-01/SEC-02 (T-11): `termination` classificata (`exited`/`signaled`+SIGTERM/`timed_out`+SIGKILL senza orfani/`spawn_failed`+ENOENT via `set_shell_path_for_tests`), `exit_code` solo per `exited`, clamp `timeout_ms`, stdin `/dev/null`, cap output con `*_truncated`/`*_bytes_total`, kill switch `AI_TOOLS_ALLOW_EXECUTE`.
- `test_text_search.cpp` — quoting trigram (`literal_trigram_query`), join FTS, esclusione tombstone, fallback LIKE forzato via `set_sql_fault("CREATE VIRTUAL TABLE temp._ai_tools_fts_probe", SQLITE_ERROR)`.
- `test_index_parallel.cpp` — fixture con fogli/gerarchia di directory; indicizzazione con `AI_TOOLS_INDEX_WORKERS=1` vs `4`; confronto righe normalizzate di files/symbols/dependencies/indexing_state e di `dependents_invalidated` → equivalenza parallelo vs seriale.
