# 02 — Call Graph: da `main()` fino in fondo

Questo documento è la mappa di navigazione del codice. Ogni albero mostra **chi chiama chi**, livello per livello, fino alle funzioni foglia (quelle che non chiamano altro codice del progetto). Linee verticali = chiamata diretta. `→ valore` indica cosa ritorna la foglia.

Legenda:
- `ns::funzione()` — chiamata; il namespace dice in che file si trova
- `[foglia]` — non chiama altro codice interno
- `⟲` — chiamata ricorsiva
- `(cond)` — chiamata condizionale

---

## 1. Vista d'insieme (livello 0)

```
main()                                    src/main.cpp
├── server::init()                        src/server/server.cpp        [foglia]
└── server::run()                         src/server/server.cpp
    └── server::handle_request()          (una volta per messaggio in stdin)
        ├── server::make_result()         [foglia]
        ├── server::make_error()          [foglia]
        ├── tools::list_tools()           [foglia: costruisce JSON statico]
        ├── resources::list() / templates_list() / read()   ← interfaccia MCP Resources
        │   ├── repository::lookup_repository() / get_or_create_repository()
        │   ├── summary_store::get_repo_summary() / get_file_summary()
        │   ├── file_utils::read_file() / is_binary()
        │   ├── path_utils::is_within_repository() (guardia confine)
        │   └── knowledge_store::KnowledgeStore (query)
        └── tools::call_tool()            ← il vero cuore del sistema
            ├── repository::lookup_repository() / get_or_create_repository()
            ├── (per ogni tool) handler inline in call_tool
            │   ├── indexer::*            (index)
            │   ├── parser::*             (tramite indexer)
            │   ├── symbol_index::*       (search/symbol_search)
            │   ├── dependency_graph::*   (dependency_graph)
            │   ├── summary_store::*      (summary)
            │   ├── cache_manager::*      (edit)
            │   ├── file_utils::* / path_utils::*
            │   └── knowledge_store::KnowledgeStore (query/execute)
            └── tools::tool_result() / tool_error()   [foglia]
```

---

## 2. Il trasporto: `main → run → handle_request`

```
main()
├── server::init()                        [foglia] — hook di inizializzazione (oggi vuoto)
└── server::run()
    ├── std::getline(std::cin, line)      loop: una riga = un messaggio
    ├── (se riga inizia per "Content-Length:")
    │   ├── std::stoi(...)                parsing header
    │   ├── std::getline(...)             scarta header fino a riga vuota
    │   └── std::cin.read(body, N)        legge body esatto
    ├── server::handle_request(request)
    │   ├── json::parse(request)          [foglia]
    │   ├── method == "initialize"
    │   │   └── server::make_result(result, id)      [foglia]
    │   ├── method == "notifications/initialized" → ""   [nessuna risposta]
    │   ├── method == "ping" → make_result({}, id)
    │   ├── method == "tools/list"
    │   │   ├── tools::list_tools()       [foglia] ritorna JSON array di 12 tool
    │   │   └── make_result({tools: [...]}, id)
    │   ├── method == "tools/call"
    │   │   ├── tools::call_tool(name, arguments)     → vedi §4
    │   │   └── make_result(parsed, id)
    │   └── altrimenti → make_error(-32601, ...)
    └── std::cout << response << "\n"     (solo se risposta non vuota)
```

`handle_request` cattura **ogni** `std::exception` e ritorna `make_error(-32600, ...)` — il server non crasha mai su input malformato.

---

## 3. Risoluzione repository (comune a quasi tutti i tool)

```
tools::call_tool()
└── tools::resolve_repo(arguments, store)          [helper anonimo in tools.cpp]
    ├── (se arguments.repo_id)
    │   ├── repository::lookup_repository(repo_id)
    │   │   ├── knowledge_store::KnowledgeStore::open(registry.db)
    │   │   │   └── KnowledgeStore::init_schema()
    │   │   │       └── KnowledgeStore::execute(...) ×N   (CREATE TABLE/INDEX IF NOT EXISTS)
    │   │   ├── KnowledgeStore::query("SELECT ... WHERE repo_id = ?")
    │   │   └── repository::get_db_path(root_path)
    │   │       └── repository::repo_identity(root_path)
    │   │           ├── path_utils::normalize_path()      [foglia]
    │   │           ├── std::filesystem::absolute()        [foglia]
    │   │           └── content_hasher::compute_string_hash()
    │   │               └── content_hasher::to_hex()      [foglia]
    │   └── KnowledgeStore::open(info.db_path)            (apre il DB del repo)
    └── (altrimenti, se arguments.path)
        ├── std::filesystem::is_directory(path)           [foglia]
        ├── repository::get_or_create_repository(root)
        │   ├── path_utils::normalize_path(absolute(root))
        │   ├── repository::repo_identity(canonical)
        │   ├── repository::get_db_path(canonical)
        │   ├── KnowledgeStore::open(db_path)             crea il DB del repo
        │   │   └── init_schema()
        │   ├── (replica identità nel DB del repo: INSERT OR IGNORE repositories)
        │   ├── KnowledgeStore::open(registry.db)         registry globale
        │   ├── registry.query(...) → (esistente? UPDATE updated_at)
        │   └── (nuovo? registry INSERT) → RepoInfo
        └── KnowledgeStore::open(info.db_path)
```

**Invarianti**: dopo `resolve_repo`, `store` è il database **del repository corretto** e `repo_id` è non vuoto. Se la risoluzione fallisce, i tool che richiedono repo rispondono `tool_error`.

---

## 4. Tool `index` → il cammino di indicizzazione completo

```
tools::call_tool("index", args)
├── (con file_path)
│   ├── tools::guarded_path(repo, file_path)
│   │   ├── std::filesystem::weakly_canonical(candidate)  [foglia]
│   │   └── path_utils::is_within_repository(root, abs)   [foglia]
│   └── indexer::index_file(store, abs_path, repo_id)        [wrapper, IDX-03]
│       ├── path_utils::get_extension(path)               [foglia]
│       ├── parser::get_language_from_extension(ext)      [foglia]
│       ├── (unknown → return, file saltato — gate PRIMA della lettura)
│       ├── parser::detail::read_file_content(path, content)  [foglia, UNICA lettura]
│       └── indexer::index_snapshot(store, path, repo_id, content)   → vedi §5
│           ├── parser::get_language_from_extension(ext)  [foglia, gate difensivo]
│           ├── content_hasher::compute_string_hash(content)   [hash dello snapshot]
│           │   └── content_hasher::to_hex()                 [foglia]
│           ├── KnowledgeStore::query(SELECT content_hash, is_deleted FROM files ...)  [gate di supersazione]
│           ├── (hash snapshot == hash memorizzato e record non tombstono → unchanged: nessuna BFS, nessun reap)
│           ├── (changed o force_propagate →) cache_manager::collect_dependents(store, path, repo_id, truncated)
│           │   └── BFS grafo inverso dep_type != 'call' (visited + cap kMaxDependents)   [DEP-01/DEP-02]
│           ├── parser::parse_file(path, language, content) → vedi §5
│           ├── (size_bytes = metadata.size_bytes del snapshot, niente stat separata)
│           ├── KnowledgeStore::Transaction tx(store, "index_snapshot")
│           ├── per ogni dipendente raccolto: cache_manager::reap_dependent(tx, repo_id, path)
│           │   ├── tx.exec(DELETE symbols WHERE file_id IN ...)   [DEP-03]
│           │   ├── tx.exec(UPDATE summaries SET is_valid=0 ...)
│           │   └── tx.exec(UPDATE files SET stale=1 ...)   (edge conservati)
│           ├── KnowledgeStore::execute(UPDATE files ...)/INSERT ... WHERE changes()=0
│           │   └── KnowledgeStore::prepare_cached(sql)       [foglia sqlite]
│           ├── KnowledgeStore::query("SELECT file_id ...")
│           ├── KnowledgeStore::execute(UPDATE summaries re-validation hash-driven)
│           ├── KnowledgeStore::execute("DELETE FROM symbols WHERE file_id = ?")
│           ├── per ogni simbolo: KnowledgeStore::execute(INSERT symbols ...)
│           ├── KnowledgeStore::execute("DELETE FROM dependencies ... source_path = ?")
│           ├── per ogni dipendenza file:
│           │   ├── std::filesystem::weakly_canonical(candidate)   risoluzione a file reale
│           │   ├── std::filesystem::exists / is_regular_file      [foglia]
│           │   └── KnowledgeStore::execute(INSERT dependencies dep_type='include'|'import')
│           ├── KnowledgeStore::execute("DELETE ... dep_type='call'")
│           ├── per ogni SymbolDependency: INSERT dependencies dep_type='call' con target spelling, receiver, call_kind, line, arg_count, receiver_kind   [PAR-02/PAR-03]
│           ├── KnowledgeStore::execute(UPSERT indexing_state ...)   [FS-01: senza COUNT(*) per-file]
│           └── KnowledgeStore::execute("COMMIT")
└── (senza file_path)
    └── indexer::index_repository(store, repo_id)
        ├── KnowledgeStore::query("SELECT root_path FROM repositories ...")
        ├── std::filesystem::recursive_directory_iterator(root)   [foglia]
        ├── per entry:
        │   ├── entry.is_regular_file()                            [foglia]
        │   ├── path_utils::get_extension(path)                    [foglia]
        │   ├── (skip build/ .git/ node_modules/ third_party/)
        │   ├── indexer::needs_indexing(store, path, repo_id, &disk_hash)
        │   │   ├── KnowledgeStore::query("SELECT content_hash FROM files ...")
        │   │   └── content_hasher::compute_file_hash(path) → to_hex()   → out_hash
        │   ├── (fresco → skip; 0 letture)              ← incrementale
        │   ├── parser::detail::read_file_content(path, content)   [UNICA lettura]
        │   ├── (hash(buffer) != disk_hash → retry bounded di una rilettura)
        │   └── indexer::index_snapshot(store, path, repo_id, content)  → ramo sopra (propaga i dipendenti)
        ├── (dopo il loop) passata di stabilizzazione bounded (kMaxStabilizationPasses)  [DEP-03]
        │   ├── worklist = dipendenti transitivi dei file ri-parsiati con changed=true
        │   ├── per candidato: indexer::stale_dependent_to_refresh(...) → read_file_content → index_snapshot
        │   └── (limite raggiunto con lavoro pendente → record lasciati stale, niente copertura falsa)
        └── KnowledgeStore::execute(UPSERT indexing_state status='full', contatori)
```

---

## 5. Parsing: `parse_file` fino all'AST

```
parser::parse_file(path, language[, content])      [overload snapshot, IDX-03]
├── (variante da-disco: parser::detail::read_file_content → delega all'overload content)
├── language "c"|"cpp"  → parser::parse_cpp(path, content)
│   ├── parser::detail::fill_basic_metadata(md, path, content)    [foglia]
│   │   ├── rilevamento binario (NUL nei primi 8 KiB)
│   │   ├── conteggio righe
│   │   └── file_type da estensione (header/source/cuda/other)
│   ├── (binary → ritorna metadati base)
│   ├── ts_parser_new() / ts_parser_set_language(tree_sitter_c|cpp)   [foglia C API]
│   ├── ts_parser_parse_string(...) → TSTree                          [foglia]
│   ├── CppSymbolVisitor::visit(node, scope)                          ⟲ AST
│   │   ├── namespace_definition → push SymbolInfo(namespace) + visit figli con scope esteso
│   │   ├── class|struct|union_specifier → CppSymbolVisitor::emit_type()
│   │   │   └── visit body con scope "Scope::Type"
│   │   ├── enum_specifier → push SymbolInfo(enum)
│   │   ├── function_definition → CppSymbolVisitor::emit_function()
│   │   │   ├── discesa declarator→identifier/qualified_identifier
│   │   │   ├── push SymbolInfo(function, is_definition=true)
│   │   │   └── CppSymbolVisitor::collect_calls(body, caller)        ⟲
│   │   │       ├── (function_definition nidificato → return: la funzione interna possiede i suoi call)
│   │   │       ├── call_expression → CppSymbolVisitor::callee_name(function child)
│   │   │       │   └── identifier|qualified_identifier|field_identifier|field_expression(field)
│   │   │       └── push SymbolDependency{caller, callee, line}
│   │   ├── declaration / field_declaration / prototype → emit_declaration()
│   │   │   ├── prototipo funzione → SymbolInfo(function, is_declaration=true)
│   │   │   ├── typedef/using → SymbolInfo(typedef|using)
│   │   │   └── variabili → collect_identifiers() → SymbolInfo(variable)
│   │   └── template_declaration → visit figli (attraversa)
│   └── extract_includes(root)                                      ⟲
│       └── preproc_include → dipende path field → md.dependencies
├── language "cuda" → parser::parse_cuda(path, content)
│   └── (stesso schema di parse_cpp, con CudaSymbolVisitor)
│       ├── CudaSymbolVisitor::emit_function()
│       │   ├── cuda_qualifier(prefix testo prima del declarator)
│       │   │   └── "__global__"→kernel, "__device__"→device_function, "__host__"→host_function, "__shared__"→shared_variable
│       │   ├── push SymbolInfo(tipo = kernel/device/host/function)
│       │   └── CudaSymbolVisitor::collect_calls(body, caller)      ⟲
│       └── extract_includes(root)                                   ⟲
├── language "python" → parser::parse_python(path, content)
│   └── PythonSymbolVisitor::visit(node, scope)                      ⟲
│       ├── class_definition → push SymbolInfo(class) + visit body con scope "Cls"
│       ├── function_definition → push SymbolInfo(function|async_function)
│       │   ├── PythonSymbolVisitor::collect_calls(body, caller)     ⟲
│       │   │   └── call → function child identifier|attribute → SymbolDependency
│       │   └── visit body (def nidificate → scope "outer.inner")
│       ├── decorated_definition → visit(definition)
│       ├── decorator → SymbolInfo(decorator)
│       └── assignment/typed → PythonSymbolVisitor::emit_assignment() → SymbolInfo(variable)
│   + extract_imports(root)                                          ⟲
│       ├── import_statement → dotted_name/aliased_import → dependencies
│       └── import_from_statement → module_name (relative ".utils" → "utils")
└── linguaggio "regex" (estensioni dichiarate in parser::regex_source_extensions: js|jsx|ts|tsx|java|go|rb|rs)
    → fallback regex (sul content passato)
    ├── parser::detail::fill_basic_metadata
    ├── (is_binary → return: nessun simbolo inventato su byte non testo)
    ├── parser::detail::regex_extract_symbols(content)              [foglia regex]
    │   └── pattern: class|struct|interface|enum / function|def|func|fn
    └── parser::detail::regex_extract_dependencies(content)         [foglia regex]
        └── pattern: import|include|require|use/from
── (un estensione assente da entrambi gli elenchi → "unknown": nessun parser possiede il file,
    l'indexer lo salta PRIMA della lettura; il fallback non è un catch-all — PAR-01)
```

---

## 6. Tool `file_content` (inspect)

```
tools::call_tool("file_content", args)
├── tools::resolve_repo(...)                                        → §3
├── tools::guarded_path(repo, file_path)                            → §4
├── path_utils::file_exists(abs)                                    [foglia]
├── KnowledgeStore::query(files: language/file_type/size/lines/hash WHERE path=?)
├── content_hasher::compute_file_hash(abs) → index_status "fresh"|"stale"
├── KnowledgeStore::query(symbols WHERE file_id IN (...) ORDER BY start_line)
├── summary_store::get_file_summary(store, repo_id, abs)
│   └── KnowledgeStore::query(summaries JOIN files ... is_valid=1 AND s.content_hash = f.content_hash LIMIT 1)
├── validazione range (start>=1, end>=start)                        [foglia]
├── file_utils::read_lines(abs, start, end)                         [foglia ifstream]
└── tools::tool_result({path, language, hash, index_status, symbols, summary, content, returned_lines})
```

---

## 7. Tool `edit` (con invalidazione cache)

```
tools::call_tool("edit", args)
├── tools::resolve_repo(...)                                        → §3
├── tools::guarded_path(...)                                        → §4
├── validazione range                                               [foglia]
├── file_utils::read_lines(file, 1, -1)          (tutte le righe)  [foglia]
├── splice in memoria: [1..start) + new_content + (end..fine]      [foglia]
├── file_utils::write_file(file, joined)                            [foglia]
├── indexer::index_snapshot(store, file, repo_id, joined, force_propagate=true)   → §4
│   └── (un solo punto d'ingresso, DEP-03: raccoglie i dipendenti transitivi PRIMA
│       di cancellare, reap dentro la stessa transazione, poi scrive lo snapshot)
└── tool_result({path, replaced_lines, new_line_count, cache_invalidated,
                 dependents_invalidated, dependents, dependents_capped?})
```

---

## 8. Tool `execute`

```
tools::call_tool("execute", args)
├── tools::resolve_repo(...)                                        → §3
├── tools::handle_execute(...)                            [tools_actions.cpp]
│   ├── execute_allowed_by_environment()      AI_TOOLS_ALLOW_EXECUTE=0 -> tool_error
│   ├── env_number("AI_TOOLS_EXECUTE_*") -> process_runner::Options + clamp timeout_ms
│   ├── process_runner::run_shell(command, options)     [utils/process_runner.cpp]
│   │   ├── mkstemp + unlink (stdout/stderr capture, fd-only)  [foglia]
│   │   ├── pipe + FD_CLOEXEC handshake (exec errno -> parent) [foglia]
│   │   ├── fork
│   │   │   ├── child: setpgid(0,0) / chdir(cwd) / setrlimit(AS? CPU? FSIZE? NOFILE) / dup2(stdin=/dev/null,1,2) / execv(/bin/sh -c cmd)  [foglia]
│   │   │   └── parent: read handshake (errno = spawn_failed | EOF = started)
│   │   │       ├── waitpid(WNOHANG) polling fino al deadline
│   │   │       └── timeout: kill(-pgid, SIGKILL) + waitpid   [foglia]
│   │   └── read_capture: cap + bytes_total + truncated flag  [foglia]
│   └── tool_result({command, working_directory, termination, exit_code?, signal?, signal_name?, errno?, hint, limits, stdout/stderr + *_truncated + *_bytes_total, duration_ms, isolation})
```

Nota: `execute` **non** accetta `path` arbitrario — la working directory è sempre la root del repository (confine). SEC-02: `WIFEXITED`/`WIFSIGNALED` classificano il wait status; `WEXITSTATUS` è letto solo su terminazione normale. SEC-01: timeout, `setrlimit` e cap di output sono applicati nel figlio prima di `exec`; nessun isolamento filesystem/rete (la risposta lo dichiara in `isolation`).

---

## 9. Tool `repository_search` / `symbol_search`

```
tools::call_tool("repository_search", args)
├── (senza repo_id → cross-repo)
│   ├── KnowledgeStore::open(registry.db)
│   ├── registry.query("SELECT repo_id, root_path FROM repositories")
│   └── per repo:
│       ├── repository::open_repo_store(root, repo_store)
│       │   └── KnowledgeStore::open(get_db_path(root))
│       ├── repo_store.query(files WHERE path LIKE ?)
│       └── symbol_index::search_symbols(repo_store, repo_id, query, symbol_type, scope, file_type)
│           └── KnowledgeStore::query(symbols JOIN files WHERE name/qualified_name LIKE ?)
└── (con repo_id)
    ├── store.query(files WHERE repo_id AND path LIKE ? [AND scope][AND file_type])
    └── symbol_index::search_symbols(store, repo_id, query, symbol_type, scope, file_type)

tools::call_tool("symbol_search", args)
├── (senza repo_id) → come sopra via registry + open_repo_store
└── (con repo_id)
    ├── symbol_index::query_symbol_details(store, repo_id, name, symbol_type)
    │   └── KnowledgeStore::query(symbols JOIN files; exact qualified → exact name → substring)
    └── dependency_graph::get_callers(store, repo_id, name)         → §10
```

---

## 10. Tool `dependency_graph` (file e symbol)

```
tools::call_tool("dependency_graph", args)
├── (con "symbol")
│   ├── dependency_graph::get_call_graph(..., outbound)
│   │   └── call_resolver::query_call_graph(store, repo_id, symbol, options)
│   │       ├── read_edges(): exact call-site → qualified identity → bare exact → tail → substring
│   │       ├── resolve each edge against live symbols: this/declared receiver/base/arity/scope
│   │       └── CallGraphResult: tier, state, candidate identities, unresolved reasons, truncation
│   ├── dependency_graph::get_callees/get_callers
│   │   └── thin display wrappers over CallGraphResult; existing string shape retained
│   └── tools_query::handle_dependency_graph
│       └── structured MCP envelope; edges[] only when include_edges=true
└── (con "file_path")
    ├── tools::guarded_path(...) o weakly_canonical                 → §4
    ├── dependency_graph::get_dependencies(store, repo_id, path)
    │   └── KnowledgeStore::query(target_path WHERE dep_type != 'call')
    ├── dependency_graph::get_all_dependencies(store, repo_id, path)   (depth>1, direction=out)
    │   └── bounded BFS + discovered set, output {paths,truncated}
    └── dependency_graph::get_all_dependents(store, repo_id, path)   (depth>1, direction=in)
        └── reverse BFS over include/import edges, output {paths,truncated}
```

---

## 11. Tool `summary`, `file_tree`, `code_analysis`

```
tools::call_tool("summary", args)
├── (file_path + write) → summary_store::store_file_summary(store, repo_id, file, text)
│   ├── KnowledgeStore::query("SELECT file_id, content_hash FROM files ...")
│   ├── KnowledgeStore::execute(UPDATE summaries SET is_valid=0 WHERE file_id=? AND is_valid=1)
│   └── KnowledgeStore::execute(INSERT summaries ... is_valid=1)
├── (file_path, read) → summary_store::get_file_summary(...)        → §6
├── (repo + write)   → summary_store::store_repo_summary(...)  (sentinella file_id=0, content_hash=knowledge_revision)
│   └── indexer::repo_knowledge_revision(store, repo_id)       (SHA-256 dei record file live ordinati per path/hash)
└── (repo, read)     → summary_store::get_repo_summary(...)
    ├── indexer::repo_knowledge_revision(...)                 (stesso anchor; nessuna scansione filesystem)
    └── report_index_coverage(...)                             (coverage esposta separatamente, senza gate)

tools::call_tool("file_tree", args)
└── lambda walk ricorsivo ⟲
    ├── std::filesystem::directory_iterator(dir)                    [foglia]
    ├── (skip .git build node_modules __pycache__)
    └── sort entries (directories first, poi nome)

tools::call_tool("code_analysis", args)
├── file_utils::read_lines(file, 1, -1)                             [foglia]
├── classificazione righe code/comment/blank                        [foglia]
└── KnowledgeStore::query(SELECT symbol_type, COUNT(*) FROM symbols WHERE file_id IN (...) GROUP BY symbol_type)
```

---

## 12. Tool `symbol_source` (MCP-03 / MCP-04)

```
tools::call_tool("symbol_source", args)
├── tools::resolve_repo(...)                                        → §3
├── tools::guarded_path(repo, file_path)                            → §4
├── tools::resolve_read_mode(arguments, {"source","metadata"}, "source", "source") [foglia]
├── indexer::needs_indexing(store, file_path, repo_id)
│   └── (se stale/nuovo) indexer::index_file(store, file_path, repo_id) (self-heal DEP-03)
├── symbol_index::read_symbol_source(store, repo_id, file_path, symbol, symbol_type)
│   ├── symbol_index::find_symbol_regions(...)                      (match esatto qualified o bare)
│   ├── symbol_index::inspect_file_index(...)                       (distingue indexable / unindexable / unindexed)
│   ├── parser::detail::read_file_content(file_path, content)       (UNICA lettura disco)
│   ├── content_hasher::compute_string_hash(content)                (confronto live_hash == content_hash)
│   └── file_utils::slice_lines(content, start_line, end_line)      (slice dallo stesso buffer, IDX-03)
├── tools::output_byte_cap()                                        (cap AI_TOOLS_FILE_CONTENT_MAX_BYTES)
├── tools::attach_dependents_report(out, refreshed)
└── tools::tool_result(out)
```

---

## 13. Test: come viene esercitato il grafo

```
tests/test_main.cpp::main()
├── run_parser_tests()      tests/test_parsers.cpp
│   ├── parse_cpp / parse_cuda / parse_python su fixture temporanei
│   ├── parser::parse_file (degradazione: file mancante, AST rotta, linguaggio sconosciuto)
│   └── end-to-end: KnowledgeStore.open → indexer::index_file → needs_indexing
│       → symbol_index::get_file_symbols → dependency_graph::get_dependencies
│       → summary_store::store/get → modifica file → needs_indexing==true → re-index
├── run_store_tests()       tests/test_store.cpp   (HOME isolata in /tmp)
│   ├── content_hasher (hash completo anche blocco finale, file grande, mancante)
│   ├── KnowledgeStore (open, params, query errata, binding integrali)
│   ├── repository (identità stabile, isolamento repo, registry)
│   └── cache_manager/indexer (transitive invalidation, stale detection, call edges persistiti)
└── run_tools_tests()       tests/test_tools.cpp
    ├── tools::call_tool per tutti i 12 tool + errori
    └── server::handle_request per initialize/tools/list/tools/call/error/notifiche/malformato
```

---

## 14. Matrice compatta "chi chiama chi" (funzioni interne → callee interni)

| Caller | Callee |
|---|---|
| `main` | `server::init`, `server::run` |
| `server::run` | `server::handle_request` |
| `server::handle_request` | `server::make_result`, `server::make_error`, `tools::list_tools`, `tools::call_tool` |
| `tools::call_tool` | `tools::resolve_repo`, `tools::guarded_path`, `tools::tool_result`, `tools::tool_error`, `tools::attach_dependents_report`, `repository::lookup_repository`, `repository::get_or_create_repository`, `repository::open_repo_store`, `indexer::index_file`, `indexer::index_snapshot`, `indexer::index_repository`, `parser::get_language_from_extension`, `symbol_index::*`, `dependency_graph::*`, `summary_store::*`, `file_utils::read_lines/write_file/read_file`, `path_utils::file_exists`, `content_hasher::compute_file_hash` (DEP-03: nessun `cache_manager::CacheManager::*` — l'invalidazione dei dipendenti non e' piu' un compito degli handler) |
| `tools::resolve_repo` | `repository::lookup_repository`, `repository::get_or_create_repository`, `KnowledgeStore::open` |
| `tools::guarded_path` | `path_utils::is_within_repository` |
| `tools::handle_execute` *(SEC-01/02)* | `tools::execute_allowed_by_environment`, `tools::env_number`, `process_runner::run_shell` (nessun `std::system`) |
| `tools::handle_symbol_source` *(MCP-03/04)* | `tools::resolve_read_mode`, `indexer::needs_indexing`, `indexer::index_file`, `symbol_index::read_symbol_source`, `tools::output_byte_cap`, `tools::attach_dependents_report` |
| `symbol_index::read_symbol_source` *(MCP-03/04)* | `symbol_index::find_symbol_regions`, `symbol_index::inspect_file_index`, `parser::detail::read_file_content`, `content_hasher::compute_string_hash`, `file_utils::slice_lines` |
| `process_runner::run_shell` *(SEC-01/02)* | `mkstemp`/`unlink`, `pipe`+`fcntl(FD_CLOEXEC)`, `fork`, `setpgid`, `chdir`, `setrlimit`, `dup2`, `execv`, `waitpid`, `kill(-pgid)`, `process_runner::read_capture`, `process_runner::apply_limit`, `process_runner::child_setup`, `process_runner::signal_name_of` |
| `indexer::index_file` *(wrapper, IDX-03)* | `path_utils::get_extension`, `parser::get_language_from_extension`, `parser::detail::read_file_content`, `indexer::index_snapshot` |
| `indexer::index_snapshot` *(DEP-03)* | `path_utils::get_extension`, `parser::get_language_from_extension`, `content_hasher::compute_string_hash`, `KnowledgeStore::query` (gate supersessione), `cache_manager::collect_dependents`, `cache_manager::reap_dependent`, `parser::parse_file(path, lang, content)`, `KnowledgeStore::execute/query` |
| `indexer::index_dependent_chain` *(DEP-03)* | `indexer::index_snapshot(…, force_propagate=true)` |
| `indexer::has_dependents` *(diagnostico)* | `cache_manager::collect_dependents` |
| `indexer::index_repository` | `KnowledgeStore::query`, `path_utils::get_extension`, `indexer::needs_indexing(…, out_hash)`, `parser::detail::read_file_content`, `content_hasher::compute_string_hash`, `indexer::index_snapshot`, `indexer::detail::stale_dependent_to_refresh` (passata di stabilizzazione, DEP-03) |
| `indexer::needs_indexing` | `KnowledgeStore::query`, `content_hasher::compute_file_hash` |
| `parser::parse_file` *(overload content + wrapper da-disco)* | `parser::parse_cpp`, `parser::parse_cuda`, `parser::parse_python`, `parser::detail::read_file_content` (solo wrapper), `parser::detail::fill_basic_metadata`, `parser::detail::regex_extract_symbols`, `parser::detail::regex_extract_dependencies` |
| `parser::parse_cpp` | `CppSymbolVisitor::visit` → `emit_type`/`emit_function`/`emit_declaration`/`collect_identifiers`/`collect_calls`→`callee_name`, `extract_includes` |
| `parser::parse_cuda` | `CudaSymbolVisitor::visit`→`emit_function`→`cuda_qualifier`/`collect_calls`, `extract_includes` |
| `parser::parse_python` | `PythonSymbolVisitor::visit`→`emit_assignment`/`collect_calls`, `extract_imports` |
| `repository::get_or_create_repository` | `path_utils::normalize_path`, `repository::repo_identity`, `repository::get_db_path`, `KnowledgeStore::open`, `path_utils::get_basename` |
| `repository::repo_identity` | `content_hasher::compute_string_hash` |
| `repository::lookup_repository` | `KnowledgeStore::open`, `KnowledgeStore::query`, `repository::get_db_path` |
| `repository::repository_exists` | `repository::lookup_repository` |
| `KnowledgeStore::open` | `KnowledgeStore::execute` (PRAGMA), `KnowledgeStore::init_schema` |
| `KnowledgeStore::execute` (sovraccarichi) | `KnowledgeStore::execute(vector)` → `prepare_cached` |
| `KnowledgeStore::query` (sovraccarichi) | `KnowledgeStore::query(vector)` → `prepare_cached` |
| `KnowledgeStore::close` | `sqlite3_finalize` (cache stmt), `sqlite3_close` |
| `content_hasher::compute_file_hash` / `compute_string_hash` | `to_hex` |
| `cache_manager::collect_dependents` *(condivisa, DEP-03)* | `KnowledgeStore::query` (BFS sola lettura sul grafo inverso) |
| `cache_manager::reap_dependent` *(condivisa, DEP-03)* | `KnowledgeStore::Transaction::exec` ×3 per file (symbols DELETE, summaries UPDATE, files stale UPDATE) |
| `cache_manager::invalidate` | `cache_manager::collect_dependents`, `KnowledgeStore::Transaction` + `reap_dependent` |
| `cache_manager::invalidate_transitive` *(deprecato)* | `KnowledgeStore::query` + `execute` ×2 per dipendente |
| `cache_manager::get_stale_files` | `KnowledgeStore::query`, `content_hasher::compute_file_hash` |
| `dependency_graph::get_all_dependencies` / `get_all_dependents` | bounded forward/reverse BFS over file include/import edges |
| `dependency_graph::get_callees`/`get_callers` | `call_resolver::query_call_graph` → labelled edge tiers and resolution |
| `summary_store::store_file_summary` | `KnowledgeStore::query` + transazione RAII (`Transaction::exec` ×2) |
| `symbol_index::*` | `KnowledgeStore::query` |
