#!/usr/bin/env python3
"""Единая приёмка QXSLib на Ubuntu. Не изменяет исходники и Git.

Используются только CMake/Ninja/CTest и Python stdlib. Каждый subprocess
имеет отдельный log, а CTest — JUnit XML; пропущенный тест не считается
успехом. Выполнять от обычного пользователя (реальный PostgreSQL initdb).
"""
import argparse
import os
import pathlib
import shlex
import subprocess
import sys
import xml.etree.ElementTree as ET

ROOT = pathlib.Path(__file__).resolve().parents[1]
BUILD = ROOT / "build" / "acceptance"
LOGS = BUILD / "logs"
COMPONENTS = ("JSON", "LOG", "NET", "HTTP", "WEBSOCKET", "SERVER", "POSTGRES",
              "SQLITE", "JOURNAL", "DECIMAL", "MONEY", "MATH", "CRYPTO", "ENCODING",
              "CONCURRENCY", "PROCESS", "METRICS", "HEALTH", "CLI", "RUNTIME")
# Количество зарегистрированных tests — строгая проверка полноты матрицы,
# а не только exit code CTest. Синхронизировать при добавлении нового теста.
ISOLATED = {
    "core": ((), 2), "json": (("JSON",), 3), "log": (("LOG",), 3),
    "net": (("NET",), 4), "http": (("NET", "HTTP"), 8),
    "websocket": (("NET", "WEBSOCKET"), 7), "server": (("NET", "SERVER"), 9),
    "postgres": (("POSTGRES",), 4), "sqlite": (("SQLITE",), 3),
    "journal": (("SQLITE", "JOURNAL"), 4), "decimal": (("DECIMAL",), 4),
    "money": (("DECIMAL", "MONEY"), 5), "math": (("MATH",), 3),
    "crypto": (("CRYPTO",), 4), "encoding": (("ENCODING",), 3),
    "concurrency": (("CONCURRENCY",), 3), "process": (("PROCESS",), 3),
    "metrics": (("METRICS",), 3), "health": (("HEALTH",), 3), "cli": (("CLI",), 3),
    "runtime": (("CONCURRENCY", "METRICS", "HEALTH", "RUNTIME"), 6),
}
CONSUMERS = ("consumer", "net_consumer", "http_consumer", "websocket_consumer",
             "server_consumer", "postgres_consumer", "sqlite_consumer", "journal_consumer",
             "decimal_consumer", "money_consumer", "math_consumer", "crypto_consumer",
             "encoding_consumer", "concurrency_consumer", "process_consumer", "metrics_consumer",
             "health_consumer", "cli_consumer", "runtime_consumer", "all_consumer")
PHASES = ("debug", "release", "asan", "tsan", "isolation", "external", "invalid", "umask", "stress", "final")
# CTest until-fail: первая ошибка останавливает повтор именно данного test.
# Никакого until-pass, скрывающего flaky failure.
STRESS = {
    "http_plain": 100, "http_tls": 20, "http_h2": 20, "http_dns": 100, "transport_v2": 20,
    "websocket_plain": 100, "websocket_tls": 20, "websocket_dns": 100,
    "server_plain": 50, "server_tls": 20, "server_mtls": 20, "server_unix": 50, "server_pressure": 50,
    "postgres_wire": 50, "postgres_real": 10, "sqlite": 50, "journal": 50,
    "decimal": 20, "decimal_oracle": 10, "money": 20, "math": 20,
    "crypto": 20, "crypto_rsa": 10, "encoding": 20,
    "concurrency": 50, "process": 20, "metrics": 20, "health": 20, "cli": 10, "runtime": 50,
    "integration_sqlite": 20, "integration_pg": 10, "integration_example": 10,
}
# TSan omits JSON only (известный конфликт инструмента с используемой
# Boost.JSON конфигурацией). E2E driver остаётся, example launcher без JSON
# не собирается. Никаких suppressions для фактических race reports.
COUNTS = {"debug": 39, "release": 39, "asan": 39, "tsan": 37}


class Failed(RuntimeError):
    pass


def run(label, argv, env=None, expected_failure=None):
    """Дублируем весь вывод в log. Не используем shell или eval."""
    LOGS.mkdir(parents=True, exist_ok=True)
    path = LOGS / (label + ".log")
    command = [str(x) for x in argv]
    print("\n==========", label, "==========\n" + shlex.join(command), flush=True)
    with path.open("w", encoding="utf-8") as log:
        log.write(shlex.join(command) + "\n")
        log.flush()
        with subprocess.Popen(command, cwd=ROOT, env=env, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace") as p:
            try:
                for line in p.stdout:
                    print(line, end="", flush=True)
                    log.write(line)
                    log.flush()
                rc = p.wait()
            except BaseException:
                if p.poll() is None:
                    p.terminate()
                    try:
                        p.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        p.kill()
                        p.wait()
                raise
    if expected_failure is not None:
        output = path.read_text(encoding="utf-8")
        # Проверяем конкретную диагностику, а не случайный отказ компилятора.
        if rc == 0 or expected_failure not in output:
            raise Failed(f"Expected configuration rejection not found: {path}")
    elif rc != 0:
        raise Failed(f"Command failed ({rc}): {path}")


def flags(enabled, tests=True, examples=False):
    return [f"-DQXSLIB_BUILD_{c}={'ON' if c in enabled else 'OFF'}" for c in COMPONENTS] + [
        f"-DQXSLIB_BUILD_TESTS={'ON' if tests else 'OFF'}",
        f"-DQXSLIB_BUILD_EXAMPLES={'ON' if examples else 'OFF'}"]


def environment(profile):
    env = dict(os.environ)
    if profile == "asan":
        env.update(ASAN_OPTIONS="detect_leaks=1:halt_on_error=1", UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
    if profile == "tsan":
        env["TSAN_OPTIONS"] = "halt_on_error=1"
    return env


def configure(args, label, directory, source, options, profile="debug", failure=None):
    # --fresh сбрасывает только CMake cache выбранного build directory.
    # Остальные каталоги сборки и пользовательские данные не удаляем.
    cmd = ["cmake"] + (["--fresh"] if args.fresh or failure else [])
    cmd += ["-S", source, "-B", directory, "-G", "Ninja", "-DCMAKE_CXX_COMPILER=/usr/bin/g++",
            "-DCMAKE_BUILD_TYPE=" + ("Release" if profile == "release" else "Debug")]
    cxx, linker = "-Werror", ""
    if profile == "asan":
        cxx += " -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie"
        linker = "-fsanitize=address,undefined -no-pie"
    elif profile == "tsan":
        cxx += " -fsanitize=thread -fno-omit-frame-pointer -Wno-error=tsan"
        linker = "-fsanitize=thread"
    cmd += ["-DCMAKE_CXX_FLAGS=" + cxx, "-DCMAKE_EXE_LINKER_FLAGS=" + linker]
    if profile in ("asan", "tsan"):
        cmd += ["-DCMAKE_CXX_FLAGS_DEBUG=-g1"]
    run(label + "-configure", cmd + options, expected_failure=failure)


def build(args, label, directory):
    run(label + "-build", ["cmake", "--build", directory, "--parallel", args.jobs])


def ctest(label, directory, expected, profile="debug", pattern=None, repeat=None):
    # CTest 3.28+ поддерживает --output-junit и --no-tests=error.
    # JUnit нужен, поскольку exit code 0 сам по себе допускает SKIP.
    xml = LOGS / (label + ".xml")
    xml.unlink(missing_ok=True)
    cmd = ["ctest", "--test-dir", directory, "--output-on-failure", "--no-tests=error", "--output-junit", xml]
    if pattern:
        cmd += ["-R", pattern]
    if repeat:
        cmd += ["--repeat", "until-fail:" + str(repeat)]
    run(label, cmd, environment(profile))
    if not xml.is_file():
        raise Failed(f"Missing CTest JUnit: {xml}")
    cases = ET.parse(xml).getroot().findall(".//testcase")
    names = [c.get("name") for c in cases]
    if len(cases) != expected or len(set(names)) != expected:
        raise Failed(f"{label}: expected {expected} unique tests; got {len(cases)} ({xml})")
    for case in cases:
        if case.find("skipped") is not None or case.find("failure") is not None or case.find("error") is not None or case.get("status") in ("notrun", "skipped", "fail", "failed"):
            raise Failed(f"{label}: skipped/failed test {case.get('name')} ({xml})")
    print(f"ACCEPTED: {label}: {expected}/{expected}, no skipped", flush=True)


def profile(args, name):
    directory = BUILD / name
    enabled = tuple(c for c in COMPONENTS if name != "tsan" or c != "JSON")
    configure(args, name, directory, ROOT, flags(enabled), name)
    build(args, name, directory)
    ctest(name + "-test", directory, COUNTS[name], name)
    # Не принимаем профиль, случайно собравший лишь часть статических libs.
    libs = list(directory.glob("libqxs_*.a"))
    expected = 21 if name == "tsan" else 23
    if len(libs) != expected:
        raise Failed(f"{name}: expected {expected} static libraries, found {len(libs)}")


def isolation(args):
    for name, (enabled, count) in ISOLATED.items():
        label = "only-" + name
        directory = BUILD / label
        configure(args, label, directory, ROOT, flags(enabled))
        build(args, label, directory)
        ctest(label + "-test", directory, count)


def external(args):
    for name in CONSUMERS:
        label = "external-" + name
        directory = BUILD / label
        configure(args, label, directory, ROOT / "tests" / "integration" / name, [], "release")
        build(args, label, directory)
        ctest(label + "-test", directory, 1, "release")


def invalid(args):
    # Каждая обязательная зависимость тестируется отдельно. Для Runtime
    # включаем две другие, чтобы доказать отказ именно по отсутствующей.
    pairs = [("HTTP", "NET"), ("WEBSOCKET", "NET"), ("SERVER", "NET"), ("JOURNAL", "SQLITE"),
             ("MONEY", "DECIMAL"), ("RUNTIME", "CONCURRENCY"), ("RUNTIME", "METRICS"), ("RUNTIME", "HEALTH")]
    for component, dependency in pairs:
        enabled = {component}
        if component == "RUNTIME":
            enabled.update({"CONCURRENCY", "METRICS", "HEALTH"} - {dependency})
        label = f"invalid-{component.lower()}-without-{dependency.lower()}"
        configure(args, label, BUILD / label, ROOT, flags(enabled, False),
                  failure=f"QXSLIB_BUILD_{component} requires QXSLIB_BUILD_{dependency}")
    label = "invalid-examples"
    configure(args, label, BUILD / label, ROOT, flags((), False, True), failure="QXSLIB_BUILD_EXAMPLES requires")


def umask_tests():
    # Python меняет umask только своего процесса, восстанавливает даже
    # при failure. У дочернего CTest именно этот mask.
    for mask in (0o0000, 0o0002, 0o0022, 0o0077):
        old = os.umask(mask)
        try:
            ctest(f"umask-{mask:04o}", BUILD / "debug", COUNTS["debug"])
        finally:
            os.umask(old)


def stress():
    for name, repeats in STRESS.items():
        ctest("stress-release-" + name, BUILD / "release", 1, "release", rf"^qxslib\.{name}$", repeats)
    # Полный отложенный контур (9–12) под санитайзерами. Серверный и WS
    # контур также повторяем; TSan пропускает только отсутствующий launcher.
    names = ("transport_v2", "websocket_plain", "websocket_tls", "websocket_dns", "server_plain", "server_tls", "server_mtls",
             "server_unix", "server_pressure", "postgres_wire", "postgres_real", "sqlite", "journal", "decimal",
             "decimal_oracle", "money", "math", "crypto", "crypto_rsa", "encoding", "concurrency", "process",
             "metrics", "health", "cli", "runtime", "integration_sqlite", "integration_pg", "integration_example")
    for name in ("asan", "tsan"):
        selected = tuple(n for n in names if name != "tsan" or n != "integration_example")
        for test in selected:
            ctest(f"stress-{name}-{test}", BUILD / name, 1, name, rf"^qxslib\.{test}$", 10)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--phase", choices=("all", *PHASES), default="all", help="run all or resume a single phase")
    parser.add_argument("--jobs", type=int, default=1, help="parallel compiler jobs; default 1 for Beast/sanitizers")
    parser.add_argument("--fresh", action="store_true", help="reset CMake cache of each configured build")
    args = parser.parse_args()
    if args.jobs < 1 or args.jobs > 64:
        parser.error("--jobs must be 1..64")
    if os.geteuid() == 0:
        parser.error("run as an unprivileged user; PostgreSQL initdb refuses root")
    phases = PHASES if args.phase == "all" else (args.phase,)
    try:
        head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
        if args.phase == "all" and subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT, text=True).strip():
            raise Failed("Commit the exact code under test before the full acceptance run")
        run("source-head", ["git", "rev-parse", "HEAD"])
        run("source-diff", ["git", "diff", "--check"])
        run("source-index", ["git", "diff", "--cached", "--check"])
        for phase in phases:
            if phase in COUNTS:
                profile(args, phase)
            elif phase == "isolation":
                isolation(args)
            elif phase == "external":
                external(args)
            elif phase == "invalid":
                invalid(args)
            elif phase == "umask":
                umask_tests()
            elif phase == "stress":
                stress()
            elif phase == "final":
                for name in ("debug", "release", "asan", "tsan"):
                    # Повторный build перед тестом исключает stale executable
                    # после исправления исходников между фазами.
                    build(args, "final-" + name, BUILD / name)
                    ctest("final-" + name, BUILD / name, COUNTS[name], name)
        if args.phase == "all":
            current = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
            if current != head or subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT, text=True).strip():
                raise Failed("Source revision/tree changed during acceptance; results cannot be accepted")
        print("\n" + ("ACCEPTANCE PASSED" if args.phase == "all" else "PHASE PASSED") + ":",
              ", ".join(phases), "\nHEAD:", head, "\nLogs:", LOGS)
        return 0
    except (Failed, OSError, ET.ParseError) as e:
        print(f"\nACCEPTANCE FAILED: {e}\nLogs: {LOGS}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("\nACCEPTANCE INTERRUPTED", file=sys.stderr)
        return 130


if __name__ == "__main__":
    sys.exit(main())
