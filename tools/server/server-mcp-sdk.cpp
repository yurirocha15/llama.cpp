// llama-server's MCP client on mcp-cpp-sdk, see server-mcp-sdk.h

// the SDK and Boost come before the llama.cpp headers, whose logging macros they must not see
#include <mcp/client/cancellation_token.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_options.hpp>
#include <mcp/client/client_protocol.hpp>
#include <mcp/client/endpoint.hpp>
#include <mcp/client/error.hpp>
#include <mcp/client/request_options.hpp>
#include <mcp/client/sync_client.hpp>
#include <mcp/core/async.hpp>
#include <mcp/core/constants.hpp>
#include <mcp/protocol/sampling.hpp>
#include <mcp/protocol/tools.hpp>
#include <mcp/transport/http_client.hpp>
#include <mcp/transport/stdio_client.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <nlohmann/json.hpp>

#include "server-mcp-sdk.h"

#include "build-info.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace jsonrpc = mcp::constants::jsonrpc;

static constexpr int MCP_COOLDOWN_SECONDS       = 5;
static constexpr int MCP_WARMUP_TIMEOUT_SECONDS = 10;   // cap per-server tool discovery at startup
static constexpr int MCP_MAX_TOOL_PAGES         = 1000; // a server that keeps sending cursors stops here
static constexpr size_t MCP_STDERR_TAIL_BYTES   = 2048; // kept for the diagnostics of a server that died

//
// conversions between llama.cpp's json and the SDK's nlohmann::json
//

static nlohmann::json to_sdk(const json & j) {
    return nlohmann::json::parse(j.dump_safe());
}

static json from_sdk(const nlohmann::json & j) {
    return json::parse(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

//
// server_mcp_server_config
//

static bool is_known_protocol(const std::string & protocol) {
    if (protocol == "auto" || protocol == "legacy") {
        return true;
    }
    try {
        (void) mcp::ClientProtocol::pinned(protocol);
        return true;
    } catch (const std::invalid_argument &) {
        return false;
    }
}

static mcp::ClientProtocol to_client_protocol(const std::string & protocol) {
    if (protocol == "auto") {
        return mcp::ClientProtocol::automatic();
    }
    if (protocol == "legacy") {
        return mcp::ClientProtocol::legacy();
    }
    return mcp::ClientProtocol::pinned(protocol);
}

std::vector<server_mcp_server_config> server_mcp_server_config::parse_from_json(const std::string & json_str) {
    return parse_cursor_format(json::parse(json_str));
}

std::vector<server_mcp_server_config> server_mcp_server_config::parse_cursor_format(const json & j) {
    std::vector<server_mcp_server_config> result;

    if (!j.contains("mcpServers") || !j.at("mcpServers").is_object()) {
        return result;
    }

    for (const auto & [name, cfg] : j.at("mcpServers").items()) {
        server_mcp_server_config sc;
        sc.name = name;
        sc.command = cfg.value("command", std::string());
        sc.cwd = cfg.value("cwd", std::string());
        sc.url = cfg.value("url", std::string());
        sc.protocol = cfg.value("protocol", sc.protocol);
        sc.sampling = cfg.value("sampling", sc.sampling);
        sc.timeout_ms = cfg.value("timeout_ms", sc.timeout_ms);

        if (cfg.contains("args") && cfg.at("args").is_array()) {
            for (const auto & a : cfg.at("args")) {
                sc.args.push_back(a.get<std::string>());
            }
        }
        if (cfg.contains("env") && cfg.at("env").is_object()) {
            for (const auto & [k, v] : cfg.at("env").items()) {
                sc.env[k] = v.get<std::string>();
            }
        }
        if (cfg.contains("headers") && cfg.at("headers").is_object()) {
            for (const auto & [k, v] : cfg.at("headers").items()) {
                std::string key = k;
                std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return std::tolower(c); });
                const std::string value = v.get<std::string>();
                if (key == "authorization" && value.rfind("Bearer ", 0) == 0) {
                    sc.bearer_token = value.substr(7);
                } else {
                    SRV_WRN("MCP server '%s': only the \"Authorization: Bearer <token>\" header is supported, skipping \"%s\"\n",
                        name.c_str(), k.c_str());
                }
            }
        }

        if (!is_known_protocol(sc.protocol)) {
            throw std::runtime_error("MCP server '" + name + "': unknown protocol \"" + sc.protocol +
                                     "\", expected \"auto\", \"legacy\" or a protocol version");
        }
        if (sc.timeout_ms <= 0) {
            throw std::runtime_error("MCP server '" + name + "': timeout_ms must be positive");
        }
        const std::string type = cfg.value("type", std::string());
        if (type == "sse") {
            SRV_WRN("MCP server '%s' uses the HTTP+SSE transport, which is not supported, skipping\n", name.c_str());
            continue;
        }
        if (sc.command.empty() && sc.url.empty()) {
            SRV_WRN("MCP server '%s' has neither a command nor a url, skipping\n", name.c_str());
            continue;
        }
        if (!sc.command.empty() && !sc.url.empty()) {
            SRV_WRN("MCP server '%s' has both a command and a url, starting the command\n", name.c_str());
            sc.url.clear();
        }
        result.push_back(std::move(sc));
    }

    return result;
}

//
// tools/call results, rendered for the /tools contract (see README-dev.md)
//

// renders an MCP image or audio part as a single-line base64 data URI (wrapped base64 is joined)
static std::string mcp_media_part_to_data_uri(const json & part) {
    const std::string mime = part.value("mimeType", "");
    std::string data = part.value("data", "");
    data.erase(std::remove_if(data.begin(), data.end(), [](unsigned char c) { return std::isspace(c); }), data.end());
    if (mime.empty() || data.empty()) {
        return "";
    }
    return "data:" + mime + ";base64," + data;
}

// renders one MCP content part as text; unsupported part types render as an empty string
static std::string mcp_content_part_to_text(const json & part) {
    if (!part.is_object()) {
        return "";
    }
    const std::string type = part.value("type", "");
    if (type == "text") {
        return part.value("text", "");
    }
    if (type == "image" || type == "audio") {
        return mcp_media_part_to_data_uri(part);
    }
    if (type == "resource" && part.contains("resource") && part.at("resource").is_object()) {
        return part.at("resource").value("text", "");
    }
    if (type == "resource_link") {
        return part.value("uri", "");
    }
    return "";
}

// concat the text of result.content[], render media parts as data URI lines, fall back to
// structuredContent when there is no text, and surface an isError result
static json mcp_result_to_response(const json & result) {
    std::string text;
    if (result.contains("content") && result.at("content").is_array()) {
        for (const auto & part : result.at("content")) {
            const std::string piece = mcp_content_part_to_text(part);
            if (piece.empty()) {
                continue;
            }
            if (!text.empty()) {
                text += "\n";
            }
            text += piece;
        }
    }
    if (text.empty() && result.contains("structuredContent") && !result.at("structuredContent").is_null()) {
        text = result.at("structuredContent").dump_safe();
    }
    if (result.is_object() && result.value("isError", false)) {
        return {{"error", text.empty() ? "MCP tool returned an error" : text}};
    }
    return {{"plain_text_response", text}};
}

//
// sampling/createMessage as an OpenAI chat completion
//

static nlohmann::json sampling_content_to_chat(const nlohmann::json & content) {
    const nlohmann::json blocks = content.is_array() ? content : nlohmann::json::array({content});
    nlohmann::json parts = nlohmann::json::array();
    bool text_only = true;
    for (const auto & block : blocks) {
        const std::string type = block.value("type", "");
        if (type == "text") {
            parts.push_back({{"type", "text"}, {"text", block.value("text", "")}});
        } else if (type == "image") {
            text_only = false;
            parts.push_back({{"type", "image_url"},
                             {"image_url", {{"url", "data:" + block.value("mimeType", "") + ";base64," + block.value("data", "")}}}});
        } else if (type == "audio") {
            const std::string mime = block.value("mimeType", "");
            text_only = false;
            parts.push_back({{"type", "input_audio"},
                             {"input_audio", {{"data", block.value("data", "")}, {"format", mime.substr(mime.find('/') + 1)}}}});
        } else {
            throw mcp::McpError(jsonrpc::g_INVALID_PARAMS, "llama-server samples text, image and audio content only, not \"" + type + "\"");
        }
    }
    if (!text_only) {
        return parts;
    }
    std::string text;
    for (const auto & part : parts) {
        if (!text.empty()) {
            text += "\n";
        }
        text += part.at("text").get<std::string>();
    }
    return text;
}

static nlohmann::json sampling_to_chat_request(const mcp::CreateMessageRequestParams & params) {
    if (params.tools && !params.tools->empty()) {
        throw mcp::McpError(jsonrpc::g_INVALID_PARAMS, "llama-server does not offer tools to sampling requests");
    }
    const nlohmann::json p = params;
    nlohmann::json messages = nlohmann::json::array();
    if (params.systemPrompt && !params.systemPrompt->empty()) {
        messages.push_back({{"role", "system"}, {"content", *params.systemPrompt}});
    }
    for (const auto & message : p.at("messages")) {
        messages.push_back({{"role", message.at("role")}, {"content", sampling_content_to_chat(message.at("content"))}});
    }
    nlohmann::json request = {
        {"messages", std::move(messages)},
        {"max_tokens", params.maxTokens},
        {"stream", false},
    };
    if (params.temperature) {
        request["temperature"] = *params.temperature;
    }
    if (params.stopSequences && !params.stopSequences->empty()) {
        request["stop"] = *params.stopSequences;
    }
    return request;
}

static mcp::CreateMessageResult chat_response_to_sampling(const nlohmann::json & response) {
    const nlohmann::json & choice = response.at("choices").at(0);
    const nlohmann::json & content = choice.at("message").at("content");
    const std::string finish = choice.value("finish_reason", "");
    nlohmann::json result = {
        {"role", "assistant"},
        {"content", {{"type", "text"}, {"text", content.is_string() ? content.get<std::string>() : std::string()}}},
        {"model", response.value("model", std::string("llama.cpp"))},
        {"stopReason", finish == "length" ? "maxTokens" : "endTurn"},
    };
    return result.get<mcp::CreateMessageResult>();
}

//
// one connection to one MCP server
//

struct mcp_connection {
    std::string name;
    // cleared by a stdio server's exit or by a failed transport; shared with the exit callback
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(false);

    // bounded tail of a stdio server's stderr, for diagnostics when it dies
    struct stderr_tail {
        std::mutex mu;
        std::string text;
    };
    std::shared_ptr<stderr_tail> err = std::make_shared<stderr_tail>();

    std::unique_ptr<mcp::Client> client; // destroyed off its own loop thread, see close()

    bool is_alive() const { return alive->load(); }

    std::string diagnostics() const {
        std::lock_guard<std::mutex> lock(err->mu);
        return err->text.empty() ? std::string("no stderr output") : "stderr: " + err->text;
    }

    // blocks until the server has been shut down
    void close() {
        alive->store(false);
        client.reset();
    }
};

//
// server_mcp::impl
//

struct server_mcp::impl {
    struct server_slot {
        server_mcp_server_config cfg;
        std::mutex connect_mutex;              // one connection attempt at a time
        std::shared_ptr<mcp_connection> conn;  // guarded by impl::mutex
        std::chrono::steady_clock::time_point retry_after{}; // guarded by impl::mutex
        std::vector<server_mcp_tool_def> tools; // guarded by impl::mutex
    };

    // built by start(), unchanged afterwards
    std::vector<std::unique_ptr<server_slot>> slots;

    mutable std::mutex mutex;
    std::vector<server_mcp_tool_def> registry; // every slot's tools, without names taken by an earlier slot
    std::atomic<bool> stopping{false};

    // lists the tools of the servers that sent notifications/tools/list_changed
    std::thread refresher;
    std::condition_variable refresh_cv;
    std::deque<std::string> refresh_pending; // guarded by mutex

    // sampling: the model calls run on this pool so they do not hold up a client's event loop
    sampler_t sampler;
    std::unique_ptr<boost::asio::thread_pool> sampling_pool;
    std::mutex sampling_mutex;
    std::condition_variable sampling_cv;
    int sampling_active = 0; // guarded by sampling_mutex

    server_slot * find_slot(const std::string & name) const {
        for (const auto & s : slots) {
            if (s->cfg.name == name) {
                return s.get();
            }
        }
        return nullptr;
    }

    void rebuild_registry_locked() {
        std::vector<server_mcp_tool_def> merged;
        std::set<std::string> seen;
        for (const auto & s : slots) {
            for (const auto & def : s->tools) {
                if (seen.insert(def.server_name + "_" + def.name).second) {
                    merged.push_back(def);
                } else {
                    SRV_WRN("MCP tool \"%s_%s\" is listed twice, skipping the second one\n",
                        def.server_name.c_str(), def.name.c_str());
                }
            }
        }
        registry.swap(merged);
    }

    std::shared_ptr<mcp_connection> connect(const server_mcp_server_config & cfg,
                                            std::chrono::milliseconds request_timeout,
                                            std::string & error) {
        auto conn = std::make_shared<mcp_connection>();
        conn->name = cfg.name;

        mcp::ClientOptions options;
        options.protocol = to_client_protocol(cfg.protocol);
        options.request_timeout = request_timeout;

        try {
            if (!cfg.command.empty()) {
                mcp::StdioProcessOptions process;
                process.command = cfg.command;
                process.arguments = cfg.args;
                process.environment = cfg.env;
                if (!cfg.cwd.empty()) {
                    process.working_directory = cfg.cwd;
                }
                process.stderr_mode = mcp::StderrMode::eCapture;
                process.on_stderr_line = [name = cfg.name, err = conn->err](std::string_view line) {
                    SRV_DBG("MCP '%s' stderr: %.*s\n", name.c_str(), (int) line.size(), line.data());
                    std::lock_guard<std::mutex> lock(err->mu);
                    err->text.append(line).append("\n");
                    if (err->text.size() > MCP_STDERR_TAIL_BYTES) {
                        err->text.erase(0, err->text.size() - MCP_STDERR_TAIL_BYTES);
                    }
                };
                process.on_exit = [alive = conn->alive](const mcp::ProcessExit &) {
                    alive->store(false);
                };
                conn->client = std::make_unique<mcp::Client>(mcp::Endpoint::stdio(std::move(process)), std::move(options));
            } else {
                mcp::HttpEndpointOptions http;
                if (!cfg.bearer_token.empty()) {
                    http.configure = [token = cfg.bearer_token](mcp::HttpClientTransport & transport) {
                        transport.set_bearer_token_provider([token]() { return token; });
                    };
                }
                conn->client = std::make_unique<mcp::Client>(mcp::Endpoint::http(cfg.url, std::move(http)), std::move(options));
            }

            const std::string name = cfg.name;
            conn->client->on_notification(std::string(mcp::constants::methods::g_NOTIFICATIONS_TOOLS_LIST_CHANGED),
                [this, name](const nlohmann::json &) { request_refresh(name); });

            if (cfg.sampling) {
                if (sampler) {
                    conn->client->on_sampling([this](const mcp::CreateMessageRequestParams & params) -> mcp::Task<mcp::CreateMessageResult> {
                        nlohmann::json request = sampling_to_chat_request(params);
                        nlohmann::json response = co_await boost::asio::co_spawn(sampling_pool->get_executor(),
                            [this, request = std::move(request)]() -> boost::asio::awaitable<nlohmann::json> {
                                co_return run_sampler(request);
                            },
                            boost::asio::use_awaitable);
                        co_return chat_response_to_sampling(response);
                    });
                } else {
                    SRV_WRN("MCP server '%s' asks for sampling, which needs a loaded model: not offered in router mode\n", name.c_str());
                }
            }

            mcp::Implementation info;
            info.name = "llama.cpp";
            info.version = llama_build_info();
            const mcp::ConnectResult connected = conn->client->sync().connect(info, mcp::ClientCapabilities{});
            SRV_INF("MCP '%s': connected, protocol %s\n", name.c_str(), connected.protocolVersion.c_str());
            conn->alive->store(true);
            return conn;
        } catch (const std::exception & e) {
            error = e.what();
            conn->close();
            return nullptr;
        }
    }

    // every page of tools/list
    std::vector<server_mcp_tool_def> list_all_tools(mcp_connection & conn, std::chrono::milliseconds timeout) {
        std::vector<server_mcp_tool_def> defs;
        std::optional<std::string> cursor;
        std::set<std::string> cursors_seen;
        for (int page = 0; page < MCP_MAX_TOOL_PAGES; page++) {
            mcp::RequestOptions request;
            request.timeout = timeout;
            const mcp::ListToolsResult result = conn.client->sync().list_tools(cursor, request);
            for (const auto & tool : result.tools) {
                server_mcp_tool_def def;
                def.server_name = conn.name;
                def.name = tool.name;
                def.description = tool.description.value_or("");
                if (!tool.inputSchema.is_null()) {
                    def.input_schema = from_sdk(tool.inputSchema);
                }
                defs.push_back(std::move(def));
            }
            if (!result.nextCursor || result.nextCursor->empty() || !cursors_seen.insert(*result.nextCursor).second) {
                return defs;
            }
            cursor = result.nextCursor;
        }
        SRV_WRN("MCP '%s': stopped listing tools after %d pages\n", conn.name.c_str(), MCP_MAX_TOOL_PAGES);
        return defs;
    }

    static bool same_tools(const std::vector<server_mcp_tool_def> & a, const std::vector<server_mcp_tool_def> & b) {
        return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const server_mcp_tool_def & x, const server_mcp_tool_def & y) {
            return x.name == y.name && x.description == y.description && x.input_schema.dump_safe() == y.input_schema.dump_safe();
        });
    }

    void request_refresh(const std::string & name) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (std::find(refresh_pending.begin(), refresh_pending.end(), name) == refresh_pending.end()) {
                refresh_pending.push_back(name);
            }
        }
        refresh_cv.notify_one();
    }

    void refresher_loop() {
        std::unique_lock<std::mutex> lock(mutex);
        while (true) {
            refresh_cv.wait(lock, [this]() { return stopping.load() || !refresh_pending.empty(); });
            if (stopping.load()) {
                return;
            }
            const std::string name = refresh_pending.front();
            refresh_pending.pop_front();
            server_slot * slot = find_slot(name);
            std::shared_ptr<mcp_connection> conn = slot ? slot->conn : nullptr;
            lock.unlock();
            if (conn && conn->is_alive()) {
                try {
                    auto defs = list_all_tools(*conn, std::chrono::milliseconds(slot->cfg.timeout_ms));
                    lock.lock();
                    if (!same_tools(slot->tools, defs)) {
                        SRV_INF("MCP '%s': tool list changed, %zu tools\n", name.c_str(), defs.size());
                        slot->tools = std::move(defs);
                        rebuild_registry_locked();
                    }
                    continue;
                } catch (const std::exception & e) {
                    SRV_WRN("MCP '%s': listing the tools again failed: %s\n", name.c_str(), e.what());
                }
            }
            lock.lock();
        }
    }

    nlohmann::json run_sampler(const nlohmann::json & request) {
        {
            std::lock_guard<std::mutex> lock(sampling_mutex);
            if (stopping.load()) {
                throw mcp::McpError(jsonrpc::g_INTERNAL_ERROR, "llama-server is shutting down");
            }
            sampling_active++;
        }
        struct release {
            impl * self;
            ~release() {
                {
                    std::lock_guard<std::mutex> lock(self->sampling_mutex);
                    self->sampling_active--;
                }
                self->sampling_cv.notify_all();
            }
        } guard{this};

        const json response = sampler(from_sdk(request), [this]() { return stopping.load(); });
        return to_sdk(response);
    }

    // nullptr while the server cools down after a failed connection, or during shutdown
    std::shared_ptr<mcp_connection> get_or_create(server_slot & slot) {
        auto usable = [&slot]() -> std::shared_ptr<mcp_connection> {
            if (slot.conn && slot.conn->is_alive()) {
                return slot.conn;
            }
            return nullptr;
        };
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping.load()) {
                return nullptr;
            }
            if (auto conn = usable()) {
                return conn;
            }
            if (std::chrono::steady_clock::now() < slot.retry_after) {
                return nullptr;
            }
        }

        std::lock_guard<std::mutex> connecting(slot.connect_mutex);
        std::shared_ptr<mcp_connection> stale;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping.load()) {
                return nullptr;
            }
            if (auto conn = usable()) {
                return conn; // another caller connected while this one waited
            }
            if (std::chrono::steady_clock::now() < slot.retry_after) {
                return nullptr;
            }
            stale = std::move(slot.conn);
        }
        if (stale) {
            SRV_WRN("MCP '%s' is no longer alive: %s\n", slot.cfg.name.c_str(), stale->diagnostics().c_str());
            stale->close();
        }

        std::string error;
        auto fresh = connect(slot.cfg, std::chrono::milliseconds(slot.cfg.timeout_ms), error);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!fresh) {
                SRV_WRN("MCP '%s': failed to start: %s\n", slot.cfg.name.c_str(), error.c_str());
                slot.retry_after = std::chrono::steady_clock::now() + std::chrono::seconds(MCP_COOLDOWN_SECONDS);
                return nullptr;
            }
            slot.conn = fresh;
        }
        // the list may have changed while no connection was open to hear about it
        request_refresh(slot.cfg.name);
        return fresh;
    }
};

//
// server_mcp
//

server_mcp::server_mcp() : pimpl(std::make_unique<impl>()) {}

server_mcp::~server_mcp() {
    shutdown();
    if (pimpl->refresher.joinable()) {
        pimpl->refresher.join();
    }
    std::vector<std::shared_ptr<mcp_connection>> to_close;
    {
        std::lock_guard<std::mutex> lock(pimpl->mutex);
        for (auto & slot : pimpl->slots) {
            if (slot->conn) {
                to_close.push_back(std::move(slot->conn));
            }
        }
    }
    for (auto & conn : to_close) {
        conn->close();
    }
    if (pimpl->sampling_pool) {
        pimpl->sampling_pool->join();
    }
}

void server_mcp::set_sampler(sampler_t sampler) {
    pimpl->sampler = std::move(sampler);
}

void server_mcp::shutdown() {
    {
        std::lock_guard<std::mutex> lock(pimpl->mutex);
        pimpl->stopping.store(true);
    }
    pimpl->refresh_cv.notify_all();
    // the sampler uses the server's routes, which go away after this returns
    std::unique_lock<std::mutex> lock(pimpl->sampling_mutex);
    pimpl->sampling_cv.wait(lock, [this]() { return pimpl->sampling_active == 0; });
}

bool server_mcp::empty() const {
    return pimpl->slots.empty();
}

void server_mcp::start(const common_params & params) {
    std::vector<server_mcp_server_config> configs;
    auto append = [&configs](const std::string & json_str) {
        try {
            auto parsed = server_mcp_server_config::parse_from_json(json_str);
            if (parsed.empty()) {
                SRV_WRN("%s", "MCP config: no servers found in JSON\n");
            }
            for (auto & p : parsed) {
                // names must be unique across both config sources: the slots key on the name
                const bool duplicate = std::any_of(configs.begin(), configs.end(),
                    [&p](const server_mcp_server_config & c) { return c.name == p.name; });
                if (duplicate) {
                    SRV_WRN("MCP config: duplicate server name '%s', skipping\n", p.name.c_str());
                    continue;
                }
                configs.push_back(std::move(p));
            }
        } catch (const std::exception & e) {
            throw std::runtime_error(std::string("failed to parse MCP config JSON: ") + e.what());
        }
    };
    if (!params.mcp_servers_config.empty()) {
        std::ifstream f(params.mcp_servers_config, std::ios::in);
        if (!f) {
            throw std::runtime_error("failed to open MCP config file: " + params.mcp_servers_config);
        }
        std::stringstream ss;
        ss << f.rdbuf();
        append(ss.str());
    }
    if (!params.mcp_servers_json.empty()) {
        append(params.mcp_servers_json);
    }

    if (configs.empty()) {
        return;
    }

    for (auto & cfg : configs) {
        auto slot = std::make_unique<impl::server_slot>();
        slot->cfg = std::move(cfg);
        pimpl->slots.push_back(std::move(slot));
    }
    if (pimpl->sampler) {
        pimpl->sampling_pool = std::make_unique<boost::asio::thread_pool>(1);
    }

    // bound warmup per server so an unresponsive one can't stall startup for the full per-call timeout
    for (auto & slot : pimpl->slots) {
        const auto timeout = std::min(std::chrono::milliseconds(slot->cfg.timeout_ms),
                                      std::chrono::milliseconds(std::chrono::seconds(MCP_WARMUP_TIMEOUT_SECONDS)));
        std::string error;
        auto conn = pimpl->connect(slot->cfg, timeout, error);
        if (!conn) {
            SRV_WRN("MCP warmup: failed to start '%s': %s\n", slot->cfg.name.c_str(), error.c_str());
            continue;
        }
        try {
            slot->tools = pimpl->list_all_tools(*conn, timeout);
        } catch (const std::exception & e) {
            SRV_WRN("MCP warmup: listing the tools of '%s' failed: %s\n", slot->cfg.name.c_str(), e.what());
        }
        SRV_INF("MCP warmup: '%s' discovered %zu tools\n", slot->cfg.name.c_str(), slot->tools.size());
        conn->close();
    }

    {
        std::lock_guard<std::mutex> lock(pimpl->mutex);
        pimpl->rebuild_registry_locked();
    }
    pimpl->refresher = std::thread([this]() { pimpl->refresher_loop(); });
}

std::vector<server_mcp_tool_def> server_mcp::list_tools() const {
    std::lock_guard<std::mutex> lock(pimpl->mutex);
    return pimpl->registry;
}

json server_mcp::call_tool(const std::string & server_name,
                           const std::string & tool_name,
                           const json & arguments,
                           const std::function<bool()> & should_stop) {
    impl::server_slot * slot = pimpl->find_slot(server_name);
    std::shared_ptr<mcp_connection> conn = slot ? pimpl->get_or_create(*slot) : nullptr;
    if (!conn) {
        return {{"error", "MCP server unavailable: " + server_name}};
    }

    // the SDK call blocks this thread, so another one watches should_stop and cancels the request
    mcp::CancellationToken token;
    std::mutex watch_mutex;
    std::condition_variable watch_cv;
    bool done = false;
    std::thread watcher([&]() {
        std::unique_lock<std::mutex> lock(watch_mutex);
        while (!watch_cv.wait_for(lock, std::chrono::milliseconds(25), [&done]() { return done; })) {
            if (pimpl->stopping.load() || (should_stop && should_stop())) {
                token.cancel("cancelled");
                return;
            }
        }
    });

    json response;
    try {
        mcp::RequestOptions request;
        request.timeout = std::chrono::milliseconds(slot->cfg.timeout_ms);
        request.cancellation = token;
        const mcp::CallToolResult result = conn->client->sync().call_tool(tool_name, to_sdk(arguments), request);
        response = mcp_result_to_response(from_sdk(nlohmann::json(result)));
    } catch (const mcp::McpError & e) {
        if (e.code() == jsonrpc::g_REQUEST_CANCELLED) {
            response = {{"error", "cancelled"}};
        } else if (e.code() == jsonrpc::g_REQUEST_TIMEOUT) {
            response = {{"error", "request timed out"}};
        } else {
            if (e.code() == jsonrpc::g_CONNECTION_CLOSED) {
                conn->alive->store(false);
            }
            response = {{"error", e.message()}};
        }
    } catch (const std::exception & e) {
        conn->alive->store(false); // a transport failure: connect again on the next call
        response = {{"error", e.what()}};
    }

    {
        std::lock_guard<std::mutex> lock(watch_mutex);
        done = true;
    }
    watch_cv.notify_all();
    watcher.join();
    return response;
}
