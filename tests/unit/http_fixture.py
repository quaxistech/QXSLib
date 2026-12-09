#!/usr/bin/env python3
"""Локальные тестовые серверы. Внешняя сеть и реальные API не используются."""
import contextlib
import gzip
import http.server
import os
import pathlib
import socketserver
import ssl
import subprocess
import sys
import tempfile
import threading
import time


class Server(http.server.ThreadingHTTPServer):
    # Запросы с отменой могут оставлять тестовый handler спящим.
    daemon_threads = True

    def __init__(self, address, handler):
        super().__init__(address, handler)
        self.lock = threading.Lock()
        self.seen = {}
        self.gates = {}

    def record(self, path):
        with self.lock:
            self.seen[path] = self.seen.get(path, 0) + 1

    def count(self, path):
        with self.lock:
            return self.seen.get(path, 0)

    def gate(self, name):
        with self.lock:
            return self.gates.setdefault(name, threading.Event())

    def handle_error(self, request, client_address):
        # Разрыв TCP при cancel/limit является ожидаемым результатом.
        pass


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def reply(self, body=b"ok", status=200, headers=()):
        self.send_response(status)
        for name, value in headers:
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def handle_request(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        path = self.path.split("?", 1)[0]
        self.server.record(path)
        if path.startswith("/seen/"):
            self.reply(str(self.server.count("/" + path[len("/seen/"):])).encode())
        elif path.startswith("/gate/"):
            self.server.gate(path[len("/gate/"):]).wait(5)
            self.reply()
        elif path.startswith("/release/"):
            self.server.gate(path[len("/release/"):]).set()
            self.reply()
        elif path == "/drop-after-request":
            # Удалённая сторона уже получила POST. Повтор недопустим.
            self.close_connection = True
        elif path == "/echo":
            self.reply(self.command.encode() + b"\n" + body)
        elif path == "/target":
            self.reply(self.path.encode("ascii"))
        elif path == "/headers":
            self.reply((self.headers.get("X-Signed", "missing") + "|" +
                        self.headers.get("X-Empty", "missing")).encode())
        elif path == "/sni":
            self.reply((getattr(self.connection, "qxs_sni", None) or "none").encode())
        elif path == "/host":
            self.reply(self.headers.get("Host", "").encode("ascii"))
        elif path == "/who":
            self.reply(self.server.server_address[0].encode())
        elif path == "/connection":
            # Один TCP client port сохраняется при reuse HTTP/1.1.
            self.reply(str(self.client_address[1]).encode())
        elif path == "/status":
            self.reply(b"rate limited", 429, [("Retry-After", "7")])
        elif path == "/server-error":
            self.reply(b"server error", 503)
        elif path == "/cookies":
            self.reply(b"ok", headers=[("Set-Cookie", "a=1"), ("Set-Cookie", "b=2")])
        elif path == "/interim":
            self.wfile.write(b"HTTP/1.1 103 Early Hints\r\nLink: </a>\r\n\r\n")
            self.reply()
        elif path == "/trailers":
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("Trailer", "X-Checksum")
            self.end_headers()
            self.wfile.write(b"3\r\nabc\r\n0\r\nX-Checksum: xyz\r\n\r\n")
        elif path == "/large":
            self.reply(b"x" * 8192)
        elif path == "/large-header":
            self.reply(headers=[("X-Large", "x" * 8192)])
        elif path == "/gzip":
            self.reply(gzip.compress(b"x" * 8192), headers=[("Content-Encoding", "gzip")])
        elif path == "/redirect":
            self.reply(b"", 302, [("Location", "/target?a=%2F&b=2")])
        elif path == "/loop":
            self.reply(b"", 302, [("Location", "/loop")])
        elif path == "/foreign":
            self.reply(b"", 302, [("Location", "http://127.0.0.1:1/")])
        elif path == "/bad-location":
            self.reply(b"", 302, [("Location", "//user@localhost/")])
        elif path == "/slow":
            time.sleep(0.7)
            self.reply()
        elif path == "/malformed":
            self.wfile.write(b"HTTP/1.1 200 OK\r\nBroken header\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
            self.close_connection = True
        elif path == "/truncated":
            self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Length: 10\r\nConnection: close\r\n\r\nabc")
            self.close_connection = True
        else:
            self.reply()

    do_GET = do_HEAD = do_POST = do_PUT = do_PATCH = do_DELETE = do_OPTIONS = handle_request


def certificates(directory, openssl):
    """Генерируем CA и три leaf с разными SAN; ключи остаются в tempdir."""
    def run(*args):
        subprocess.run([openssl, *args], cwd=directory, check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)

    run("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
        "-subj", "/CN=QXS Test CA", "-addext", "basicConstraints=critical,CA:TRUE",
        "-addext", "keyUsage=critical,keyCertSign,cRLSign", "-keyout", "ca.key", "-out", "ca.pem")
    for name, cn, san in [("good", "localhost", "DNS:localhost,IP:127.0.0.1"),
                          ("wrong", "localhost", "DNS:wrong.invalid"),
                          ("cn-only", "localhost", None)]:
        run("req", "-new", "-newkey", "rsa:2048", "-nodes", "-subj", f"/CN={cn}",
            "-keyout", f"{name}.key", "-out", f"{name}.csr")
        ext = "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\n"
        if san:
            ext += f"subjectAltName={san}\n"
        (directory / f"{name}.ext").write_text(ext, encoding="ascii")
        run("x509", "-req", "-in", f"{name}.csr", "-CA", "ca.pem", "-CAkey", "ca.key",
            "-CAcreateserial", "-days", "2", "-extfile", f"{name}.ext", "-out", f"{name}.pem")


def tls_context(directory, name, alpn):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(directory / f"{name}.pem", directory / f"{name}.key")
    ctx.set_alpn_protocols(alpn)
    def record_sni(sock, name, context):
        sock.qxs_sni = name
    ctx.set_servername_callback(record_sni)
    return ctx


class H2Handler(socketserver.BaseRequestHandler):
    """Настоящий HTTP/2 поверх TLS/ALPN; не имитация заголовка HTTP/2."""
    def handle(self):
        from h2.config import H2Configuration
        from h2.connection import H2Connection
        from h2.events import DataReceived, StreamEnded, RequestReceived
        with self.server.context.wrap_socket(self.request, server_side=True) as conn:
            conn.settimeout(8)
            if conn.selected_alpn_protocol() != "h2":
                return
            h2 = H2Connection(config=H2Configuration(client_side=False, header_encoding="utf-8"))
            h2.initiate_connection()
            conn.sendall(h2.data_to_send())
            # Задерживаем первые два ответа до одновременного появления
            # двух stream в одном TCP-соединении: проверяем multiplexing.
            pending = []
            while True:
                data = conn.recv(65536)
                if not data:
                    return
                for event in h2.receive_data(data):
                    if isinstance(event, DataReceived):
                        h2.acknowledge_received_data(event.flow_controlled_length, event.stream_id)
                    elif isinstance(event, RequestReceived):
                        pass
                    elif isinstance(event, StreamEnded):
                        pending.append(event.stream_id)
                if len(pending) >= 2:
                    for sid in pending:
                        body = str(self.client_address[1]).encode()
                        h2.send_headers(sid, [(":status", "200"), ("content-length", str(len(body)))])
                        h2.send_data(sid, body, end_stream=True)
                    pending.clear()
                conn.sendall(h2.data_to_send())


class H2Server(socketserver.ThreadingTCPServer):
    daemon_threads = True

    def handle_error(self, request, client_address):
        pass


@contextlib.contextmanager
def running(server):
    thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True)
    thread.start()
    try:
        yield str(server.server_address[1])
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


def main():
    executable, mode, openssl = sys.argv[1:]
    # Проверяем игнорирование переменных proxy. Адрес 1 не должен
    # использоваться даже при наличии HTTP_PROXY/HTTPS_PROXY/ALL_PROXY.
    env = dict(os.environ)
    for name in ("http_proxy", "https_proxy", "all_proxy", "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY"):
        env[name] = "http://127.0.0.1:1"
    env["NO_PROXY"] = env["no_proxy"] = ""
    if mode == "plain":
        server = Server(("127.0.0.1", 0), Handler)
        with running(server) as port:
            result = subprocess.run([executable, mode, port], env=env, timeout=60).returncode
            if server.count("/must-not-send") != 0:
                raise RuntimeError("policy-denied endpoint received application data")
            if server.count("/drop-after-request") != 1 and result == 0:
                raise RuntimeError("POST must reach server exactly once")
            return result
    if mode == "dns":
        # Два настоящих TCP listeners с одним портом на разных loopback IP.
        # Только DNS-ответы управляются из C++ test executable.
        first = Server(("127.0.0.1", 0), Handler)
        with running(first) as port:
            second = Server(("127.0.0.2", int(port)), Handler)
            with running(second):
                result = subprocess.run([executable, mode, port], env=env, timeout=60).returncode
                if any(server.count("/must-not-send") for server in (first, second)):
                    raise RuntimeError("rejected DNS answer reached HTTP server")
                return result
    if mode == "h2":
        try:
            import h2  # noqa: F401
        except ImportError:
            print("HTTP/2 test skipped: install python3-h2")
            return 77
    with tempfile.TemporaryDirectory(prefix="qxs-http-") as temp:
        directory = pathlib.Path(temp)
        certificates(directory, openssl)
        ca = str(directory / "ca.pem")
        with contextlib.ExitStack() as stack:
            if mode == "h2":
                server = H2Server(("127.0.0.1", 0), H2Handler)
                server.context = tls_context(directory, "good", ["h2"])
                port = stack.enter_context(running(server))
                return subprocess.run([executable, mode, port, ca], env=env, timeout=60).returncode
            ports = []
            servers = []
            for name in ("good", "wrong", "cn-only"):
                server = Server(("127.0.0.1", 0), Handler)
                server.socket = tls_context(directory, name, ["http/1.1"]).wrap_socket(server.socket, server_side=True)
                ports.append(stack.enter_context(running(server)))
                servers.append(server)
            result = subprocess.run([executable, mode, *ports, ca], env=env, timeout=60).returncode
            if any(server.count("/must-not-send") != 0 for server in servers):
                raise RuntimeError("TLS-denied endpoint received application data")
            return result


if __name__ == "__main__":
    sys.exit(main())
