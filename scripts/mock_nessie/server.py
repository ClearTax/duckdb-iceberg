"""HTTP front end of the mock Nessie v2 API (Python standard library).

Serves one NessieModel on two ports: an open one, and one that requires ``Authorization: Bearer <AUTH_TOKEN>``.
Test views, readable with DuckDB's read_json:

- ``GET /__mock/commits``: the applied commits, with one row per operation
- ``GET /__mock/requests``: the API requests received (method, path, query)
"""

import json
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qsl, unquote, urlsplit

from .model import NessieError, NessieModel


AUTH_TOKEN = "mock-nessie-token"
API_PREFIX = "/api/v2/trees/"


class _Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server: "_Server"  # pyright: ignore[reportIncompatibleVariableOverride]

    def log_message(self, format, *args):
        pass

    def _send(self, status, body):
        data = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def _body(self):
        length = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(length) if length else b""
        if not raw:
            return {}
        try:
            body = json.loads(raw)
        except json.JSONDecodeError as error:
            raise NessieError(400, f"Request body is not JSON: {error}")
        if not isinstance(body, dict):
            raise NessieError(400, "Request body must be a JSON object")
        return body

    def _handle(self, method):
        server = self.server
        url = urlsplit(self.path)
        path = unquote(url.path)
        query = dict(parse_qsl(url.query, keep_blank_values=True))
        try:
            if path.startswith("/__mock/"):
                return self._control(method, path)
            if server.require_token and self.headers.get("Authorization") != f"Bearer {AUTH_TOKEN}":
                raise NessieError(401, "Unauthorized", "UNAUTHORIZED")
            if not path.startswith(API_PREFIX):
                raise NessieError(404, f"Unknown path {path}", "NOT_FOUND")
            server.model.record(method, path, query)
            rest = path[len(API_PREFIX) :]
            if method == "GET" and "/" not in rest:
                return self._send(200, server.model.get_reference(rest))
            ref, _, action = rest.partition("/")
            if method == "POST" and action == "contents":
                return self._send(200, server.model.get_contents(ref, self._body()))
            if method == "GET" and action == "entries":
                return self._send(200, server.model.get_entries(ref, query))
            if method == "POST" and action == "history/commit":
                return self._send(200, server.model.commit(ref, self._body()))
            raise NessieError(404, f"Unsupported {method} {path}", "NOT_FOUND")
        except NessieError as error:
            self._send(error.status, error.body())
        except (BrokenPipeError, ConnectionResetError):
            # The client stopped reading (read_json probes the size of a response before reading it)
            return None
        except Exception as error:  # noqa: BLE001 - report any server bug to the client and the log
            server.errors.append(f"{method} {self.path}: {error!r}")
            self._send(500, {"status": 500, "reason": "INTERNAL", "message": repr(error)})

    def _control(self, method, path):
        model = self.server.model
        if method == "GET" and path == "/__mock/commits":
            with model.lock:
                rows = [
                    dict(operation, seq=commit["seq"], branch=commit["branch"], message=commit["message"])
                    for commit in model.commits
                    for operation in commit["operations"]
                ]
            return self._send(200, rows)
        if method == "GET" and path == "/__mock/requests":
            with model.lock:
                return self._send(200, list(model.requests))
        if method == "GET" and path == "/__mock/status":
            return self._send(200, {"commits": len(model.commits), "errors": len(self.server.errors)})
        if method == "POST" and path == "/__mock/stop":
            if self.headers.get("X-Mock-Token") != self.server.control_token:
                raise NessieError(403, "Wrong control token", "FORBIDDEN")
            self._send(200, {"stopping": True})
            self.server.stop_requested.set()
            return None
        raise NessieError(404, f"Unknown control path {path}", "NOT_FOUND")

    def do_GET(self):
        self._handle("GET")

    def do_POST(self):
        self._handle("POST")


class _Server(ThreadingHTTPServer):
    daemon_threads = True
    # Concurrent tests open many connections at once; the default backlog of 5 resets some of them
    request_queue_size = 128

    def __init__(self, port, model, require_token, control_token, stop_requested, errors):
        super().__init__(("127.0.0.1", port), _Handler)
        self.model = model
        self.require_token = require_token
        self.control_token = control_token
        self.stop_requested = stop_requested
        self.errors = errors


class MockNessie:
    """The open server on ``port`` and the token-protected one on ``auth_port``, sharing one model."""

    def __init__(self, port, auth_port, control_token, page_size=2):
        self.model = NessieModel(page_size=page_size)
        self.stop_requested = threading.Event()
        self.errors = []
        self.servers = [
            _Server(port, self.model, False, control_token, self.stop_requested, self.errors),
            _Server(auth_port, self.model, True, control_token, self.stop_requested, self.errors),
        ]
        self.threads = []

    def __enter__(self):
        for server in self.servers:
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            self.threads.append(thread)
        return self

    def __exit__(self, *exc):
        for server in self.servers:
            server.shutdown()
            server.server_close()
        return False
