#!/usr/bin/env python3
"""Управляемый локальный RFC 6455 fixture: реальные TCP/TLS, без внешнего API.

Это не production WebSocket Server. Мы специально формируем некоторые
некорректные ответы, чтобы проверить поведение Beast и политики клиента.
"""
import base64
import contextlib
import hashlib
import pathlib
import socketserver
import struct
import socket
import time
import subprocess
import sys
import tempfile
import threading

# Переиспользуем уже проверенную генерацию CA/leaf и настройку TLS fixture.
# Никаких зависимостей от libcurl или Python h2 на этапе WebSocket.
from http_fixture import certificates, tls_context


class Server(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, tls=None):
        super().__init__(address, Handler)
        self.tls = tls
        self.lock = threading.Lock()
        self.seen = {}
        self.received = {}
        self.failures = []

    def record(self, path):
        with self.lock:
            self.seen[path] = self.seen.get(path, 0) + 1
            return self.seen[path]

    def record_message(self, path, payload):
        with self.lock:
            self.received.setdefault(path, []).append(payload)

    def fail(self, message):
        with self.lock:
            self.failures.append(str(message))

    def handle_error(self, request, client_address):
        # Не скрываем ошибки fixture, иначе ложно положительный тест
        # мог бы пройти только потому, что сервер сам оборвал соединение.
        self.fail(sys.exc_info()[1])


def exact(reader, count):
    data = reader.read(count)
    if len(data) != count:
        raise EOFError()
    return data


def frame(conn, opcode, payload=b"", fin=True):
    first = (0x80 if fin else 0) | opcode
    size = len(payload)
    if size < 126:
        header = bytes((first, size))
    elif size <= 65535:
        header = bytes((first, 126)) + struct.pack("!H", size)
    else:
        header = bytes((first, 127)) + struct.pack("!Q", size)
    # Серверные frames не маскируются, клиентские — обязательно.
    conn.sendall(header + payload)


def read_frame(reader):
    first, second = exact(reader, 2)
    if not second & 0x80:
        raise ValueError("unmasked client frame")
    size = second & 0x7f
    if size == 126:
        size = struct.unpack("!H", exact(reader, 2))[0]
    elif size == 127:
        size = struct.unpack("!Q", exact(reader, 8))[0]
    if size > 16 * 1024 * 1024:
        raise ValueError("fixture frame limit")
    mask = exact(reader, 4)
    data = exact(reader, size)
    return bool(first & 0x80), first & 0xf, bytes(b ^ mask[i % 4] for i, b in enumerate(data))


class Handler(socketserver.BaseRequestHandler):
    def handle(self):
        conn = self.request
        conn.settimeout(8)
        try:
            if self.server.tls:
                conn = self.server.tls.wrap_socket(conn, server_side=True)
            with conn, conn.makefile("rb") as reader:
                self.session(conn, reader)
                # SSL close_notify нужен для нормального WSS teardown.
                if self.server.tls:
                    try:
                        conn.unwrap()
                    except (OSError, EOFError):
                        pass
        except (OSError, EOFError):
            # Предусмотренные тесты cancel, policy и malformed frames
            # закономерно обрывают TCP/TLS. AssertionError/ValueError
            # намеренно не скрываем.
            pass

    def session(self, conn, reader):
        line = reader.readline(16384)
        if not line:
            return
        method, target, version = line.decode("ascii").strip().split(" ")
        assert method == "GET" and version == "HTTP/1.1"
        headers = {}
        while True:
            line = reader.readline(16384)
            if line == b"\r\n":
                break
            if not line:
                raise EOFError()
            name, value = line.decode("latin1").split(":", 1)
            headers[name.lower()] = value.strip()
        path = target.split("?", 1)[0]
        occurrence = self.server.record(path)
        if path == "/stall-upgrade":
            # Дожидаемся закрытия socket клиентским connect deadline.
            reader.read(1)
            return
        if path == "/redirect":
            conn.sendall(b"HTTP/1.1 302 Found\r\nLocation: /must-not-send\r\nContent-Length: 0\r\n\r\n")
            return
        if path == "/reject":
            conn.sendall(b"HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n")
            return
        key = headers["sec-websocket-key"]
        accept = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode("ascii")).digest()).decode("ascii")
        protocol = headers.get("sec-websocket-protocol", "")
        if path == "/wrong-protocol":
            protocol = "other"
        if path == "/malformed":
            accept = "invalid"
        reply = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + accept + "\r\n"
        if protocol:
            reply += "Sec-WebSocket-Protocol: " + protocol + "\r\n"
        if path == "/extension":
            reply += "Sec-WebSocket-Extensions: permessage-deflate\r\n"
        if path == "/oversized-header":
            reply += "X-Large: " + "x" * 9000 + "\r\n"
        conn.sendall((reply + "\r\n").encode("ascii"))
        if path == "/no-read":
            # Маленькое receive window и отсутствие чтения после upgrade.
            # Проверка большого сообщения, которое не может сразу попасть
            # в ограниченные TCP send/receive buffers обычного Linux.
            conn.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            time.sleep(2)
            return
        if path == "/drop-immediately":
            return
        if path == "/inspect":
            frame(conn, 1, (target + "|" + headers["host"] + "|" + (getattr(conn, "qxs_sni", None) or "none") + "|" + headers.get("x-signed", "")).encode("ascii"))
        elif path == "/who":
            frame(conn, 1, self.server.server_address[0].encode("ascii"))
        elif path == "/fragment":
            frame(conn, 1, b"hel", False)
            frame(conn, 9, b"probe")
            frame(conn, 0, b"lo")
        elif path == "/large":
            frame(conn, 2, b"x" * 2048)
        elif path == "/invalid":
            frame(conn, 1, b"\xc0\xaf")
        elif path == "/peer-close":
            frame(conn, 8, struct.pack("!H", 1000))
        elif path == "/reconnect" and occurrence == 2:
            frame(conn, 1, b"reconnected")

        fragments = bytearray()
        kind = 0
        while True:
            fin, opcode, payload = read_frame(reader)
            if opcode == 8:
                self.server.record(path + ":close")
                if path != "/peer-close":
                    frame(conn, 8, payload)
                return
            if opcode == 9:
                if path != "/silent":
                    frame(conn, 10, payload)
                    if path == "/idle":
                        frame(conn, 1, b"ping-seen")
                continue
            if opcode == 10:
                if payload == b"probe":
                    frame(conn, 1, b"pong-seen")
                continue
            if opcode != 0:
                kind = opcode
            fragments.extend(payload)
            if not fin:
                continue
            data = bytes(fragments)
            fragments.clear()
            self.server.record_message(path, data)
            if path == "/reconnect" and occurrence == 1:
                # TCP разрывается ПОСЛЕ получения команды. Второе
                # подключение не должно получить её автоматически.
                return
            if path != "/silent":
                frame(conn, kind, data)


@contextlib.contextmanager
def running(server):
    thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.02}, daemon=True)
    thread.start()
    try:
        yield str(server.server_address[1])
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


def main():
    executable, mode, openssl = sys.argv[1:]
    with contextlib.ExitStack() as stack:
        if mode == "plain":
            server = Server(("127.0.0.1", 0))
            port = stack.enter_context(running(server))
            rc = subprocess.run([executable, mode, port], timeout=70).returncode
            if server.seen.get("/must-not-send", 0) != 0:
                raise RuntimeError("rejected endpoint received HTTP upgrade")
            if rc == 0:
                assert server.received.get("/reconnect") == [b"once", b"new"]
                assert server.seen.get("/reconnect") == 2
                assert server.seen.get("/echo:close", 0) >= 1
                assert server.seen.get("/peer-close") == 1
                # Четыре независимых сценария отмены backoff, каждый
                # обязан остановиться без второго HTTP Upgrade.
                assert server.seen.get("/drop-immediately") == 4
            servers = [server]
        elif mode == "dns":
            first = Server(("127.0.0.1", 0))
            port = stack.enter_context(running(first))
            second = Server(("127.0.0.2", int(port)))
            stack.enter_context(running(second))
            rc = subprocess.run([executable, mode, port], timeout=70).returncode
            servers = [first, second]
            assert all(s.seen.get("/must-not-send", 0) == 0 for s in servers)
        else:
            directory = pathlib.Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="qxs-ws-")))
            certificates(directory, openssl)
            servers = [Server(("127.0.0.1", 0), tls_context(directory, name, ["http/1.1"]))
                       for name in ("good", "wrong", "cn-only")]
            ports = [stack.enter_context(running(server)) for server in servers]
            rc = subprocess.run([executable, mode, *ports, str(directory / "ca.pem")], timeout=70).returncode
            assert all(s.seen.get("/must-not-send", 0) == 0 for s in servers)
        for server in servers:
            if server.failures:
                raise RuntimeError("fixture failure: " + repr(server.failures))
        return rc


if __name__ == "__main__":
    sys.exit(main())
