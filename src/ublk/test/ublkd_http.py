#   Copyright The Overlaybd Authors
#
#   Licensed under the Apache License, Version 2.0 (the "License");
#   you may not use this file except in compliance with the License.
#   You may obtain a copy of the License at
#
#       http://www.apache.org/licenses/LICENSE-2.0
#
#   Unless required by applicable law or agreed to in writing, software
#   distributed under the License is distributed on an "AS IS" BASIS,
#   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#   See the License for the specific language governing permissions and
#   limitations under the License.
"""Minimal Unix-domain socket HTTP/1.1 JSON client for overlaybd-ublkd tests."""
import json
import socket


def ublkd_http(sock_path, method, path, body=None, timeout=15):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        s.settimeout(timeout)
        s.connect(sock_path)
        data = json.dumps(body).encode() if body is not None else b""
        s.sendall(
            (
                f"{method} {path} HTTP/1.1\r\nHost: localhost\r\n"
                f"Content-Length: {len(data)}\r\nConnection: close\r\n\r\n"
            ).encode()
            + data
        )
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = s.recv(65536)
            if not chunk:
                break
            buf += chunk
        head, _, payload = buf.partition(b"\r\n\r\n")
        clen = 0
        for line in head.split(b"\r\n")[1:]:
            if line.lower().startswith(b"content-length:"):
                clen = int(line.split(b":", 1)[1].strip())
        while len(payload) < clen:
            chunk = s.recv(65536)
            if not chunk:
                break
            payload += chunk
    finally:
        s.close()
    parts = head.split(b"\r\n")[0].split()
    status = int(parts[1]) if len(parts) >= 2 else 0
    return status, payload[:clen].decode(errors="replace")
