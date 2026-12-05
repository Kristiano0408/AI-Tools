#pragma once

// MCP Prompts interface: exposes ready-made prompt templates for agents
// (architecture explanation, impact analysis, symbol refactoring) so clients
// (Claude Desktop, Cursor, VS Code) can offer them as slash commands without
// the agent having to improvise the workflow each time.

#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

namespace prompts {

// Prompt-layer failure: code is a JSON-RPC error code following the MCP
// prompts spec (-32602 invalid params, -32002 unknown prompt, -32603
// internal error). The server layer maps it to an error response.
struct prompt_error : public std::runtime_error {
    int code;
    prompt_error(int code, const std::string& message) : std::runtime_error(message), code(code) {}
};

// MCP `prompts/list`: enumerate the available prompt templates with their
// declared arguments. Params (all optional): cursor (offset pagination),
// limit (page size).
nlohmann::json list(const nlohmann::json& params);

// MCP `prompts/get`: render one prompt template with the supplied arguments.
// Required: name. Optional: arguments (object of string values). The result
// carries a `description` plus `messages` (role/content blocks) the client
// can inject straight into the conversation.
nlohmann::json get(const nlohmann::json& params);

} // namespace prompts