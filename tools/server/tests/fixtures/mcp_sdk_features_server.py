#!/usr/bin/env python3
"""
MCP server for the tests of the client built on mcp-cpp-sdk.

Speaks line-delimited JSON-RPC over stdio, or Streamable HTTP with --http.

  --pages N         split tools/list into N pages linked by nextCursor
  --log PATH        append every message received to PATH, one JSON object per line
  --http PORT_FILE  serve Streamable HTTP on 127.0.0.1 and write the chosen port to PORT_FILE
  --token TOKEN     with --http, answer 401 unless the request has "Authorization: Bearer TOKEN"

Tools:
  echo        returns its message
  add_tool    adds the tool "late", sends notifications/tools/list_changed, then returns
  ask         sends sampling/createMessage to the client and returns the sampled text
  resource    returns an embedded text resource
  structured  returns structured content only
"""
import argparse
import http.server
import json
import os
import sys
import threading

LEGACY_VERSIONS = ["2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"]

TOOLS = [
    {"name": "echo", "description": "Echo back the input message",
     "inputSchema": {"type": "object", "properties": {"message": {"type": "string"}}, "required": ["message"]}},
    {"name": "add_tool", "description": "Add the tool late",
     "inputSchema": {"type": "object", "properties": {}}},
    {"name": "ask", "description": "Ask the client's model",
     "inputSchema": {"type": "object", "properties": {"question": {"type": "string"}}, "required": ["question"]}},
    {"name": "resource", "description": "Return an embedded resource",
     "inputSchema": {"type": "object", "properties": {}}},
    {"name": "structured", "description": "Return structured content",
     "inputSchema": {"type": "object", "properties": {}}},
]
LATE_TOOL = {"name": "late", "description": "Added at run time", "inputSchema": {"type": "object", "properties": {}}}


class Server:
    def __init__(self, args, send):
        self.args = args
        self.send = send  # writes a message to the client, or None over HTTP
        self.tools = list(TOOLS)
        self.client_capabilities = {}
        self.log_lock = threading.Lock()

    def log(self, message):
        if self.args.log:
            with self.log_lock, open(self.args.log, "a") as f:
                f.write(json.dumps(message) + "\n")

    def page(self, cursor):
        pages = max(1, self.args.pages)
        size = -(-len(self.tools) // pages)
        index = int(cursor) if cursor else 0
        result: dict = {"tools": self.tools[index * size:(index + 1) * size]}
        if index + 1 < pages and (index + 1) * size < len(self.tools):
            result["nextCursor"] = str(index + 1)
        return result

    def call_tool(self, name, arguments, ask_client):
        if name == "echo":
            return {"content": [{"type": "text", "text": "echo: " + arguments.get("message", "")}]}
        if name == "add_tool":
            if LATE_TOOL not in self.tools:
                self.tools.append(LATE_TOOL)
            if self.send:
                self.send({"jsonrpc": "2.0", "method": "notifications/tools/list_changed"})
            return {"content": [{"type": "text", "text": "added"}]}
        if name == "late":
            return {"content": [{"type": "text", "text": "late ok"}]}
        if name == "resource":
            return {"content": [{"type": "resource", "resource": {
                "uri": "test://note", "mimeType": "text/plain", "text": "resource text"}}]}
        if name == "structured":
            return {"content": [], "structuredContent": {"answer": 42}}
        if name == "ask":
            if "sampling" not in self.client_capabilities or ask_client is None:
                return {"isError": True, "content": [{"type": "text", "text": "the client does not offer sampling"}]}
            reply = ask_client({
                "messages": [{"role": "user", "content": {"type": "text", "text": arguments.get("question", "")}}],
                "systemPrompt": "Continue the story.",
                "maxTokens": 8,
            })
            if "error" in reply:
                return {"isError": True, "content": [{"type": "text", "text": "sampling failed: " + reply["error"].get("message", "")}]}
            result = reply["result"]
            return {"content": [{"type": "text", "text": "model " + result.get("model", "") + ": " + result["content"].get("text", "")}]}
        return None

    def handle(self, message, ask_client):
        """Returns the response to a request, or None for a notification."""
        self.log(message)
        method = message.get("method")
        req_id = message.get("id")
        params = message.get("params") or {}
        if req_id is None:
            return None
        if method == "initialize":
            self.client_capabilities = params.get("capabilities", {})
            requested = params.get("protocolVersion")
            version = requested if requested in LEGACY_VERSIONS else LEGACY_VERSIONS[0]
            return {"jsonrpc": "2.0", "id": req_id, "result": {
                "protocolVersion": version,
                "capabilities": {"tools": {"listChanged": True}},
                "serverInfo": {"name": "sdk-features-test", "version": "1.0"}}}
        if method == "tools/list":
            return {"jsonrpc": "2.0", "id": req_id, "result": self.page(params.get("cursor"))}
        if method == "tools/call":
            result = self.call_tool(params.get("name"), params.get("arguments") or {}, ask_client)
            if result is None:
                return {"jsonrpc": "2.0", "id": req_id, "error": {"code": -32602, "message": "Unknown tool"}}
            return {"jsonrpc": "2.0", "id": req_id, "result": result}
        if method == "ping":
            return {"jsonrpc": "2.0", "id": req_id, "result": {}}
        return {"jsonrpc": "2.0", "id": req_id, "error": {"code": -32601, "message": f"Method not found: {method}"}}


def serve_stdio(args):
    out_lock = threading.Lock()

    def send(message):
        with out_lock:
            sys.stdout.write(json.dumps(message) + "\n")
            sys.stdout.flush()

    server = Server(args, send)
    lines = iter(sys.stdin)
    next_id = [0]

    def ask_client(params):
        next_id[0] += 1
        request_id = f"fixture-{next_id[0]}"
        send({"jsonrpc": "2.0", "id": request_id, "method": "sampling/createMessage", "params": params})
        for line in lines:
            line = line.strip()
            if not line:
                continue
            message = json.loads(line)
            if message.get("id") == request_id and "method" not in message:
                return message
            response = server.handle(message, None)  # e.g. a ping while the question is open
            if response:
                send(response)
        return {"error": {"message": "stdin closed"}}

    for line in lines:
        line = line.strip()
        if not line:
            continue
        try:
            message = json.loads(line)
        except json.JSONDecodeError:
            continue
        response = server.handle(message, ask_client)
        if response:
            send(response)


def serve_http(args):
    server = Server(args, None)

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, format, *args):
            pass

        def reply(self, status, body=None):
            data = json.dumps(body).encode() if body is not None else b""
            self.send_response(status)
            if body is not None:
                self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            self.reply(405)

        def do_DELETE(self):
            self.reply(405)

        def do_POST(self):
            if args.token and self.headers.get("Authorization") != "Bearer " + args.token:
                self.reply(401, {"error": "unauthorized"})
                return
            version = self.headers.get("MCP-Protocol-Version")
            if version and version not in LEGACY_VERSIONS:
                self.reply(400, {"jsonrpc": "2.0", "id": None,
                                 "error": {"code": -32000, "message": f"Unsupported protocol version: {version}"}})
                return
            message = json.loads(self.rfile.read(int(self.headers.get("Content-Length", "0"))))
            response = server.handle(message, None)
            if response is None:
                self.reply(202)
            else:
                self.reply(200, response)

    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    with open(args.http + ".tmp", "w") as f:
        f.write(str(httpd.server_address[1]))
    os.replace(args.http + ".tmp", args.http)
    httpd.serve_forever()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--pages", type=int, default=1)
    parser.add_argument("--log")
    parser.add_argument("--http")
    parser.add_argument("--token")
    args = parser.parse_args()
    if args.http:
        serve_http(args)
    else:
        serve_stdio(args)


if __name__ == "__main__":
    main()
