"""Regression tests against a local GitHub REST fixture; no credentials required."""
import collections
import http.server
import json
import subprocess
import sys
import threading
import time
import urllib.parse


class Fixture(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, mode):
        super().__init__(("127.0.0.1", 0), Handler)
        self.mode = mode
        self.calls = collections.Counter()
        self.failures = []
        self.base = f"http://127.0.0.1:{self.server_port}"
        self.cache_requests = []


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def respond(self, status, data=None, headers=None):
        body = json.dumps(data).encode() if data is not None else b""
        self.send_response(status)
        for key, value in (headers or {}).items():
            self.send_header(key, str(value))
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def do_GET(self):
        server = self.server
        url = urllib.parse.urlsplit(self.path)
        query = urllib.parse.parse_qs(url.query)
        path = url.path
        page = int(query.get("page", ["1"])[0])
        key = (path, page)
        server.calls[key] += 1
        count = server.calls[key]
        mode = server.mode
        if self.headers.get("Authorization") != "Bearer test-token":
            server.failures.append("missing authorization")

        if mode in ("rate", "primary", "forbidden"):
            if mode == "rate":
                self.respond(403, {"message": "secondary rate limit"}, {"Retry-After": 60})
            elif mode == "primary":
                self.respond(200, {"login": "o"}, {"X-RateLimit-Remaining": 0,
                             "X-RateLimit-Reset": int(time.time()) + 60})
            elif count == 1:
                self.respond(403, {"message": "Resource not accessible by personal access token"})
            else:
                self.respond(200, {"login": "o"})
            return
        if mode == "cancel":
            # Keep the response in flight until libcurl's progress callback cancels it.
            time.sleep(4)
            self.respond(200, {"login": "o"})
            return
        if mode == "cache":
            ident = int(path.split("/")[-2])
            server.cache_requests.append((ident, self.headers.get("If-None-Match")))
            self.respond(200, [{"state": "success"}], {"ETag": f'"{ident}"'})
            return
        if mode == "search-limit":
            self.respond(200, {"items": [], "total_count": 1001, "incomplete_results": False})
            return
        if mode == "poller":
            if path == "/user":
                self.respond(200, {"login": "o"})
            elif path == "/user/repos":
                self.respond(200, [{"full_name": "o/r", "owner": {"login": "o"}}])
            elif path.endswith("/actions/runs"):
                self.respond(200, {"workflow_runs": []})
            elif path == "/search/issues":
                self.respond(200, {"items": [], "total_count": 0})
            elif path.endswith("/issues") or path.endswith("/pulls"):
                self.respond(500 if count == 1 else 200,
                             {"message": "temporary failure"} if count == 1 else [])
            elif path.endswith("/deployments"):
                self.respond(200, [{"id": 1, "environment": "test"}])
            elif path.endswith("/statuses"):
                self.respond(500 if count == 2 else 200,
                             {"message": "status unavailable"} if count == 2 else
                             [{"state": "success" if count == 1 else "failure"}])
            else:
                self.respond(404, {"message": "unknown endpoint"})
            return

        if path.endswith("/pulls"):
            headers = {"ETag": '"first"'}
            if page == 1:
                headers["Link"] = f'<{server.base}{path}?per_page=100&page=2>; rel="next"'
                # Deliberately omit Link on 304: it must be recovered from the ETag cache.
                if self.headers.get("If-None-Match"):
                    self.respond(304)
                else:
                    self.respond(200, [{"id": 1, "title": "first"}], headers)
            elif mode == "partial" and count == 1:
                self.respond(500, {"message": "page two unavailable"})
            else:
                self.respond(200, [{"id": 2, "title": "updated" if count > 1 else "second"}],
                             {"ETag": f'"second-{count}"'})
        elif path.endswith("/issues") and path != "/search/issues":
            if page == 1:
                self.respond(200, [{"number": 1, "pull_request": {}}],
                             {"Link": f'<{server.base}{path}?page=2>; rel="next"'})
            else:
                self.respond(200, [{"number": 2}])
        elif path == "/search/issues":
            if query.get("q") != ["is:issue author:someone & label:a+b"]:
                server.failures.append("query was not URL encoded")
            headers = {"Link": f'<{server.base}{self.path}&page=2>; rel="next"'} if page == 1 else {}
            self.respond(200, {"items": [{"number": page}], "total_count": 2}, headers)
        else:
            self.respond(404, {"message": "unknown endpoint"})


def run(executable, mode):
    server = Fixture(mode)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        result = subprocess.run([executable, server.base, mode], capture_output=True, text=True, timeout=15)
        assert result.returncode == 0, result.stdout + result.stderr
        assert not server.failures, server.failures
        if mode in ("rate", "primary"):
            assert sum(server.calls.values()) == 1, "request sent during rate-limit cooldown"
        if mode == "forbidden":
            assert sum(server.calls.values()) == 2, "permission failure started cooldown"
        if mode == "cache":
            assert server.cache_requests[-3:] == [(514, '"514"'), (1, None), (514, None)], server.cache_requests[-3:]
        print(f"[ OK ] {mode}")
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


if __name__ == "__main__":
    for scenario in ("pagination", "partial", "search-limit", "rate", "primary", "forbidden", "cancel", "cache", "poller"):
        run(sys.argv[1], scenario)
