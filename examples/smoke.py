# SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0

"""Runs an example, checks what it answers and that it stops cleanly.

usage: smoke.py NAME PROGRAM
"""

import http.client
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
from urllib.parse import urlsplit


def check(got, want):
    if got != want:
        raise AssertionError(f"got {got!r}, expected {want!r}")


def request(port, method, path, body=None, headers={}):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    c.request(method, path, body, headers)
    r = c.getresponse()
    data = r.read()
    c.close()
    return r.status, r.headers, data


def hello(port, _):
    status, _, body = request(port, "GET", "/hello/you%20all")
    check((status, body), (200, b"Hello, you all!\n"))
    check(request(port, "GET", "/nope")[0], 404)
    check(request(port, "POST", "/")[0], 405)


def notes(port, _):
    base = "/api/notes"
    headers = {
        "Authorization": "Bearer secret",
        "Content-Type": "application/json",
    }

    def add(text, headers=headers):
        status, h, body = request(port, "POST", base, text, headers)
        return status, h, json.loads(body)

    check(json.loads(request(port, "GET", base)[2]), {"notes": []})
    check(add("{}", {"Content-Type": "application/json"})[0], 401)
    for bad in ["{}", '{"title": ""}', '{"title": 1}', "{", '{"id": 1}']:
        status, _, body = add(bad)
        check((status, body["status"]), (400, 400))

    status, h, note = add('{"title": "Milk", "text": "2 l"}')
    check((status, note), (201, {"id": 1, "title": "Milk", "text": "2 l"}))
    check(json.loads(request(port, "GET", h["Location"])[2]), note)
    check(add('{"title": "Second"}')[0], 201)
    check(len(json.loads(request(port, "GET", base)[2])["notes"]), 2)

    check(request(port, "DELETE", base + "/1")[0], 401)
    check(request(port, "DELETE", base + "/1", headers=headers)[0], 204)
    check(request(port, "GET", base + "/1")[0], 404)
    check(request(port, "GET", base + "/x")[0], 404)


def files(port, directory):
    def form(filename, data):
        return request(
            port,
            "POST",
            "/upload",
            b'--x\r\nContent-Disposition: form-data; name="file"; '
            b'filename="' + filename + b'"\r\n\r\n' + data + b"\r\n--x--\r\n",
            {"Content-Type": "multipart/form-data; boundary=x"},
        )

    data = os.urandom(200000)
    status, h, _ = form(b"../../a b.png", data)
    check(status, 303)
    check(h["Location"].endswith(".png"), True)
    status, h, body = request(port, "GET", h["Location"])
    check((status, h["Content-Type"], body), (200, "image/png", data))

    # Nothing from the client ends up in the name.
    check(form(b"page.html", b"<script>")[1]["Location"][-4:], ".bin")
    check(len(os.listdir(directory)), 2)
    check(form(b"empty.txt", b"")[0], 303)
    check(request(port, "GET", "/files/none")[0], 404)
    check(request(port, "GET", "/files/../../etc/passwd")[0], 400)


def chat(port, _):
    def connect(origin):
        s = socket.create_connection(("127.0.0.1", port), timeout=10)
        s.sendall(
            f"GET /chat HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
            f"Origin: {origin}\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n".encode()
        )
        f = s.makefile("rb")
        status = int(f.readline().split()[1])
        while f.readline() != b"\r\n":
            pass
        return s, f, status

    def message(f):
        head = f.read(2)
        check(head[0], 0x81)
        return f.read(head[1])

    check(connect("http://evil.example")[2], 403)
    own = f"http://127.0.0.1:{port}"
    a, fa, status = connect(own)
    check(status, 101)
    check(message(fa), b"* 1 joined")
    b, fb, _ = connect(own)
    check(message(fa), b"* 2 joined")
    check(message(fb), b"* 2 joined")
    b.sendall(b"\x81\x82\0\0\0\0hi")
    check(message(fa), b"2: hi")
    check(message(fb), b"2: hi")
    fb.close()
    b.close()
    check(message(fa), b"* 2 left")


def events(port, _):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    c.request("GET", "/events")
    r = c.getresponse()
    check(r.headers["Content-Type"], "text/event-stream")
    for _ in range(2):
        check(r.readline(), b"event: tick\n")
        check(r.readline()[:4], b"id: ")
        check(r.readline()[:6], b"data: ")
        check(r.readline(), b"\n")
    # Still open when the server stops.
    return c


def todo(port, _):
    htmx = {"HX-Request": "true"}

    def add(title, headers=htmx):
        return request(
            port,
            "POST",
            "/",
            b'--x\r\nContent-Disposition: form-data; name="title"\r\n\r\n'
            + title + b"\r\n--x--\r\n",
            {"Content-Type": "multipart/form-data; boundary=x", **headers},
        )

    status, h, page = request(port, "GET", "/")
    check((status, h["Content-Type"]), (200, "text/html; charset=utf-8"))
    check(page.startswith(b"<!DOCTYPE html>"), True)
    check("HX-Request" in h["Vary"], True)

    # The new item without a layout, and the count to replace.
    status, _, body = add(b"<Milk>")
    check((status, body.startswith(b'<li id="todo-1">&lt;Milk&gt;')), (200, True))
    check(body.endswith(b'hx-swap-oob="true">1</span>\n'), True)
    status, h, _ = add(b"Bread", {})
    check((status, h["Location"]), (303, "/"))
    check(request(port, "GET", "/")[2].count(b"<li"), 2)

    check(b"<s>Bread</s>" in request(port, "POST", "/2/toggle", headers=htmx)[2], True)
    status, _, body = request(port, "DELETE", "/1", headers=htmx)
    check((status, b"<li" in body, b">0<" in body), (200, False, True))
    status, _, body = request(port, "GET", "/", headers=htmx)
    check((status, body.startswith(b"<h1>"), body.count(b"<li")), (200, True, 1))

    status, _, body = add(b"")
    check((status, body), (422, b"<p>422 A title is required</p>\n"))
    status, _, body = request(port, "GET", "/no/such/page")
    check((status, body.startswith(b"<!DOCTYPE html>")), (404, True))
    check(add(b"x", {"Origin": "http://evil.example"})[0], 403)


def main():
    name, program = sys.argv[1:]
    with tempfile.TemporaryDirectory() as directory:
        args = [directory, "0"] if name == "files" else ["0"]
        p = subprocess.Popen([program] + args, stdout=subprocess.PIPE, text=True)
        try:
            port = urlsplit(p.stdout.readline().strip()).port
            kept = globals()[name](port, directory)
            p.send_signal(signal.SIGTERM)
            check(p.wait(timeout=10), 0)
            del kept
        finally:
            p.kill()


main()
