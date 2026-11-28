#pragma once

// llama-server's MCP client, built on mcp-cpp-sdk (https://github.com/yurirocha15/mcp-cpp-sdk)
// when LLAMA_SERVER_MCP_SDK is on. It keeps the interface of the bundled client in server-mcp.h and adds:
//   - Streamable HTTP servers ("url") besides the stdio ones ("command")
//   - protocol negotiation, from 2024-11-05 to 2026-07-28, or one version per server ("protocol")
//   - every page of tools/list, and a new list on notifications/tools/list_changed
//   - sampling/createMessage answered by the loaded model, for the servers that opt in ("sampling")
// the SDK stays out of this header: it needs C++20, and the rest of the server builds as C++17

#include "server-common.h"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

//
// Configuration (Cursor-compatible "mcpServers" JSON)
//

struct server_mcp_server_config {
    std::string name; // config key, e.g. "filesystem"

    // a server started as a child process, spoken to over its stdin and stdout
    std::string command;
    std::vector<std::string> args;
    std::map<std::string, std::string> env; // merged over the parent env
    std::string cwd;

    // a Streamable HTTP server, used when there is no command
    std::string url;
    std::string bearer_token; // from "headers": {"Authorization": "Bearer <token>"}

    std::string protocol = "auto"; // "auto", "legacy", or one protocol version such as "2025-06-18"
    bool sampling = false;          // answer the server's sampling requests with the loaded model
    int timeout_ms = 30000;         // per-tool-call timeout

    // throw on parse errors; missing "mcpServers" yields an empty list; entries with neither "command" nor "url" are skipped
    static std::vector<server_mcp_server_config> parse_from_json(const std::string & json_str);
    static std::vector<server_mcp_server_config> parse_cursor_format(const json & j);
};

// a tool advertised by an MCP server
struct server_mcp_tool_def {
    std::string server_name;
    std::string name; // bare tool name, no "<server>_" prefix
    std::string description;
    json input_schema; // JSON Schema for the arguments, or null
};

//
// server_mcp
// declare before the HTTP context so it outlives every /tools handler.
//
class server_mcp {
public:
    // runs an OpenAI chat completion request through the loaded model and returns the response body;
    // should_stop turns true once nobody waits for the answer anymore
    using sampler_t = std::function<json(const json & request, const std::function<bool()> & should_stop)>;

    server_mcp();
    ~server_mcp();

    // parse the MCP config from params (file and/or inline JSON),
    // then connect to each server once, list its tools, and disconnect
    // throws on config parse errors; connection failures are logged.
    void start(const common_params & params);

    // true until start() has parsed at least one server from the config
    bool empty() const;

    // the tools of every server, as each one last listed them, without the names already taken by
    // an earlier server
    std::vector<server_mcp_tool_def> list_tools() const;

    // lazily (re)connects. returns the /tools response for the result or an {"error": ...}. should_stop is OR-ed with the manager's cancel flag.
    json call_tool(const std::string & server_name,
                   const std::string & tool_name,
                   const json & arguments,
                   const std::function<bool()> & should_stop);

    // set before start(): the servers configured with "sampling": true send their sampling requests to it
    void set_sampler(sampler_t sampler);

    // rejects new calls, then waits for the sampling requests that are running
    void shutdown();

private:
    struct impl;
    std::unique_ptr<impl> pimpl;
};
