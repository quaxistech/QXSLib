#!/usr/bin/env python3
"""Сквозная проверка: реальный listener, worker pool, ledger и журнал.

Python stdlib — независимый HTTP/WS/HMAC oracle. Все данные синтетические.
Режим pg создаёт отдельный приватный Unix PostgreSQL кластер; чужие
переменные PG* и работающий пользовательский кластер не используются.
"""
import base64
import concurrent.futures
import contextlib
import hashlib
import hmac
import http.client
import json
import os
import pathlib
import select
import signal
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import time


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


@contextlib.contextmanager
def cluster(root):
    # Повторно используем обнаружение официальных server binaries.
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / "unit"))
    from postgres_fixture import find_server_bin
    bindir = find_server_bin()
    if bindir is None or os.geteuid() == 0:
        yield None
        return
    data, sockets = root / "pgdata", root / "pgsock"
    sockets.mkdir(mode=0o700)
    sockets.chmod(0o700)
    subprocess.run([str(bindir / "initdb"), "-D", str(data), "--username=qxslib",
                    "--auth-local=trust", "--auth-host=reject", "--no-locale", "--encoding=UTF8"],
                   check=True, stdout=subprocess.DEVNULL, timeout=60)
    # TCP полностью отключён, порт — лишь имя Unix socket внутри root.
    with (data / "postgresql.conf").open("a") as f:
        f.write(f"\nlisten_addresses = ''\nport = 5432\nunix_socket_directories = '{sockets}'\n"
                "unix_socket_permissions = 0700\nfsync = on\nsynchronous_commit = on\n")
    ctl = str(bindir / "pg_ctl")
    try:
        subprocess.run([ctl, "-D", str(data), "-l", str(root / "pg.log"), "-w", "-t", "30", "start"],
                       check=True, stdout=subprocess.DEVNULL, timeout=40)
        yield sockets
    finally:
        if (data / "postmaster.pid").exists():
            subprocess.run([ctl, "-D", str(data), "-m", "fast", "-w", "-t", "30", "stop"],
                           check=True, stdout=subprocess.DEVNULL, timeout=40)


def request(port, path, body=None, key=None, signature=None):
    headers = {}
    if key is not None:
        signature = hmac.new(key, path.encode() + b"\n" + body, hashlib.sha256).hexdigest()
    if signature is not None:
        headers["X-QXS-Signature"] = signature
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        conn.request("GET" if body is None else "POST", path, body, headers)
        response = conn.getresponse()
        return response.status, response.read()
    finally:
        conn.close()


@contextlib.contextmanager
def running(command):
    # stderr наследуется CTest, чтобы ошибки санитайзеров были видимы.
    # select ограничивает ожидание старта; timeout cleanup не оставляет
    # дочерний сервис или его pipe после неудачной проверки.
    with subprocess.Popen(command, stdout=subprocess.PIPE, stdin=subprocess.DEVNULL) as p:
        try:
            require(select.select([p.stdout], [], [], 25)[0], "service startup timeout")
            line = p.stdout.readline().decode("ascii").strip().split()
            require(len(line) == 2 and line[0] == "PORT", "service startup failed")
            port = int(line[1])
            require(0 < port <= 65535, "listener port")
            deadline = time.monotonic() + 10
            while True:
                require(p.poll() is None, "service exited during startup")
                if request(port, "/readyz") == (200, b"ok"):
                    break
                require(time.monotonic() < deadline, "readiness probe failed")
                time.sleep(0.05)
            yield port
            p.send_signal(signal.SIGTERM)
            require(p.wait(timeout=20) == 0, "graceful SIGTERM shutdown failed")
        finally:
            if p.poll() is None:
                p.kill()
                p.wait(timeout=10)


def websocket(port):
    # Независимый минимальный RFC 6455 peer: проверяем upgrade, server push,
    # бинарный echo и нормальное завершение. Не используем production client.
    with socket.create_connection(("127.0.0.1", port), timeout=5) as sock:
        sock.settimeout(5)
        with sock.makefile("rb") as f:
            key = base64.b64encode(os.urandom(16)).decode("ascii")
            sock.sendall((f"GET /events HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\n"
                          f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
            require(f.readline().startswith(b"HTTP/1.1 101 "), "WS upgrade")
            headers = {}
            for _ in range(64):
                line = f.readline(4096)
                if line == b"\r\n":
                    break
                name, value = line.split(b":", 1)
                headers[name.lower()] = value.strip()
            else:
                raise RuntimeError("WS response headers")
            expected = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest())
            require(headers.get(b"sec-websocket-accept") == expected, "WS accept hash")

            def send(opcode, payload):
                require(len(payload) < 126, "fixture payload")
                mask = os.urandom(4)
                sock.sendall(bytes([0x80 | opcode, 0x80 | len(payload)]) + mask +
                             bytes(v ^ mask[i % 4] for i, v in enumerate(payload)))

            def receive():
                a, b = f.read(2)
                require(a & 0x80 and not a & 0x70 and b < 126, "WS frame profile")
                payload = f.read(b)
                require(len(payload) == b, "WS payload size")
                return a & 15, payload

            require(receive() == (1, b"ready"), "server push")
            send(2, b"a\0b\xff")
            require(receive() == (2, b"a\0b\xff"), "binary echo")
            send(8, struct.pack("!H", 1000))
            opcode, payload = receive()
            require(opcode == 8 and payload[:2] == struct.pack("!H", 1000), "WS close")
            sock.shutdown(socket.SHUT_WR)


def scenario(root, executable, mode, client, sockets=None):
    key = os.urandom(32)
    secret = root / "secret"
    with os.fdopen(os.open(secret, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600), "wb") as f:
        f.write(key)
    secret.chmod(0o600)
    journal, ledger = root / "journal.db", root / "ledger.db"
    if mode == "example":
        config = root / "config.json"
        data = {"port": 0, "ledger_path": str(ledger), "journal_path": str(journal), "key_file": str(secret)}
        config.write_text(json.dumps(data))
        config.chmod(0o600)
        subprocess.run([executable, "--help"], check=True, timeout=10)
        subprocess.run([executable, "--version"], check=True, timeout=10)
        command = [executable, "--config", str(config)]
        subprocess.run(command + ["--check-config"], check=True, timeout=10)
        require(not ledger.exists() and not journal.exists(), "check-config wrote DB")
        config.write_text(json.dumps({**data, "unknown": 1}))
        require(subprocess.run(command + ["--check-config"], timeout=10).returncode != 0, "unknown config accepted")
        config.write_text(json.dumps(data))
    else:
        command = [executable, str(journal), str(secret)]
        command += [str(ledger)] if sockets is None else [str(sockets), "5432", "qxslib"]
    payload = b"alpha\n0.005\n60000.05"
    total = b"300.00025000"
    with running(command) as port:
        require(request(port, "/livez") == (200, b"ok"), "liveness")
        require(request(port, "/record", payload, signature="0" * 64)[0] == 403, "bad HMAC accepted")
        require(request(port, "/record", b"bad\n-1\n2", key)[0] == 400, "negative amount accepted")
        require(request(port, "/record", payload, key) == (201, total), "first ledger commit")
        require(request(port, "/record", payload, key) == (200, total), "idempotent repeat")
        require(request(port, "/record", b"alpha\n0.006\n60000.05", key)[0] == 409, "fingerprint conflict")
        def submit_record(_):
            return request(port, "/record", b"race\n2\n3", key)
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            results = list(pool.map(submit_record, range(8)))
        require(sum(code == 201 for code, _ in results) == 1, f"one winner: {results}")
        require(all(code in (200, 201, 409) for code, _ in results), f"unexpected concurrent result: {results}")
        require(request(port, "/record", b"race\n2\n3", key) == (200, b"6.00000000"), "race final state")
        status, metrics = request(port, "/metrics")
        require(status == 200 and b"example_requests_total " in metrics, "metrics exposition")
        websocket(port)
        if client != "-":
            subprocess.run([client, str(port), str(secret)], check=True, timeout=30)
    # Test-only имитируем потерю локальной финальной отметки ПОСЛЕ
    # ledger COMMIT. Не выдаём эту подмену за реальное отключение питания.
    # Вторая запись uncertain не имеет evidence: запрещено replay/reject.
    with contextlib.closing(sqlite3.connect(journal)) as conn:
        with conn:
            require(conn.execute("UPDATE qxs_operation_journal SET state=1 WHERE id='alpha' AND state=2").rowcount == 1,
                    "seed recovery state")
            h = hashlib.sha256(b"missing\n1\n2").hexdigest()
            # Схема Journal v2: metadata входит в durable intent.
            # Пример сервиса регистрирует пустые metadata. Здесь только
            # test-only имитация ambiguous intent без внешнего evidence.
            conn.execute(
                "INSERT INTO qxs_operation_journal(id,fingerprint,state,created_ms,updated_ms,metadata) "
                "VALUES('missing',?,1,0,0,'')", (h,))
    with running(command) as port:
        require(request(port, "/record", payload, key)[0] == 409, "uncertain replay")
        require(request(port, "/reconcile", b"alpha", key) == (200, total), "reconcile committed ledger")
        require(request(port, "/record", payload, key) == (200, total), "reconciled repeat")
        require(request(port, "/reconcile", b"missing", key)[0] == 409, "no evidence remains uncertain")
        require(request(port, "/record", b"missing\n1\n2", key)[0] == 409, "missing replay forbidden")
    with contextlib.closing(sqlite3.connect(journal)) as conn:
        require(conn.execute("SELECT id,state FROM qxs_operation_journal WHERE id IN ('alpha','missing','race') ORDER BY id").fetchall()
                == [("alpha", 2), ("missing", 1), ("race", 2)], "durable journal states")
    if sockets is None:
        with contextlib.closing(sqlite3.connect(ledger)) as conn:
            require(conn.execute("SELECT id,amount FROM qxs_example_ledger WHERE id IN ('alpha','missing','race') ORDER BY id").fetchall()
                    == [("alpha", total.decode()), ("race", "6.00000000")], "exact ledger and no duplicate")
    print("Service integration: OK", mode)


def main():
    executable, mode, client = sys.argv[1:4]
    require(mode in ("sqlite", "pg", "example"), "fixture mode")
    for key in list(os.environ):
        if key.startswith("PG"):
            os.environ.pop(key)
    with tempfile.TemporaryDirectory(prefix="qxs-e2e-", dir="/tmp") as directory:
        root = pathlib.Path(directory)
        root.chmod(0o700)
        if mode == "pg":
            with cluster(root) as sockets:
                if sockets is None:
                    print("SKIP: PostgreSQL server binaries required, unprivileged user")
                    return 77
                scenario(root, executable, mode, client, sockets)
        else:
            scenario(root, executable, mode, client)
    return 0


if __name__ == "__main__":
    sys.exit(main())
