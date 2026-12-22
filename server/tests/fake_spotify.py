"""A local stand-in for accounts.spotify.com and api.spotify.com that answers as the real ones do and records what
it was sent. Tests change its fields to make it misbehave."""

import base64
import json
import secrets
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

CLIENT_ID = "fake-client-id"
CLIENT_SECRET = "fake-client-secret-9f8e7d6c5b4a"


def track(name: str, *artists: str) -> dict:
    return {"name": name, "artists": [{"name": a} for a in artists], "available_markets": ["GB"] * 50}


class FakeSpotify:
    def __init__(self) -> None:
        self.requests: list[dict] = []
        self.scope = "user-top-read user-read-recently-played"
        self.expires_in = 3600
        self.token_status = 200
        self.chunked = False
        self.return_refresh = True
        self.top = [track("Clair de Lune", "Claude Debussy"), track("Gymnopédie No. 1", "Erik Satie")]
        self.recent = [
            track("Clair de lune (Remastered 2011)", "Claude Debussy"),
            track("River Flows in You", "Yiruma"),
        ]
        self.access_tokens: set[str] = set()
        self.refresh_tokens: set[str] = set()
        self.revoke_all_access = False
        # an answer for every API call instead of the tracks, such as 403 or 429
        self.api_status: int | None = None
        # the raw text of the next token answer, in place of the JSON the fake builds
        self.token_body: bytes | None = None
        # extra fields put into the next token answers, to make them malformed
        self.token_extra: dict = {}
        fake = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def _reply(self, status: int, body: dict) -> None:
                raw = json.dumps(body).encode()
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Connection", "close")
                if fake.chunked:
                    self.send_header("Transfer-Encoding", "chunked")
                    self.end_headers()
                    for i in range(0, len(raw), 100):
                        piece = raw[i : i + 100]
                        self.wfile.write(f"{len(piece):x}\r\n".encode() + piece + b"\r\n")
                    self.wfile.write(b"0\r\n\r\n")
                else:
                    self.send_header("Content-Length", str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                self.close_connection = True

            def do_POST(self):  # noqa: N802
                length = int(self.headers.get("content-length", 0))
                form = {k: v[0] for k, v in parse_qs(self.rfile.read(length).decode()).items()}
                fake.requests.append(
                    {"method": "POST", "path": self.path, "form": form, "headers": dict(self.headers)}
                )
                expected = "Basic " + base64.b64encode(f"{CLIENT_ID}:{CLIENT_SECRET}".encode()).decode()
                if self.path != "/api/token" or self.headers.get("authorization") != expected:
                    return self._reply(400, {"error": "invalid_client"})
                if fake.token_status != 200:
                    return self._reply(fake.token_status, {"error": "invalid_grant"})
                grant = form.get("grant_type")
                if (
                    grant == "authorization_code"
                    and form.get("code", "").startswith("good-")
                    or grant == "refresh_token"
                    and form.get("refresh_token") in fake.refresh_tokens
                ):
                    pass
                else:
                    return self._reply(400, {"error": "invalid_grant"})
                access = "acc-" + secrets.token_hex(8)
                fake.access_tokens.add(access)
                body = {
                    "access_token": access,
                    "token_type": "Bearer",
                    "expires_in": fake.expires_in,
                    "scope": fake.scope,
                }
                if grant == "authorization_code" or fake.return_refresh:
                    refresh = "ref-" + secrets.token_hex(8)
                    fake.refresh_tokens.add(refresh)
                    body["refresh_token"] = refresh
                    if grant == "refresh_token":
                        # strict rotation: a refresh token that was swapped for a new one never works again
                        fake.refresh_tokens.discard(form["refresh_token"])
                body.update(fake.token_extra)
                if fake.token_body is not None:
                    return self._raw(200, fake.token_body)
                self._reply(200, body)

            def _raw(self, status: int, raw: bytes) -> None:
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(raw)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(raw)
                self.close_connection = True

            def do_GET(self):  # noqa: N802
                fake.requests.append({"method": "GET", "path": self.path, "headers": dict(self.headers)})
                token = self.headers.get("authorization", "").removeprefix("Bearer ")
                if fake.api_status is not None:
                    return self._reply(fake.api_status, {"error": {"status": fake.api_status}})
                if fake.revoke_all_access or token not in fake.access_tokens:
                    return self._reply(401, {"error": {"status": 401, "message": "The access token expired"}})
                path = urlsplit(self.path).path
                if path == "/v1/me/top/tracks":
                    return self._reply(200, {"items": fake.top})
                if path == "/v1/me/player/recently-played":
                    return self._reply(
                        200,
                        {"items": [{"track": t, "played_at": "2026-12-01T10:00:00Z"} for t in fake.recent]},
                    )
                self._reply(404, {"error": {"status": 404}})

            def log_message(self, *args):
                return

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        self.url = f"http://127.0.0.1:{self.server.server_port}"
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def paths(self) -> list[str]:
        return [urlsplit(r["path"]).path for r in self.requests]

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()
