#!/usr/bin/env python3
"""Локальные реальные HTTP/WS клиенты для QXS::server.

Только Python stdlib и OpenSSL CLI. Никаких внешних API, DNS, приватных
ключей пользователя или постоянных файлов. Сертификаты временные.
"""
import base64
import hashlib
import http.client
import os
import pathlib
import socket
import ssl
import stat
import struct
import subprocess
import sys
import tempfile
import time


HOST = "gateway.test"
GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


class Fixture:
    def __init__(self, executable, mode, args=(), context=None, path=None):
        self.mode = mode
        self.context = context
        self.path = path
        self.proc = subprocess.Popen([executable, mode, *map(str, args)],
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     text=True, bufsize=1)
        try:
            line = self.proc.stdout.readline().strip()
            check(line.startswith("READY "), f"server start: {line!r}")
            self.port = int(line.split()[1])
        except BaseException:
            self.proc.kill()
            self.proc.wait()
            raise

    def __enter__(self):
        return self

    def __exit__(self, kind, value, traceback):
        try:
            if kind is None:
                check(self.command("EXIT") == "EXIT", "server exit checks")
                check(self.proc.wait(timeout=10) == 0, "server exit code")
        finally:
            if self.proc.poll() is None:
                self.proc.kill()
                self.proc.wait()
            self.proc.stdin.close()
            self.proc.stdout.close()

    def command(self, command):
        self.proc.stdin.write(command + "\n")
        self.proc.stdin.flush()
        return self.proc.stdout.readline().strip()

    def ok(self, command):
        reply = self.command(command)
        check(reply == "OK", f"command {command!r}: {reply!r}")

    def stats(self):
        values = {k: int(v) for k, v in (part.split("=") for part in self.command("STATS").split())}
        check(values["failures"] == 0, f"C++ callback invariant: {values}")
        return values

    def connect(self, context=None, small_receive=False):
        # context=None означает использовать настроенный доверенный CA.
        ctx = self.context if context is None else context
        if self.path is not None:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            address = str(self.path)
        else:
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            address = ("127.0.0.1", self.port)
        sock.settimeout(8)
        if small_receive:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        try:
            sock.connect(address)
            if ctx is not None:
                # Проверяем CA и DNS SAN, даже если TCP идёт на literal IP.
                sock = ctx.wrap_socket(sock, server_hostname="localhost")
            return sock
        except BaseException:
            sock.close()
            raise

    def http(self, method="GET", target="/hello", body=None, headers=None):
        with self.connect() as sock:
            conn = http.client.HTTPConnection(HOST, timeout=8)
            conn.sock = sock
            try:
                fields = {"Host": HOST, "Connection": "close"}
                if headers:
                    fields.update(headers)
                conn.request(method, target, body=body, headers=fields)
                response = conn.getresponse()
                return response.status, response.getheaders(), response.read()
            finally:
                conn.close()

    def wait_active(self, n=0):
        self.ok(f"WAIT_ACTIVE {n}")


def read_headers(file):
    line = file.readline(8192)
    check(line.startswith(b"HTTP/1.1 "), f"HTTP status line: {line!r}")
    status = int(line.split()[1])
    headers = []
    while True:
        line = file.readline(65536)
        check(line != b"", "incomplete response header")
        if line == b"\r\n":
            return status, headers
        key, value = line.split(b":", 1)
        headers.append((key.decode("ascii").lower(), value.strip().decode("ascii")))


def field(headers, name):
    return next((v for k, v in headers if k.lower() == name.lower()), None)


def raw_status(fixture, wire, expected):
    with fixture.connect() as sock, sock.makefile("rb") as file:
        sock.sendall(wire)
        status, _ = read_headers(file)
        check(status == expected, f"HTTP status {status}, expected {expected}")
    fixture.wait_active()


def request_line(target=b"/hello", method=b"GET", fields=b"", body=b""):
    return method + b" " + target + b" HTTP/1.1\r\nHost: gateway.test\r\n" + fields + b"\r\n" + body


def test_http(f):
    status, headers, body = f.http()
    check(status == 200 and body == b"hello", "GET")
    check([v for k, v in headers if k.lower() == "set-cookie"] == ["a=1", "b=2"], "duplicate response headers")
    f.wait_active()
    status, headers, body = f.http("HEAD")
    check(status == 200 and body == b"" and field(headers, "content-length") == "5", "HEAD representation length")
    f.wait_active()
    for method in ("POST", "PUT", "PATCH", "DELETE", "OPTIONS"):
        check(f.http(method, "/echo", b"a\x00b")[2] == b"a\x00b", f"binary body {method}")
        f.wait_active()
    check(f.http("POST", "/echo", b"")[2] == b"", "empty body")
    f.wait_active()
    target = "/target/a%2Fb?z=%2B&x=1&x=2"
    check(f.http(target=target)[2] == target.encode(), "encoded target preserved")
    f.wait_active()
    for route, status in (("/no-content", 204), ("/not-modified", 304), ("/reset-content", 205)):
        actual, headers, body = f.http(target=route)
        check(actual == status and body == b"", route)
        check(field(headers, "content-length") == ("0" if status == 205 else None), "bodyless framing")
        f.wait_active()
    check(f.http(target="/teapot")[::2] == (418, b"tea"), "application error body")
    f.wait_active()
    check(f.http(target="/invalid-response")[2] == b"valid", "invalid response admission")
    f.wait_active()
    check(f.http(target="/throw")[0] == 500, "handler exception")
    f.wait_active()
    # Два pipelined запроса: HEAD не должен оставить representation bytes
    # в потоке перед status line следующего HTTP ответа.
    with f.connect() as sock, sock.makefile("rb") as file:
        sock.sendall(request_line(method=b"HEAD") + request_line(fields=b"Connection: close\r\n"))
        status, headers = read_headers(file)
        check(status == 200 and field(headers, "content-length") == "5", "pipeline HEAD")
        status, headers = read_headers(file)
        check(status == 200 and file.read(5) == b"hello", "pipeline GET")
    f.wait_active()
    # Реальный межпоточный reply: тестовый main thread, не strand.
    n = f.stats()["requests"]
    with f.connect() as sock, sock.makefile("rb") as file:
        sock.sendall(request_line(b"/hold"))
        f.ok(f"WAIT_HTTP {n + 1}")
        f.ok("REPLY async")
        status, headers = read_headers(file)
        check(status == 200 and file.read(int(field(headers, "content-length"))) == b"async", "async response")
        f.ok("STALE")
        sock.sendall(request_line(b"/hold"))
        f.ok(f"WAIT_HTTP {n + 2}")
        f.ok("OLD")  # Предыдущее поколение при активном новом Reply.
        f.ok("REPLY second")
        status, headers = read_headers(file)
        check(status == 200 and file.read(6) == b"second", "next reply unaffected")
        sock.sendall(request_line(fields=b"Connection: close\r\n"))
        status, headers = read_headers(file)
        check(status == 200 and file.read(5) == b"hello", "keep-alive after async reply")
    f.wait_active()
    check(f.http(target="/timeout")[0] == 504, "application deadline")
    f.ok("STALE")
    f.wait_active()
    # Ошибки до dispatch: ни один такой запрос не должен попасть в приложение.
    before = f.stats()["requests"]
    cases = [
        (request_line(b"http://gateway.test/hello"), 400),
        (request_line(b"//other/hello"), 400),
        (request_line(b"/%zz"), 400),
        (request_line(method=b"CONNECT"), 405),
        (request_line(fields=b"Host: second.test\r\n"), 400),
        (b"GET /hello HTTP/1.1\r\nHost: other.test\r\n\r\n", 421),
        (b"GET /hello HTTP/1.1\r\n\r\n", 400),
        (request_line(fields=b"Authorization: a\r\nAuthorization: b\r\n"), 400),
        (request_line(method=b"POST", fields=b"Content-Length: 1, 1\r\n"), 400),
        (request_line(method=b"POST", fields=b"Content-Length: 1\r\nTransfer-Encoding: chunked\r\n"), 400),
        (request_line(method=b"POST", fields=b"Transfer-Encoding: chunked\r\n"), 400),
        (request_line(fields=b"Expect: 100-continue\r\nContent-Length: 1\r\n"), 417),
        (request_line(fields=b"Content-Encoding: gzip\r\n"), 415),
        (request_line(method=b"POST", fields=b"Content-Length: 4097\r\n"), 413),
        (request_line(fields=b"X-Big: " + b"x" * 5000 + b"\r\n"), 431),
        (request_line(fields=b"".join(f"X-{i}: x\r\n".encode() for i in range(35))), 431),
        (b"GET /hello HTTP/1.0\r\nHost: gateway.test\r\n\r\n", 505),
    ]
    for wire, expected in cases:
        raw_status(f, wire, expected)
    check(f.stats()["requests"] == before, "malformed request reached application")
    # Абсолютный read deadline: недостающий body не получает новый интервал.
    with f.connect() as sock:
        sock.sendall(request_line(b"/echo", b"POST", b"Content-Length: 5\r\n", b"a"))
        try:
            check(sock.recv(1) == b"", "slow request was not closed")
        except (ConnectionResetError, ssl.SSLError):
            pass
    f.wait_active()
    check(f.stats()["requests"] == before, "incomplete body dispatched")
    # Ограничение количества запросов на одном keep-alive.
    with f.connect() as sock, sock.makefile("rb") as file:
        for i in range(5):
            sock.sendall(request_line())
            status, headers = read_headers(file)
            check(status == 200 and file.read(5) == b"hello", "keep-alive limit response")
            if i == 4:
                check(field(headers, "connection") == "close", "keep-alive request ceiling")
    f.wait_active()


class WS:
    def __init__(self, fixture, target="/ws", authorized=True, small_receive=False, expected=101):
        self.sock = fixture.connect(small_receive=small_receive)
        self.file = self.sock.makefile("rb")
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        wire = (f"GET {target} HTTP/1.1\r\nHost: {HOST}\r\nUpgrade: websocket\r\n"
                f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n"
                "Sec-WebSocket-Protocol: other, qx.v1\r\nSec-WebSocket-Extensions: permessage-deflate\r\n"
                "Origin: https://gateway.test\r\n")
        if authorized:
            wire += "Authorization: Bearer fixture\r\n"
        try:
            self.sock.sendall((wire + "\r\n").encode("ascii"))
            status, headers = read_headers(self.file)
            check(status == expected, f"upgrade status {status}, expected {expected}")
            if status == 101:
                accept = base64.b64encode(hashlib.sha1((key + GUID).encode("ascii")).digest()).decode("ascii")
                check(field(headers, "sec-websocket-accept") == accept, "accept digest")
                check(field(headers, "sec-websocket-protocol") == "qx.v1", "subprotocol")
                check(field(headers, "sec-websocket-extensions") is None, "unexpected compression")
        except BaseException:
            self.close_transport()
            raise

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close_transport()

    def close_transport(self, graceful=False):
        if self.sock is None:
            return
        self.file.close()
        try:
            if graceful and isinstance(self.sock, ssl.SSLSocket):
                raw = self.sock.unwrap()
                raw.close()
            elif graceful:
                self.sock.shutdown(socket.SHUT_WR)
        except OSError:
            pass
        self.sock.close()
        self.sock = None

    def send(self, opcode, data=b"", fin=True, masked=True):
        first = opcode | (0x80 if fin else 0)
        n = len(data)
        flag = 0x80 if masked else 0
        if n < 126:
            header = bytes((first, flag | n))
        elif n <= 65535:
            header = bytes((first, flag | 126)) + struct.pack("!H", n)
        else:
            header = bytes((first, flag | 127)) + struct.pack("!Q", n)
        if masked:
            mask = os.urandom(4)
            data = mask + bytes(v ^ mask[i % 4] for i, v in enumerate(data))
        self.sock.sendall(header + data)

    def exact(self, count):
        data = self.file.read(count)
        check(len(data) == count, "incomplete WebSocket frame")
        return data

    def frame(self):
        first, second = self.exact(2)
        check(not second & 0x80 and not first & 0x70, "server frame mask/RSV")
        length = second & 0x7f
        if length == 126:
            length = struct.unpack("!H", self.exact(2))[0]
        elif length == 127:
            length = struct.unpack("!Q", self.exact(8))[0]
        check(length <= 16 * 1024 * 1024, "fixture frame limit")
        return first & 15, bool(first & 0x80), self.exact(length)

    def message(self):
        kind = None
        data = bytearray()
        while True:
            opcode, fin, payload = self.frame()
            if opcode == 9:
                self.send(10, payload)
                continue
            if opcode == 10:
                continue
            check(opcode in (0, 1, 2), f"expected data, got opcode {opcode}")
            if opcode:
                check(kind is None, "interleaved messages")
                kind = opcode
            else:
                check(kind is not None, "unexpected continuation")
            data += payload
            if fin:
                return kind, bytes(data)

    def expect_close(self, code=1000):
        while True:
            opcode, _, payload = self.frame()
            if opcode == 9:
                self.send(10, payload)
                continue
            check(opcode == 8 and len(payload) >= 2, "expected close frame")
            check(struct.unpack("!H", payload[:2])[0] == code, f"close code {payload!r}")
            return payload

    def client_close(self):
        self.send(8, struct.pack("!H", 1000))
        self.expect_close()
        self.close_transport(graceful=True)

    def server_close(self):
        payload = self.expect_close()
        self.send(8, payload)
        self.close_transport(graceful=True)


def test_ws(f, extensive=True):
    with WS(f, authorized=False, expected=403):
        pass
    f.wait_active()
    with WS(f, target="/ws-bad-protocol", expected=500):
        pass
    f.wait_active()
    n = f.stats()["opened"]
    with WS(f) as ws:
        check(ws.message() == (1, b"welcome"), "server-initiated welcome")
        f.ok(f"WAIT_WS {n + 1}")
        f.ok("PUSH cross_thread")
        check(ws.message() == (1, b"cross_thread"), "cross-thread push")
        f.ok(f"WAIT_SEND {f.stats()['sends']}")
        f.ok("PUSH_CONCURRENT")
        check({ws.message() for _ in range(3)} == {(1, b"producer1"), (1, b"producer2"), (1, b"producer3")}, "concurrent producers")
        ws.send(1, b"hello")
        check(ws.message() == (1, b"hello"), "text echo")
        ws.send(2, b"a\x00b")
        check(ws.message() == (2, b"a\x00b"), "binary echo")
        ws.send(1, b"")
        check(ws.message() == (1, b""), "empty text")
        ws.send(1, b"part", fin=False)
        ws.send(9, b"ping")
        opcode, _, payload = ws.frame()
        check(opcode == 10 and payload == b"ping", "protocol pong during fragmentation")
        ws.send(0, b"ial")
        check(ws.message() == (1, b"partial"), "fragmented text")
        ws.client_close()
    f.ok(f"WAIT_CLOSED {n + 1}")
    f.wait_active()
    check(f.stats()["close_code"] == 1000, "peer close diagnostics")
    f.ok("STALE_WS")
    with WS(f) as ws:
        check(ws.message() == (1, b"welcome"), "welcome before server close")
        f.ok("CLOSE")
        ws.server_close()
    f.wait_active()
    if not extensive:
        return
    with WS(f, target="/ws-queue") as ws:
        for i in range(3):
            check(ws.message() == (1, str(i).encode()), "bounded queue FIFO")
        ws.client_close()
    f.wait_active()
    with WS(f, target="/ws-bytes") as ws:
        for _ in range(2):
            check(ws.message() == (2, b"x" * 4096), "bounded queue bytes")
        ws.client_close()
    f.wait_active()
    # Позитивный heartbeat: сервер сам посылает ping при idle.
    with WS(f) as ws:
        ws.message()
        opcode, _, payload = ws.frame()
        check(opcode == 9, "server heartbeat ping")
        ws.send(10, payload)
        ws.send(1, b"alive")
        check(ws.message() == (1, b"alive"), "alive after pong")
        ws.client_close()
    f.wait_active()
    # Negatives: ошибки Beast завершают соединение, приложение не получает message.
    for opcode, payload, masked, code in ((1, b"\xc0\x80", True, 1007),
                                         (2, b"a" * 4097, True, 1009),
                                         (1, b"unmasked", False, 1002)):
        before = f.stats()["received"]
        with WS(f) as ws:
            ws.message()
            ws.send(opcode, payload, masked=masked)
            ws.expect_close(code)
            ws.close_transport(graceful=True)
        f.wait_active()
        check(f.stats()["received"] == before, "invalid WS message dispatched")
    # Неподтверждённый heartbeat: ничего не читаем/не отвечаем, ждём stats.
    before = f.stats()["timeouts"]
    with WS(f) as ws:
        ws.message()
        f.wait_active()
    check(f.stats()["timeouts"] > before, "idle timeout missing")
    with WS(f) as ws:
        ws.message()
        ws.send(1, b"throw")
        f.wait_active()


def test_capacity(f):
    f.wait_active()
    limit = 4 if f.path is not None else 3
    held = [f.connect() for _ in range(limit)]
    try:
        f.wait_active(limit)
        before = f.stats()["rejected"]
        with f.connect() as extra:
            try:
                check(extra.recv(1) == b"", "connection cap")
            except ConnectionResetError:
                pass
        check(f.stats()["rejected"] == before + 1, "rejected counter")
    finally:
        for sock in held:
            sock.close()
    f.wait_active()


def test_drain(f):
    f.wait_active()
    with WS(f) as ws, f.connect() as sock, sock.makefile("rb") as file:
        ws.message()
        before = f.stats()["requests"]
        sock.sendall(request_line(b"/hold"))
        f.ok(f"WAIT_HTTP {before + 1}")
        f.ok("DRAIN")
        # Drain допускает уже начатый HTTP response, но не новый запрос.
        f.ok("REPLY drained")
        status, headers = read_headers(file)
        check(status == 200 and field(headers, "connection") == "close" and file.read(7) == b"drained", "HTTP drain")
        ws.server_close()
        # TLS close_notify HTTP: завершаем его, чтобы не ждать close deadline.
        if isinstance(sock, ssl.SSLSocket):
            file.close()
            try:
                sock.unwrap().close()
            except OSError:
                pass
        f.ok("WAIT_STOP")
    s = f.stats()
    check(s["stopped"] == 1 and s["active"] == 0 and s["sends"] == s["completed"], "drain invariant")


def make_certificates(directory, openssl):
    def run(*args):
        subprocess.run([openssl, *map(str, args)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ca = directory / "ca.pem"
    cakey = directory / "ca.key"
    run("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=QXS fixture CA",
        "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign,cRLSign", "-keyout", cakey, "-out", ca)
    def leaf(name, usage, san=None):
        key, csr, cert, ext = (directory / (name + suffix) for suffix in (".key", ".csr", ".pem", ".ext"))
        run("req", "-newkey", "rsa:2048", "-nodes", "-subj", f"/CN={name}", "-keyout", key, "-out", csr)
        ext.write_text("basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=" + usage + "\n" + ("subjectAltName=" + san + "\n" if san else ""), encoding="ascii")
        run("x509", "-req", "-in", csr, "-CA", ca, "-CAkey", cakey, "-CAcreateserial", "-days", "2", "-extfile", ext, "-out", cert)
        return cert, key
    server = leaf("localhost", "serverAuth", "DNS:localhost,IP:127.0.0.1")
    client = leaf("fixture-client", "clientAuth")
    return ca, server, client


def context(ca, client=None):
    ctx = ssl.create_default_context(cafile=str(ca))
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    if client:
        ctx.load_cert_chain(*map(str, client))
    return ctx


def rejected_tls(f, ctx, hostname="localhost"):
    before = f.stats()["http_requests"]
    try:
        with socket.create_connection(("127.0.0.1", f.port), timeout=5) as raw:
            with ctx.wrap_socket(raw, server_hostname=hostname) as sock:
                sock.sendall(request_line())
                check(not sock.recv(1), "rejected TLS peer received HTTP response")
    except (ssl.SSLError, ConnectionResetError, BrokenPipeError):
        pass
    f.wait_active()
    check(f.stats()["http_requests"] == before, "TLS rejection reached application")


def test_tls(executable, mode, directory, openssl):
    ca, server, client = make_certificates(directory, openssl)
    ctx = context(ca, client if mode == "mtls" else None)
    args = [*server, ca] if mode == "mtls" else [*server]
    with Fixture(executable, mode, args, context=ctx) as f:
        check(f.http()[::2] == (200, b"hello"), "HTTPS")
        f.wait_active()
        peer = f.http(target="/peer")[2].decode().split("|")
        check(peer[:3] == ["tls", "127.0.0.1", "-"], "TLS peer")
        if mode == "mtls":
            fingerprint = hashlib.sha256(ssl.PEM_cert_to_DER_cert(client[0].read_text())).hexdigest()
            check(peer[3] == fingerprint, "mTLS verified fingerprint")
        else:
            check(peer[3] == "", "unexpected client identity")
        f.wait_active()
        rejected_tls(f, ssl.create_default_context(), "localhost")
        rejected_tls(f, ctx, "wrong.test")
        if mode == "mtls":
            rejected_tls(f, context(ca))  # trusted server, no client certificate
        test_ws(f, extensive=False)
        test_drain(f)


def test_unix(executable, directory):
    directory.chmod(0o700)
    path = directory / "server.sock"
    unsafe = directory / "unsafe"
    unsafe.mkdir(mode=0o755)
    unsafe.chmod(0o755)
    for candidate in (unsafe / "s.sock", directory / "existing", directory / "symlink"):
        if candidate.name == "existing":
            candidate.write_text("do not delete", encoding="ascii")
        if candidate.name == "symlink":
            candidate.symlink_to(directory / "existing")
        run = subprocess.run([executable, "unix_invalid", str(candidate)], capture_output=True, text=True, timeout=10)
        check(run.returncode == 0 and run.stdout.strip() == "OK", "unsafe Unix path accepted")
    check((directory / "existing").read_text() == "do not delete" and (directory / "symlink").is_symlink(), "existing pathname changed")
    with Fixture(executable, "unix", [path], path=path) as f:
        check(stat.S_ISSOCK(path.stat().st_mode) and stat.S_IMODE(path.stat().st_mode) == 0o600, "Unix permissions")
        check(f.http(target="/peer")[2] == f"unix||{os.geteuid()}|".encode(), "SO_PEERCRED")
        f.wait_active()
        check(f.http("POST", "/echo", b"local\x00ipc")[2] == b"local\x00ipc", "Unix HTTP")
        f.wait_active()
        test_capacity(f)
        test_ws(f, extensive=False)
        test_drain(f)
        check(not path.exists(), "Unix normal cleanup")
    # Нельзя удалить чужой inode при замене имени во время работы.
    with Fixture(executable, "unix", [path], path=path) as f:
        moved = directory / "moved.sock"
        path.rename(moved)
        path.write_text("replacement", encoding="ascii")
        f.ok("ABORT")
        f.ok("WAIT_STOP")
        check(path.read_text() == "replacement" and stat.S_ISSOCK(moved.stat().st_mode), "Unix inode-safe cleanup")
        check(f.stats()["errors"] >= 1, "Unix cleanup diagnostic")


def test_pressure(f):
    # Небольшой receive buffer + 16 MiB нечитанного сообщения реально
    # блокируют запись; нет фиктивной задержки в production transport.
    with WS(f, small_receive=True) as ws:
        check(ws.message() == (1, b"welcome"), "pressure welcome")
        before = f.stats()["sends"]
        f.ok("PUSH_BIG")
        f.ok(f"WAIT_SEND {before + 1}")
        f.wait_active()
        s = f.stats()
        check(s["possibly_sent"] >= 1 and s["timed_sends"] >= 1, f"write timeout delivery: {s}")
    f.ok("STALE_WS")
    # Вторая сессия: прочитали первый fragment большого сообщения, значит
    # запись реально началась. Очередь + abort проверяются отдельно от timeout.
    with WS(f, small_receive=True) as ws:
        ws.message()
        before = f.stats()
        f.ok("PUSH_BIG")
        opcode, fin, payload = ws.frame()
        check(opcode == 2 and not fin and payload, "active fragmented write")
        f.ok("PUSH queued")
        f.ok("ABORT")
        f.ok("WAIT_STOP")
        after = f.stats()
        check(after["not_sent"] > before["not_sent"] and after["possibly_sent"] > before["possibly_sent"], "abort active/queued delivery")
        check(after["sends"] == after["completed"], "abort completion invariant")


def main():
    executable, mode, openssl = sys.argv[1:]
    with tempfile.TemporaryDirectory(prefix="qxs-server-") as temp:
        directory = pathlib.Path(temp)
        if mode == "plain":
            with Fixture(executable, mode) as f:
                test_http(f)
                test_capacity(f)
                test_ws(f)
                test_drain(f)
        elif mode in ("tls", "mtls"):
            test_tls(executable, mode, directory, openssl)
        elif mode == "unix":
            test_unix(executable, directory)
        elif mode == "pressure":
            with Fixture(executable, mode) as f:
                test_pressure(f)
        else:
            raise RuntimeError("unknown fixture mode")
    print(f"Server {mode}: OK")


if __name__ == "__main__":
    main()
