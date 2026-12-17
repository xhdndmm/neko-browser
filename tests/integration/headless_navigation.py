"""Exercise the production CLI and HTTP stack using a local redirect."""

import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer


class Site(BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.requests.append(self.path)
        if self.path == "/entry":
            self.send_response(302)
            self.send_header("Location", "/landing/index.html")
            self.end_headers()
            return
        resources = {
            "/landing/index.html": (
                "text/html",
                b'<link rel="stylesheet" href="main.css">'
                b'<body><script src="main.js"></script></body>',
            ),
            "/landing/main.js": (
                "text/javascript",
                b'document.body.setAttribute("data-path", location.pathname)',
            ),
            "/landing/main.css": ("text/css", b"body { color: blue }"),
        }
        if self.path not in resources:
            self.send_error(404)
            return
        kind, data = resources[self.path]
        self.send_response(200)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def main():
    with HTTPServer(("127.0.0.1", 0), Site) as site, tempfile.TemporaryDirectory() as profile:
        site.requests = []
        thread = threading.Thread(target=site.serve_forever, daemon=True)
        thread.start()
        try:
            result = subprocess.run(
                [sys.argv[1], "--headless", "--profile", profile, "--dump-dom", "--url",
                 f"http://127.0.0.1:{site.server_port}/entry"],
                check=True, stdout=subprocess.PIPE, timeout=30,
            )
        finally:
            site.shutdown()
            thread.join()
        if b'data-path="/landing/index.html"' not in result.stdout:
            raise AssertionError((site.requests, result.stdout))
        if site.requests.count("/landing/main.css") != 1 or "/main.css" in site.requests:
            raise AssertionError(site.requests)


if __name__ == "__main__":
    main()
