#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace server {

// Initialize the MCP server
void init();

// Run the server (process JSON-RPC messages)
void run();

// Handle a single JSON-RPC request or notification from the client.
// Handles client->server responses carrying ids this server issued (e.g. the
// `roots/list` poll), so workspace roots stay in sync with the client.
std::string handle_request(const std::string& request);

// The tools/call branch of handle_request(), extracted so the serial path
// (handle_request) and the parallel dispatch (server.cpp's tool_call_task)
// share exactly the same code: validation, tool execution and the
// structuredContent post-processing. Throws on malformed input; both callers
// catch. Declared here so the worker task (defined before the function in
// server.cpp) can call it.
std::string handle_tool_call(const nlohmann::json& req, const nlohmann::json& id);

// Server->client requests generated while handling a message (MCP Roots:
// the server polls the client with `roots/list`). The transport must write
// these to the client; returns "" when none are pending.
std::string next_pending_request();

}
