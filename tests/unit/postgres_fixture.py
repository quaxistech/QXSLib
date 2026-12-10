#!/usr/bin/env python3
"""Изолированные fixtures: scripted PostgreSQL wire peer и настоящий кластер.

Wire fixture не реализует SQL. Он моделирует конкретные ответы backend,
обрыв COMMIT и задержку startup/query. Реальные SQL, MVCC, advisory locks
и TLS отдельно проверяются в временном PostgreSQL cluster.
"""

import os
import pathlib
import secrets
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading


def frame(kind, payload=b""):
    return kind + struct.pack("!I", len(payload) + 4) + payload


def recv_exact(sock, count):
    data = bytearray()
    while len(data) < count:
        piece = sock.recv(count - len(data))
        if not piece:
            raise EOFError
        data.extend(piece)
    return bytes(data)


def row_description(columns):
    payload = struct.pack("!H", len(columns))
    for name, oid, width in columns:
        payload += name.encode("ascii") + b"\0" + struct.pack("!IhIhih", 0, 0, oid, width, -1, 0)
    return frame(b"T", payload)


def data_row(values):
    payload = struct.pack("!H", len(values))
    for value in values:
        if value is None:
            payload += struct.pack("!i", -1)
        else:
            payload += struct.pack("!I", len(value)) + value
    return frame(b"D", payload)


def scripted_peer(conn, stalled):
    conn.settimeout(8)
    try:
        length = struct.unpack("!I", recv_exact(conn, 4))[0]
        if length < 8 or length > 65536:
            raise ValueError("bad startup length")
        startup = recv_exact(conn, length - 4)
        if stalled:
            # Не посылаем даже AuthenticationOk: клиент обязан ограничить
            # startup абсолютным deadline, а не зависеть от peer.
            while conn.recv(4096):
                pass
            return
        major, minor = struct.unpack("!HH", startup[:4])
        if major != 3:
            raise ValueError("unexpected PostgreSQL protocol major")
        if minor:
            # Явно объявляем версию 3.0, если клиент предложил новый minor.
            conn.sendall(frame(b"v", struct.pack("!II", 0, 0)))
        conn.sendall(frame(b"R", struct.pack("!I", 0)) +
                     frame(b"S", b"server_version\x0018.0\x00") +
                     frame(b"S", b"client_encoding\x00UTF8\x00") +
                     frame(b"S", b"standard_conforming_strings\x00on\x00") +
                     frame(b"K", struct.pack("!II", 123, 456)) + frame(b"Z", b"I"))
        tx = b"I"
        query = ""
        while True:
            kind = recv_exact(conn, 1)
            n = struct.unpack("!I", recv_exact(conn, 4))[0]
            if n < 4 or n > 1024 * 1024:
                raise ValueError("bad extended frame length")
            payload = recv_exact(conn, n - 4)
            if kind == b"P":  # Parse: unnamed statement and SQL.
                query = payload.split(b"\0", 2)[1].decode("utf8")
                conn.sendall(frame(b"1"))
            elif kind == b"B":
                conn.sendall(frame(b"2"))
            elif kind == b"D":
                if query == "SELECT wire_values":
                    conn.sendall(row_description([("amount", 1700, -1), ("payload", 17, -1),
                                                  ("empty", 25, -1), ("missing", 25, -1)]))
                elif query.startswith("SELECT"):
                    conn.sendall(row_description([("value", 25, -1)]))
                else:
                    conn.sendall(frame(b"n"))
            elif kind == b"E":
                if query == "COMMIT":
                    # Запрос принят, ответ намеренно не отправляется.
                    # Клиент не может определить исход COMMIT.
                    return
                if query == "SELECT wire_sleep":
                    # Не блокируем весь fixture: только этот peer.
                    while conn.recv(4096):
                        pass
                    return
                if query == "SELECT wire_values":
                    conn.sendall(data_row([b"12345678901234567890.123456789", b"\\x00ff", b"", None]) +
                                 frame(b"C", b"SELECT 1\0"))
                elif query == "SELECT wire_many":
                    conn.sendall(b"".join(data_row([str(i).encode()]) for i in range(5)) + frame(b"C", b"SELECT 5\0"))
                elif query == "SELECT wire_error":
                    conn.sendall(frame(b"E", b"SERROR\0VERROR\0C23505\0Mfixture constraint\0\0"))
                    if tx == b"T":
                        tx = b"E"
                elif query.startswith("BEGIN"):
                    tx = b"T"
                    conn.sendall(frame(b"C", b"BEGIN\0"))
                elif query == "ROLLBACK":
                    tx = b"I"
                    conn.sendall(frame(b"C", b"ROLLBACK\0"))
                else:
                    raise ValueError(f"unexpected scripted query: {query}")
            elif kind == b"S":
                conn.sendall(frame(b"Z", tx))
            elif kind == b"X":
                return
            elif kind != b"H":
                raise ValueError("unexpected frontend message")
    except (EOFError, ConnectionResetError, BrokenPipeError):
        # При deadline/limit клиент намеренно закрывает соединение.
        return


def wire_fixture(executable, mode):
    with tempfile.TemporaryDirectory(prefix="qxslib-pg-wire-", dir="/tmp") as directory:
        port = 5432  # Имя Unix socket уникально за счёт приватного каталога.
        errors = []
        workers = []
        stop = threading.Event()
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
            listener.bind(str(pathlib.Path(directory) / f".s.PGSQL.{port}"))
            listener.listen(8)
            listener.settimeout(0.1)

            def handle(conn):
                with conn:
                    try:
                        scripted_peer(conn, mode == "stall")
                    except Exception as exc:  # Превращаем ошибку fixture в CTest failure.
                        errors.append(str(exc))

            def accept():
                while not stop.is_set():
                    try:
                        conn, _ = listener.accept()
                    except socket.timeout:
                        continue
                    thread = threading.Thread(target=handle, args=(conn,))
                    workers.append(thread)
                    thread.start()

            acceptor = threading.Thread(target=accept)
            acceptor.start()
            try:
                rc = subprocess.run([executable, mode, directory, str(port)], timeout=15, check=False).returncode
            finally:
                stop.set()
                acceptor.join()
                for worker in workers:
                    worker.join()
            if errors:
                raise RuntimeError("wire fixture: " + "; ".join(errors))
            return rc


def find_server_bin():
    candidates = []
    if shutil.which("pg_config"):
        candidates.append(pathlib.Path(subprocess.check_output(["pg_config", "--bindir"], text=True).strip()))
    candidates.extend(sorted(pathlib.Path("/usr/lib/postgresql").glob("*/bin"), reverse=True))
    if shutil.which("initdb"):
        candidates.append(pathlib.Path(shutil.which("initdb")).parent)
    for directory in candidates:
        if all((directory / name).is_file() for name in ("initdb", "pg_ctl", "postgres")):
            return directory
    return None


def run_real(executable, openssl):
    bindir = find_server_bin()
    if bindir is None or os.geteuid() == 0:
        print("SKIP: PostgreSQL server binaries required; run CTest as an unprivileged user")
        return 77
    # Никаких обращений к существующему PostgreSQL пользователя. Кластер
    # создаётся только в отдельном 0700 /tmp каталоге и удаляется после теста.
    with tempfile.TemporaryDirectory(prefix="qxslib-pg-real-", dir="/tmp") as directory:
        root = pathlib.Path(directory)
        data = root / "data"
        sockets = root / "socket"
        sockets.mkdir(mode=0o700)
        password = secrets.token_urlsafe(24)
        pwfile = root / "password"
        fd = os.open(pwfile, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
        with os.fdopen(fd, "w") as f:
            f.write(password + "\n")
        subprocess.run([str(bindir / "initdb"), "-D", str(data), "--username=qxslib",
                        "--auth-local=trust", "--auth-host=scram-sha-256", "--no-locale", "--encoding=UTF8",
                        "--pwfile=" + str(pwfile)], check=True, stdout=subprocess.DEVNULL, timeout=40)
        pwfile.unlink()
        cert, key = data / "server.crt", data / "server.key"
        subprocess.run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                        "-subj", "/CN=qxslib-pg.test", "-addext", "subjectAltName=DNS:qxslib-pg.test",
                        "-keyout", str(key), "-out", str(cert)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=20)
        key.chmod(0o600)
        # TCP port нужен только TLS-тесту. Другие подключения отвергаются.
        # Сокет освобождается непосредственно перед запуском postgres;
        # если иной процесс займёт порт, pg_ctl завершит тест ошибкой.
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            port = reservation.getsockname()[1]
        (data / "pg_hba.conf").write_text("local all all trust\nhostssl all all 127.0.0.1/32 scram-sha-256\nhost all all 127.0.0.1/32 reject\n")
        with (data / "postgresql.conf").open("a") as f:
            f.write(f"\nlisten_addresses = '127.0.0.1'\nport = {port}\nunix_socket_directories = '{sockets}'\n"
                    "unix_socket_permissions = 0700\nssl = on\nfsync = on\nsynchronous_commit = on\n")
        ctl = str(bindir / "pg_ctl")
        log = root / "server.log"
        try:
            subprocess.run([ctl, "-D", str(data), "-l", str(log), "-w", "-t", "25", "start"],
                           check=True, timeout=35, stdout=subprocess.DEVNULL)
            env = dict(os.environ)
            env["QXS_TEST_PG_PASSWORD"] = password
            return subprocess.run([executable, "real", str(sockets), str(port), str(cert)],
                                  env=env, check=False, timeout=60).returncode
        finally:
            if (data / "postmaster.pid").exists():
                subprocess.run([ctl, "-D", str(data), "-m", "fast", "-w", "-t", "25", "stop"],
                               check=True, stdout=subprocess.DEVNULL, timeout=35)


def main():
    executable, mode, openssl = sys.argv[1:4]
    # Не используем случайно настройки чужого PG из окружения теста.
    for key in list(os.environ):
        if key.startswith("PG"):
            os.environ.pop(key)
    if mode == "wire":
        return wire_fixture(executable, "stall") or wire_fixture(executable, "wire")
    if mode == "real":
        return run_real(executable, openssl)
    raise ValueError("unknown fixture mode")


if __name__ == "__main__":
    sys.exit(main())
