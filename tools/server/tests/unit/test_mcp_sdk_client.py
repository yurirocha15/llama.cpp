#!/usr/bin/env python3
"""
Tests for the MCP client built on mcp-cpp-sdk (LLAMA_SERVER_MCP_SDK, on by default).

Invariants verified:
1. Every page of tools/list ends up in /tools
2. notifications/tools/list_changed updates /tools, and the new tool can be called
3. Streamable HTTP servers ("url") are listed and called, with their bearer token
4. "protocol" pins the version initialize names; the default probes with server/discover first
5. Embedded resources and structured content render as text
6. "sampling": true answers sampling/createMessage with the loaded model; without it no sampling is offered
"""
import json
import os
import subprocess
import sys
import tempfile
import time

import pytest

from utils import *

pytestmark = pytest.mark.skipif(os.environ.get("LLAMA_SERVER_MCP_SDK", "1") == "0",
                                reason="llama-server is built without LLAMA_SERVER_MCP_SDK")

FIXTURES_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "fixtures")
MCP_SDK_SERVER = os.path.join(FIXTURES_DIR, "mcp_sdk_features_server.py")

server: ServerProcess


def _mcp_config_json(servers: dict) -> str:
    return json.dumps({"mcpServers": servers})


def _stdio(*args: str, **extra) -> dict:
    return {"command": sys.executable, "args": [MCP_SDK_SERVER, *args], **extra}


def _start_router(mcp_json: str) -> ServerProcess:
    srv = ServerPreset.router()
    srv.no_ui = True
    srv.mcp_servers_json = mcp_json
    srv.start()
    return srv


def _tool_names(srv: ServerProcess) -> list:
    res = srv.make_request("GET", "/tools")
    assert res.status_code == 200, res.body
    return [t.get("tool", "") or t.get("definition", {}).get("function", {}).get("name", "") for t in res.body]


def _call(srv: ServerProcess, tool: str, params: dict | None = None) -> dict:
    res = srv.make_request("POST", "/tools", data={"tool": tool, "params": params or {}})
    assert res.status_code == 200, res.body
    return res.body


def _read_log(path: str) -> list:
    with open(path) as f:
        return [json.loads(line) for line in f if line.strip()]


def test_mcp_all_tool_pages_listed():
    global server
    server = _start_router(_mcp_config_json({"paged": _stdio("--pages", "3")}))
    try:
        names = _tool_names(server)
        for tool in ("echo", "add_tool", "ask", "resource", "structured"):
            assert f"paged_{tool}" in names, names
    finally:
        server.stop()


def test_mcp_list_changed_updates_tools():
    global server
    server = _start_router(_mcp_config_json({"dyn": _stdio()}))
    try:
        assert "dyn_late" not in _tool_names(server)
        body = _call(server, "dyn_add_tool")
        assert body.get("plain_text_response") == "added", body

        deadline = time.time() + 10
        while "dyn_late" not in _tool_names(server):
            assert time.time() < deadline, "dyn_late never appeared in /tools"
            time.sleep(0.1)

        body = _call(server, "dyn_late")
        assert body.get("plain_text_response") == "late ok", body
    finally:
        server.stop()


def test_mcp_http_server():
    global server
    with tempfile.TemporaryDirectory() as tmp:
        port_file = os.path.join(tmp, "port")
        fixture = subprocess.Popen([sys.executable, MCP_SDK_SERVER, "--http", port_file, "--token", "secret"])
        try:
            deadline = time.time() + 10
            while not os.path.exists(port_file):
                assert time.time() < deadline, "the HTTP fixture did not start"
                time.sleep(0.05)
            with open(port_file) as f:
                url = f"http://127.0.0.1:{f.read().strip()}/mcp"

            server = _start_router(_mcp_config_json({
                "web": {"url": url, "headers": {"Authorization": "Bearer secret"}},
                "denied": {"url": url, "headers": {"Authorization": "Bearer wrong"}},
            }))
            try:
                names = _tool_names(server)
                assert "web_echo" in names, names
                assert not any(n.startswith("denied_") for n in names), names

                body = _call(server, "web_echo", {"message": "over http"})
                assert body.get("plain_text_response") == "echo: over http", body
            finally:
                server.stop()
        finally:
            fixture.kill()
            fixture.wait()


def test_mcp_protocol_pinned_and_probed():
    global server
    with tempfile.TemporaryDirectory() as tmp:
        pinned_log = os.path.join(tmp, "pinned.jsonl")
        probed_log = os.path.join(tmp, "probed.jsonl")
        server = _start_router(_mcp_config_json({
            "pinned": _stdio("--log", pinned_log, protocol="2025-03-26"),
            "probed": _stdio("--log", probed_log),
        }))
        try:
            pinned = _read_log(pinned_log)
            assert pinned[0]["method"] == "initialize", pinned[0]
            assert pinned[0]["params"]["protocolVersion"] == "2025-03-26", pinned[0]

            probed = [m.get("method") for m in _read_log(probed_log)]
            assert probed[0] == "server/discover", probed
            assert "initialize" in probed, probed
        finally:
            server.stop()


def test_mcp_resource_and_structured_content():
    global server
    server = _start_router(_mcp_config_json({"content": _stdio()}))
    try:
        assert _call(server, "content_resource").get("plain_text_response") == "resource text"
        structured = json.loads(_call(server, "content_structured")["plain_text_response"])
        assert structured == {"answer": 42}, structured
    finally:
        server.stop()


def test_mcp_sampling_with_the_loaded_model():
    global server
    server = ServerPreset.tinyllama2()
    server.no_ui = True
    server.mcp_servers_json = _mcp_config_json({
        "sampler": _stdio(sampling=True),
        "plain": _stdio(),
    })
    server.start()
    try:
        body = _call(server, "sampler_ask", {"question": "Once upon a time"})
        assert "error" not in body, body
        text = body["plain_text_response"]
        assert text.startswith("model "), text
        assert len(text.split(": ", 1)[1]) > 0, text

        body = _call(server, "plain_ask", {"question": "Once upon a time"})
        assert body.get("error") == "the client does not offer sampling", body
    finally:
        server.stop()
