// MCP Prompts implementation: ready-made prompt templates that ground an
// agent in the indexed knowledge of a repository before it acts.
//
// Templates:
//   explain-architecture  — summarize architecture and main modules
//   impact-analysis       — what breaks when a file/symbol changes
//   refactor-symbol       — guide a coherent interface/symbol change
//
// Each template renders to a set of messages whose text instructs the agent
// to pull the facts from the ai-tools tools/resources (index overview,
// dependency graph, symbol summaries) instead of guessing. Repository
// resolution mirrors the resources layer: explicit repo_id, else the
// client-declared workspace roots, else the single registered repository.

#include "server/prompts.h"

#include "engine/knowledge_store.h"
#include "engine/repository.h"
#include "server/workspace_roots.h"
#include "utils/perf_metrics.h"

#include <algorithm>
#include <string>
#include <vector>

using nlohmann::json;

namespace prompts {

namespace {

constexpr int kMaxListEntries = 100;
constexpr int kDefaultPageLimit = 50;

// ---- template definitions ----

struct PromptTemplate {
    std::string name;
    std::string title;
    std::string description;
    // Declared arguments: {name, description, required}.
    std::vector<std::pair<std::pair<std::string, std::string>, bool>> args;
    // Render the template into MCP message blocks. `arguments` holds the
    // validated, defaulted argument values.
    json (*render)(const json& arguments);
};

// Resolve the repository a prompt targets: explicit repo_id, else the
// client-declared workspace roots, else — only when no roots are announced —
// the single registered repository. Returns RepoInfo (empty repo_id if none).
repository::RepoInfo resolve_repo(const json& arguments) {
    if (arguments.contains("repo_id") && arguments["repo_id"].is_string() &&
        !arguments["repo_id"].get<std::string>().empty()) {
        return repository::lookup_repository(arguments["repo_id"].get<std::string>());
    }
    if (!workspace_roots::empty()) {
        auto matches = workspace_roots::workspace_matching_repos();
        for (const auto& id : matches) {
            repository::RepoInfo info = repository::lookup_repository(id);
            if (!info.repo_id.empty()) return info;
        }
        return {};
    }
    knowledge_store::KnowledgeStore registry;
    std::vector<std::string> ids;
    if (registry.open(repository::registry_db_path())) {
        for (const auto& row : registry.query("SELECT repo_id FROM repositories ORDER BY name"))
            if (!row.empty()) ids.push_back(row[0]);
    }
    if (ids.size() == 1) return repository::lookup_repository(ids[0]);
    return {};
}

// Context block shared by every template: tells the agent which repository
// it is working on and how to pull grounded facts, or — when the repository
// could not be resolved — that it must ask/resolve first.
std::string repo_context_block(const json& arguments) {
    repository::RepoInfo repo = resolve_repo(arguments);
    std::string s;
    if (!repo.repo_id.empty()) {
        s += "Repository under analysis:\n";
        s += "- repo_id: " + repo.repo_id + "\n";
        s += "- root: " + repo.root_path + "\n";
        s += "- name: " + repo.name + "\n\n";
        s += "Ground every statement in the indexed knowledge before answering:\n";
        s += "1. Read the resource `repo://" + repo.repo_id +
             "/index` (or call the `repository_search` / `file_tree` tools) to see the file and symbol inventory.\n";
        s += "2. Use `file_content` (mode=outline or summary) to inspect files without pulling full bodies.\n";
        s += "3. Use `dependency_graph` to trace include/import edges and callers/callees.\n";
        s += "Do not speculate about files or symbols that are not in the index; say so explicitly.\n";
    } else {
        s += "No repository could be resolved automatically (no repo_id argument, no matching "
             "workspace roots, or several registered repositories).\n";
        s += "Before answering, resolve the target repository: ask the user for the project path, "
             "or list registered repositories with the resource `repo://registry/index` and pick "
             "the right repo_id.\n";
    }
    return s;
}

json render_explain_architecture(const json& arguments) {
    std::string text;
    text += "Explain the architecture of this codebase.\n\n";
    text += repo_context_block(arguments);
    text += "\nProduce a structured overview that covers:\n";
    text += "1. Purpose: what the project does, in two or three sentences.\n";
    text += "2. Module map: the main directories/modules and each one's responsibility, "
            "derived from the indexed file inventory (not from assumptions).\n";
    text += "3. Dependency flow: which modules depend on which, using the dependency graph "
            "(include/import edges) to back each claim.\n";
    text += "4. Key abstractions: the central types/functions that carry the design "
            "(point at their files and symbols).\n";
    text += "5. Entry points and build: how the program starts and how it is built, when "
            "the index shows them (e.g. main.cpp, CMakeLists.txt).\n";
    text += "Cite file paths for every claim. If the index is partial or stale, say so and "
            "report the index coverage you observed.\n";

    json msg;
    msg["role"] = "user";
    msg["content"] = json::array({{{"type", "text"}, {"text", text}}});
    return json::array({msg});
}

json render_impact_analysis(const json& arguments) {
    std::string target = arguments.value("target", std::string());
    std::string text;
    text += "Perform an impact analysis for the change target: `" + target + "`.\n\n";
    text += repo_context_block(arguments);
    text += "\nSteps:\n";
    text += "1. Locate the target: resolve it to an indexed file and/or symbol "
            "(use `symbol_search` / `repository_search`; if it is not indexed, say so).\n";
    text += "2. Dependents: use `dependency_graph` (direction=in) to find every file that "
            "includes/imports it, and the call graph (callers) for every affected symbol.\n";
    text += "3. Transitive blast radius: walk dependents transitively (depth>1) and list the "
            "modules that would need recompilation or review.\n";
    text += "4. Risk classification: separate direct breakage (callers whose contract changes) "
            "from indirect risk (behavioral coupling, serialization, tests).\n";
    text += "5. Verification plan: name the tests and call sites that must be re-run or updated.\n";
    text += "Report unresolved call-graph edges explicitly instead of guessing which callers "
            "are affected.\n";

    json msg;
    msg["role"] = "user";
    msg["content"] = json::array({{{"type", "text"}, {"text", text}}});
    return json::array({msg});
}

json render_refactor_symbol(const json& arguments) {
    std::string symbol = arguments.value("symbol", std::string());
    std::string intent = arguments.value("intent", std::string());
    std::string text;
    text += "Guide a coherent refactor of the symbol `" + symbol + "`.\n";
    if (!intent.empty()) text += "Refactoring intent: " + intent + "\n";
    text += "\n";
    text += repo_context_block(arguments);
    text += "\nSteps:\n";
    text += "1. Current contract: read the symbol's declaration and body "
            "(symbol_source / file_content mode=source) and state its signature, ownership and "
            "invariants precisely.\n";
    text += "2. All touch points: enumerate every caller (call graph, direction=in) and every "
            "dependent file (dependency_graph direction=in). Include declarations, definitions, "
            "tests and documentation references.\n";
    text += "3. Coherent change plan: order the edits so the tree stays buildable at each step "
            "(e.g. widen the interface first, migrate callers, then narrow it).\n";
    text += "4. Consistency checks: after the planned edits, re-check that no caller was missed "
            "(re-run the call-graph query) and that naming/comments still match the new contract.\n";
    text += "5. Verification: list the tests to run and the behaviors to re-validate.\n";
    text += "Never propose a rename or signature change without the full caller list from the "
            "index; flag unresolved call sites as a risk.\n";

    json msg;
    msg["role"] = "user";
    msg["content"] = json::array({{{"type", "text"}, {"text", text}}});
    return json::array({msg});
}

const std::vector<PromptTemplate>& templates() {
    static const std::vector<PromptTemplate> kTemplates = {
        {"explain-architecture", "Explain architecture",
         "Summarize the architecture and main modules of a repository, grounded in the indexed "
         "file inventory and dependency graph.",
         {{{"repo_id", "Repository identity (optional; resolved from workspace roots when omitted)"}, false}},
         render_explain_architecture},
        {"impact-analysis", "Impact analysis",
         "Analyze what risks breaking when a given file or symbol changes, using dependents and "
         "the call graph.",
         {{{"target", "File path or symbol name to analyze"}, true},
          {{"repo_id", "Repository identity (optional; resolved from workspace roots when omitted)"}, false}},
         render_impact_analysis},
        {"refactor-symbol", "Refactor symbol",
         "Guide a coherent change of an interface or symbol: full contract, every caller, an "
         "ordered edit plan and verification steps.",
         {{{"symbol", "Symbol (function/class/method) to refactor"}, true},
          {{"intent", "What the refactor should achieve (optional)"}, false},
          {{"repo_id", "Repository identity (optional; resolved from workspace roots when omitted)"}, false}},
         render_refactor_symbol},
    };
    return kTemplates;
}

const PromptTemplate* find_template(const std::string& name) {
    for (const auto& t : templates())
        if (t.name == name) return &t;
    return nullptr;
}

// ---- pagination (same cursor semantics as resources/list) ----

json page(std::vector<json>& items, const json& params) {
    int offset = 0;
    if (params.contains("cursor") && !params["cursor"].is_null()) {
        if (!params["cursor"].is_string())
            throw prompt_error(-32602, "Invalid params: cursor must be a string");
        try {
            offset = std::max(0, std::stoi(params["cursor"].get<std::string>()));
        } catch (...) {
            throw prompt_error(-32602, "Invalid params: cursor is not a numeric offset");
        }
    }
    int limit = kDefaultPageLimit;
    if (params.contains("limit") && !params["limit"].is_null()) {
        if (!params["limit"].is_number_integer())
            throw prompt_error(-32602, "Invalid params: limit must be an integer");
        limit = std::max(1, std::min(params["limit"].get<int>(), kMaxListEntries));
    }

    json res = json::object();
    json arr = json::array();
    for (size_t i = static_cast<size_t>(offset);
         i < items.size() && static_cast<int>(arr.size()) < limit; ++i)
        arr.push_back(items[i]);
    res["prompts"] = arr;
    size_t next = static_cast<size_t>(offset) + arr.size();
    if (next < items.size()) res["nextCursor"] = std::to_string(next);
    return res;
}

} // namespace

json list(const json& params) {
    PERF_SCOPE("prompts.list");
    if (!params.is_null() && !params.is_object())
        throw prompt_error(-32602, "Invalid params: prompts/list params must be an object");
    json p = params.is_object() ? params : json::object();

    std::vector<json> items;
    for (const auto& t : templates()) {
        json entry;
        entry["name"] = t.name;
        entry["title"] = t.title;
        entry["description"] = t.description;
        json arg_arr = json::array();
        for (const auto& [arg, required] : t.args) {
            json a;
            a["name"] = arg.first;
            a["description"] = arg.second;
            a["required"] = required;
            arg_arr.push_back(a);
        }
        entry["arguments"] = arg_arr;
        items.push_back(entry);
    }
    return page(items, p);
}

json get(const json& params) {
    PERF_SCOPE("prompts.get");
    if (!params.is_object())
        throw prompt_error(-32602, "Invalid params: prompts/get requires a params object");
    if (!params.contains("name") || !params["name"].is_string())
        throw prompt_error(-32602, "Invalid params: missing required string parameter 'name'");

    const PromptTemplate* t = find_template(params["name"].get<std::string>());
    if (t == nullptr)
        throw prompt_error(-32002, "Unknown prompt: " + params["name"].get<std::string>());

    // Validate the supplied arguments against the declared contract: unknown
    // names are rejected (a typo must not silently drop an argument), missing
    // required arguments are rejected, and every value must be a string.
    json arguments = json::object();
    if (params.contains("arguments") && !params["arguments"].is_null()) {
        if (!params["arguments"].is_object())
            throw prompt_error(-32602, "Invalid params: arguments must be an object");
        for (auto it = params["arguments"].begin(); it != params["arguments"].end(); ++it) {
            bool declared = false;
            for (const auto& [arg, required] : t->args) {
                if (arg.first == it.key()) {
                    declared = true;
                    if (!it.value().is_string())
                        throw prompt_error(-32602,
                                           "Invalid params: argument '" + it.key() + "' must be a string");
                    arguments[it.key()] = it.value().get<std::string>();
                    break;
                }
            }
            if (!declared)
                throw prompt_error(-32602,
                                   "Invalid params: unknown argument '" + it.key() +
                                       "' for prompt '" + t->name + "'");
        }
    }
    for (const auto& [arg, required] : t->args) {
        if (required && !arguments.contains(arg.first))
            throw prompt_error(-32602, "Invalid params: missing required argument '" + arg.first +
                                           "' for prompt '" + t->name + "'");
    }

    json result;
    result["description"] = t->description;
    result["messages"] = t->render(arguments);
    return result;
}

} // namespace prompts