"""Serve a versioned nxtor catalog over HTTP on the local network."""

import argparse
import gzip
import hashlib
import json
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from ipaddress import IPv4Address
from pathlib import Path


def accepts_gzip(header):
    for entry in header.lower().split(","):
        coding, separator, options = entry.strip().partition(";")
        if coding.strip() == "gzip":
            if not separator:
                return True
            name, _, value = options.strip().partition("=")
            try:
                return name.strip() == "q" and 0 < float(value) <= 1
            except ValueError:
                return False
    return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bind_address", type=IPv4Address, help="IPv4 address of this PC on the local network")
    parser.add_argument("catalog", type=Path, nargs="?", default=Path(__file__).with_name("catalog.example.json"),
                        help="versioned catalog file (defaults to the bundled example)")
    parser.add_argument("--port", type=int, default=8080, help="HTTP port (default: 8080)")
    args = parser.parse_args()
    if not args.catalog.is_file():
        parser.error(f"catalog file does not exist: {args.catalog}")
    if not 0 <= args.port <= 65535:
        parser.error("--port must be between 0 and 65535")

    class CatalogHandler(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path.partition("?")[0] != "/nxtor.json":
                self.send_error(HTTPStatus.NOT_FOUND)
                return
            try:
                data = args.catalog.read_bytes()
            except OSError:
                self.send_error(HTTPStatus.SERVICE_UNAVAILABLE, "Could not read the catalog file")
                return

            tag = '"' + hashlib.sha256(data).hexdigest() + '"'
            validators = self.headers.get("If-None-Match", "").split(",")
            unchanged = any(value.strip().removeprefix("W/") in ("*", tag) for value in validators)
            self.send_response(HTTPStatus.NOT_MODIFIED if unchanged else HTTPStatus.OK)
            self.send_header("ETag", "W/" + tag)
            self.send_header("Cache-Control", "no-cache")
            self.send_header("Vary", "Accept-Encoding")
            if unchanged:
                self.end_headers()
                return
            if accepts_gzip(self.headers.get("Accept-Encoding", "")):
                data = gzip.compress(data, compresslevel=6, mtime=0)
                self.send_header("Content-Encoding", "gzip")
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    try:
        with ThreadingHTTPServer((str(args.bind_address), args.port), CatalogHandler) as server:
            address, port = server.server_address
            if args.bind_address.is_unspecified:
                address = "PC_LAN_IP"
            url = f"http://{address}:{port}/nxtor.json"
            settings = {"catalog": {"url": url, "refresh_seconds": 5}}
            print(f"Serving {args.catalog} at {url}", flush=True)
            print(f"Copy to /switch/nxtor/settings.json on the microSD card:\n{json.dumps(settings, indent=2)}",
                  flush=True)
            print("Press Ctrl+C to stop.", flush=True)
            server.serve_forever()
    except KeyboardInterrupt:
        return
    except OSError as error:
        parser.exit(1, f"Could not start the catalog server: {error}\n")


if __name__ == "__main__":
    main()
