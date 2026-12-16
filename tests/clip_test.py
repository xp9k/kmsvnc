#!/usr/bin/env python3
"""Проверка буфера обмена kmsvnc: клиент RFB с Extended Clipboard и расширением файлов.

Запускает run_clip_tests.sh в контейнере: сервер tests/clip_server.c, сеанс X11 (Xvfb)
или Wayland (sway без экрана) пользователя с uid 1000 (TEST_USER). Буфер сеанса проверяется его
утилитами: xclip или wl-copy/wl-paste.

    python3 clip_test.py <порт> x11|wayland
"""

from __future__ import annotations

import hashlib
import json
import os
import pwd
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib

EXT_CLIPBOARD = -1063131698
FILES_ENCODING = 0x444E4F46
FILES_MESSAGE = 0xC5
CAPS, REQUEST, PEEK, NOTIFY, PROVIDE, TEXT = 1 << 24, 1 << 25, 1 << 26, 1 << 27, 1 << 28, 1

USER = os.environ.get("TEST_USER", "student")
HOME = pwd.getpwnam(USER).pw_dir
UID = pwd.getpwnam(USER).pw_uid
# На настоящем хосте сеанс уже есть: адрес сервера, DISPLAY и XAUTHORITY задаются окружением.
HOST = os.environ.get("TEST_HOST", "127.0.0.1")


def recv_exact(sock, size):
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise OSError("closed")
        data += chunk
    return bytes(data)


class Client:
    def __init__(self, port):
        self.sock = socket.create_connection((HOST, port), timeout=60)
        self.lock = threading.Lock()
        self.cond = threading.Condition()
        self.texts: list[str] = []
        self.files: list[dict] = []
        self.data: dict[int, bytearray] = {}
        self.closed = False
        recv_exact(self.sock, 12)
        self.sock.sendall(b"RFB 003.008\n")
        count = recv_exact(self.sock, 1)[0]
        types = recv_exact(self.sock, count)
        assert 1 in types, types
        self.sock.sendall(b"\x01")
        assert struct.unpack(">I", recv_exact(self.sock, 4))[0] == 0
        self.sock.sendall(b"\x01")
        head = recv_exact(self.sock, 24)
        recv_exact(self.sock, struct.unpack(">I", head[20:24])[0])
        encodings = [0, EXT_CLIPBOARD, FILES_ENCODING]
        self.sock.sendall(struct.pack(f">BxH{len(encodings)}i", 2, len(encodings), *encodings))
        threading.Thread(target=self._reader, daemon=True).start()

    def send_raw(self, data):
        with self.lock:
            self.sock.sendall(data)

    def send_ext(self, flags, payload=b""):
        body = struct.pack(">I", flags) + payload
        self.send_raw(struct.pack(">Bxxxi", 6, -len(body)) + body)

    def send_text(self, text):
        data = text.replace("\n", "\r\n").encode() + b"\0"
        self.send_ext(PROVIDE | TEXT, zlib.compress(struct.pack(">I", len(data)) + data))

    def send_files(self, op, payload):
        self.send_raw(struct.pack(">BBHI", FILES_MESSAGE, op, 0, len(payload)) + payload)

    def send_json(self, **message):
        self.send_files(1, json.dumps(message).encode())

    def send_data(self, x, chunk):
        self.send_files(2, struct.pack(">I", x) + chunk)

    def _reader(self):
        try:
            while True:
                kind = recv_exact(self.sock, 1)[0]
                if kind == 0:
                    # Обновление кадра: сервер шлёт его только по запросу, здесь не запрашивается.
                    raise OSError("unexpected framebuffer update")
                if kind == 3:
                    length = struct.unpack(">xxxi", recv_exact(self.sock, 7))[0]
                    body = recv_exact(self.sock, abs(length))
                    if length >= 0:
                        self._add_text(body.decode("latin-1"))
                        continue
                    flags = struct.unpack(">I", body[:4])[0]
                    if flags & CAPS:
                        self.send_ext(CAPS | REQUEST | PEEK | NOTIFY | PROVIDE | TEXT, struct.pack(">I", 4 << 20))
                    elif flags & NOTIFY and flags & TEXT:
                        self.send_ext(REQUEST | TEXT)
                    elif flags & PROVIDE and flags & TEXT:
                        plain = zlib.decompress(body[4:])
                        size = struct.unpack(">I", plain[:4])[0]
                        self._add_text(plain[4:4 + size].rstrip(b"\0").decode().replace("\r\n", "\n"))
                elif kind == FILES_MESSAGE:
                    op, _, length = struct.unpack(">BHI", recv_exact(self.sock, 7))
                    body = recv_exact(self.sock, length)
                    with self.cond:
                        if op == 1:
                            self.files.append(json.loads(body))
                        else:
                            x = struct.unpack(">I", body[:4])[0]
                            self.data.setdefault(x, bytearray()).extend(body[4:])
                        self.cond.notify_all()
                else:
                    raise OSError(f"unexpected message {kind}")
        except OSError as error:
            print("reader:", error)
            with self.cond:
                self.closed = True
                self.cond.notify_all()

    def _add_text(self, text):
        with self.cond:
            self.texts.append(text)
            self.cond.notify_all()

    def wait(self, predicate, timeout=15.0, what="condition"):
        deadline = time.monotonic() + timeout
        with self.cond:
            while True:
                result = predicate()
                if result:
                    return result
                left = deadline - time.monotonic()
                if left <= 0 or self.closed:
                    raise AssertionError(f"timeout: {what}; files={self.files[-5:]} texts={self.texts[-3:]}")
                self.cond.wait(left)

    def message(self, t, x=None, since=0, timeout=15.0):
        def find():
            for item in self.files[since:]:
                if item.get("t") == t and (x is None or item.get("x") == x):
                    return item
            return None
        return self.wait(find, timeout, f"message {t} x={x}")


def as_user(command, stdin=None, env=None, background=False):
    full_env = dict(os.environ, **(env or {}))
    argv = ["runuser", "-u", USER, "--", "env", *[f"{k}={v}" for k, v in (env or {}).items()], *command]
    if background:
        return subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                env=full_env)
    return subprocess.run(argv, input=stdin, capture_output=True, env=full_env, timeout=20)


class Session:
    def __init__(self, backend):
        self.backend = backend
        self.env = {"XDG_RUNTIME_DIR": os.environ.get("TEST_RUNTIME_DIR", f"/run/user/{UID}")}
        if backend == "x11":
            self.env["DISPLAY"] = os.environ.get("TEST_DISPLAY", ":99")
            if os.environ.get("TEST_XAUTHORITY"):
                self.env["XAUTHORITY"] = os.environ["TEST_XAUTHORITY"]
        else:
            self.env["WAYLAND_DISPLAY"] = os.environ["TEST_WAYLAND_DISPLAY"]
        self.text_mime = "UTF8_STRING" if backend == "x11" else "text/plain;charset=utf-8"
        self.owners = []

    def set(self, data: bytes, mime: str):
        if self.backend == "x11":
            process = as_user(["xclip", "-i", "-selection", "clipboard", "-t", mime], env=self.env, background=True)
        else:
            process = as_user(["wl-copy", "--type", mime], env=self.env, background=True)
        process.stdin.write(data)
        process.stdin.close()
        self.owners.append(process)
        time.sleep(0.3)

    def get(self, mime: str) -> bytes:
        if self.backend == "x11":
            result = as_user(["xclip", "-o", "-selection", "clipboard", "-t", mime], env=self.env)
        else:
            result = as_user(["wl-paste", "--no-newline", "--type", mime], env=self.env)
        return result.stdout

    def wait_get(self, mime: str, expected: bytes, timeout=10.0):
        deadline = time.monotonic() + timeout
        value = b""
        while time.monotonic() < deadline:
            value = self.get(mime)
            if value == expected:
                return value
            time.sleep(0.2)
        raise AssertionError(f"{mime}: {value!r} != {expected!r}")


def make_host_files():
    root = os.environ.get("TEST_FILES_ROOT") or f"{HOME}/data"
    as_user(["mkdir", "-p", f"{root}/dir/sub"])
    payloads = {
        "x.txt": b"host file\n",
        "dir/a.bin": os.urandom(300_000),
        "dir/sub/b.txt": "вложенный файл".encode(),
        "dir/empty.txt": b"",
    }
    for rel, data in payloads.items():
        as_user(["dd", f"of={root}/{rel}", "status=none"], stdin=data)
    return root, payloads


def test(port, backend):
    session = Session(backend)
    client = Client(port)
    hello = client.wait(lambda: next((m for m in client.files if m.get("t") == "hello" and m.get("session")), None),
                        20, "session hello")
    print("hello", hello)
    time.sleep(2.0)  # тихий период помощника после запуска

    client.send_text("привет\nмир")
    session.wait_get(session.text_mime, "привет\nмир".encode())
    print("text client->host ok")

    session.set("с хоста 1".encode(), session.text_mime)
    client.wait(lambda: "с хоста 1" in client.texts, 10, "host text")
    print("text host->client ok")

    big = os.urandom(1_500_000)
    entries = [("folder", True, b""), ("folder/a.txt", False, b"alpha"), ("folder/sub", True, b""),
               ("folder/sub/big.bin", False, big), ("c.txt", False, "файл".encode())]
    total = sum(len(d) for _, is_dir, d in entries if not is_dir)
    since = len(client.files)
    client.send_json(t="push", x=7, files=3, dirs=2, bytes=total)
    for path, is_dir, data in entries:
        client.send_json(t="entry", x=7, path=path, dir=is_dir, size=len(data), mode=0o644, mtime=1700000000)
        for offset in range(0, len(data), 65536):
            client.send_data(7, data[offset:offset + 65536])
    client.send_json(t="done", x=7)
    pushed = client.message("pushed", 7, since, 30)
    acks = [m["bytes"] for m in client.files[since:] if m.get("t") == "ack"]
    assert acks and acks[-1] == total, acks
    uris = session.get("text/uri-list").decode()
    paths = [line[len("file://"):] for line in uris.split("\r\n") if line]
    assert [os.path.basename(p) for p in paths] == ["folder", "c.txt"], uris
    with open(os.path.join(paths[0], "sub", "big.bin"), "rb") as f:
        assert f.read() == big
    stat = os.stat(os.path.join(paths[0], "a.txt"))
    assert stat.st_uid == UID and int(stat.st_mtime) == 1700000000, stat
    gnome = session.get("x-special/gnome-copied-files").decode()
    assert gnome.startswith("copy\nfile://"), gnome
    print("push ok", pushed, paths)

    since = len(client.files)
    client.send_json(t="push", x=8, files=1, dirs=0, bytes=1)
    client.send_json(t="entry", x=8, path="../evil", dir=False, size=1, mode=0o644, mtime=0)
    error = client.message("error", 8, since)
    assert error["code"] == "protocol", error
    print("bad path refused ok")

    root, payloads = make_host_files()
    since = len(client.files)
    uri_list = f"file://{root}/x.txt\r\nfile://{root}/dir\r\n".encode()
    session.set(uri_list, "text/uri-list")
    offer = client.message("offer", since=since)
    assert offer["files"] == 4 and offer["dirs"] == 2 and offer["bytes"] == sum(map(len, payloads.values())), offer
    since = len(client.files)
    client.send_json(t="fetch", x=11, id=offer["id"])
    client.message("done", 11, since, 30)
    got = [m for m in client.files[since:] if m.get("t") == "entry"]
    assert [m["path"] for m in got][:2] == ["x.txt", "dir"], got
    data = bytes(client.data.get(11, b""))
    expected = b"".join(payloads[m["path"]] for m in got if not m["dir"])
    assert hashlib.sha256(data).digest() == hashlib.sha256(expected).digest(), (len(data), len(expected))
    print("fetch ok", [m["path"] for m in got])

    since = len(client.files)
    session.set(b"plain again", session.text_mime)
    cleared = client.message("offer", since=since)
    assert cleared["files"] == 0, cleared
    client.send_json(t="fetch", x=12, id=offer["id"])
    assert client.message("error", 12, since)["code"] == "changed"
    print("stale offer ok")

    since = len(client.files)
    session.set(uri_list, "text/uri-list")
    client.message("offer", since=since)
    count = sum(1 for m in client.files if m.get("t") == "offer")
    session.set(uri_list, "text/uri-list")
    time.sleep(1.5)
    assert sum(1 for m in client.files if m.get("t") == "offer") == count, "repeated offer"
    print("repeat suppressed ok")
    for owner in session.owners:
        owner.kill()
    print("ALL OK", backend)


if __name__ == "__main__":
    test(int(sys.argv[1]), sys.argv[2])
