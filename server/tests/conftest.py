"""Starts Hardcharger servers for the tests.

HARDCHARGER_TEST_BINARY names the server binary (default: ../build/hardcharger-server), the
one build that ships; HARDCHARGER_TEST_CLIENT_BINARY the command-line client (default:
../build/hardcharger) and HARDCHARGER_TEST_CLIENT_TESTS_BINARY its ported C++ tests. A missing binary or a server that doesn't come up fails the run;
nothing is skipped. Every feature is on whenever its own option says so: there is no
license.
"""

import contextlib
import dataclasses
import getpass
import hashlib
import json
import os
import pathlib
import secrets
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import warnings

import httpx
import pytest

from chargewire_client import Client, mint_server_token

BUILD = pathlib.Path(__file__).resolve().parent.parent / "build"
EXE = ".exe" if sys.platform == "win32" else ""
# Absolute (a relative name is the caller's, but servers run in their own directories).
BINARY = pathlib.Path(os.environ.get("HARDCHARGER_TEST_BINARY", BUILD / f"hardcharger-server{EXE}")).resolve()
# Sanitizer builds run several times slower: HARDCHARGER_TEST_TIMEOUT_SCALE stretches the
# waits that tests size by hand (CI's TSan job sets it), never what they assert.
TIMEOUT_SCALE = float(os.environ.get("HARDCHARGER_TEST_TIMEOUT_SCALE", "1"))
# Wall-clock performance limits (the TPC-H suite's 30 s) times HARDCHARGER_TEST_PERF_SCALE.
# Only the TSan job sets it: instrumented code runs 5-15x slower, and there the workload is
# run for its races and its results; the build jobs keep 1 and are where the limits count.
PERF_SCALE = float(os.environ.get("HARDCHARGER_TEST_PERF_SCALE", "1"))
# The linux-arm64-tsan SDK instruments the optional extensions and links them into DuckDB.
# Native and ASan jobs verify signed runtime loading.
TSAN_EXTENSIONS = os.environ.get("HARDCHARGER_TEST_TSAN_EXTENSIONS") == "1"
# Permission fixtures probe Delta/Iceberg calls without loading their uninstrumented
# runtime code into TSan. Keep the same cases with real extensions in native/ASan jobs.
# httpfs is instrumented and built in under TSan; it supplies the S3 secret type.
TSAN_PERMISSION_INIT = (["--init-sql-commands", "LOAD httpfs; SET autoload_known_extensions = false;"]
                        if TSAN_EXTENSIONS else [])
# The baseline Linux x86_64 build (HARDCHARGER_CPU_TARGET=baseline, issue #62) builds these in,
# as DuckDB's downloadable ones need x86-64-v3 (server/scripts/duckdb-extensions-baseline.cmake).
# CI sets the variable on that leg; a baseline build tested without it fails
# test_builtin_extensions.py.
BASELINE_BUILD = os.environ.get("HARDCHARGER_TEST_BASELINE_BUILD") == "1"
BASELINE_BUILT_IN = ["httpfs", "ducklake", "postgres_scanner", "sqlite_scanner"] if BASELINE_BUILD else []
UNIT_TEST_BINARY = pathlib.Path(os.environ.get("HARDCHARGER_TEST_UNIT_BINARY",
                                               BUILD / f"hardcharger-unit-tests{EXE}")).resolve()
CLIENT_BINARY = pathlib.Path(os.environ.get("HARDCHARGER_TEST_CLIENT_BINARY", BUILD / f"hardcharger{EXE}")).resolve()
CLIENT_TESTS_BINARY = pathlib.Path(
    os.environ.get("HARDCHARGER_TEST_CLIENT_TESTS_BINARY", BUILD / f"hardcharger-client-tests{EXE}")).resolve()


# How the tests ask a server to stop, as `kill` does with SIGTERM: on Windows a console
# Ctrl+Break event, which reaches only a process started in its own process group
# (POPEN_FLAGS; Ctrl+C can't be sent to one). A hard kill (SIGKILL) is process.kill().
if sys.platform == "win32":
    STOP_SIGNAL = signal.CTRL_BREAK_EVENT
    POPEN_FLAGS = {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP}
else:
    STOP_SIGNAL = signal.SIGTERM
    POPEN_FLAGS = {}


# bash for the scripted tests, found on PATH (on Windows, Git's bash: CreateProcess would
# look in System32 first and find WSL's).
BASH = shutil.which("bash") or "bash"


def protected_system_file(posix: str) -> str:
    """A system file the sensitive-path guard always protects: `posix` there, the
    account database (SAM) on Windows."""
    if sys.platform == "win32":
        return f"{os.environ.get('SystemRoot', 'C:/Windows')}/System32/config/SAM"
    return posix


def home_env(home: pathlib.Path) -> dict[str, str]:
    """The environment that makes `home` a server's home directory ('~', DuckDB's
    extensions and secrets): HOME, and on Windows USERPROFILE, which DuckDB reads there."""
    env = {"HOME": str(home)}
    if sys.platform == "win32":
        env["USERPROFILE"] = str(home)
    return env


def interruptible() -> dict:
    """Popen arguments for a process the test will interrupt with interrupt(): on Windows
    a console of its own (hidden), as Ctrl+C reaches every process on a console."""
    if sys.platform != "win32":
        return {}
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = 0  # SW_HIDE
    return {"creationflags": subprocess.CREATE_NEW_CONSOLE, "startupinfo": startup}


def interrupt(process: subprocess.Popen) -> None:
    """Ctrl+C, as a user at the terminal would press it: SIGINT on POSIX. On Windows a
    helper attaches to the process's console (interruptible()) and raises Ctrl+C there."""
    if sys.platform != "win32":
        process.send_signal(signal.SIGINT)
        return
    helper = ("import ctypes, sys\n"
              "k = ctypes.windll.kernel32\n"
              "k.FreeConsole()\n"
              "if not k.AttachConsole(int(sys.argv[1])): sys.exit(1)\n"
              "k.SetConsoleCtrlHandler(None, True)\n"
              "sys.exit(0 if k.GenerateConsoleCtrlEvent(0, 0) else 2)\n")
    subprocess.run(args=[sys.executable, "-I", "-c", helper, str(process.pid)], check=True, timeout=30,
                   creationflags=subprocess.CREATE_NO_WINDOW)


# Ports for the servers the tests start. The OS's "any free port" (bind to 0) is free only
# until the socket closes, and the server binds it a moment later: another test process's
# bind to 0 can be handed the same port in between. A server started on port 0 could say
# which port it got, but only in its "ready" log line, at info level and in the log's own
# destination and format, which tests change, and 0 turns the health and metrics ports off.
# So the tests pick ports themselves, below every OS's ephemeral range (Linux starts at
# 32768, macOS at 49152), and reserve each one machine-wide before using it: an exclusive
# lock on a file named after the port, held until this process exits. Another pytest-xdist
# worker, or another run of the suite in another checkout, finds the lock taken and moves
# on; the OS drops the lock when the process ends, however it ends. Each worker starts in a
# block of its own, so they rarely contend.
_PORTS_FIRST, _PORTS_END = 20000, 32000
_PORT_LOCKS = pathlib.Path(tempfile.gettempdir()) / f"hardcharger-test-ports-{getpass.getuser()}"


def _worker_ports() -> list[int]:
    count = max(1, int(os.environ.get("PYTEST_XDIST_WORKER_COUNT", "1")))
    worker = os.environ.get("PYTEST_XDIST_WORKER", "gw0")
    index = int(worker.removeprefix("gw")) if worker.removeprefix("gw").isdigit() else 0
    size = (_PORTS_END - _PORTS_FIRST) // count
    first = _PORTS_FIRST + (index % count) * size
    # This worker's block first, then the rest of the range.
    return [*range(first, _PORTS_END), *range(_PORTS_FIRST, first)]


_PORTS = _worker_ports()
_next_port = 0
_held: dict[int, int] = {}  # port -> the descriptor holding its lock (kept open: the lock lasts)


def _reserve(port: int) -> bool:
    """Takes this machine's lock on `port` for the life of this process; False when another
    process holds it."""
    _PORT_LOCKS.mkdir(parents=True, exist_ok=True)
    fd = os.open(_PORT_LOCKS / f"{port}.lock", os.O_RDWR | os.O_CREAT, 0o600)
    try:
        if sys.platform == "win32":
            import msvcrt
            msvcrt.locking(fd, msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(fd)
        return False
    _held[port] = fd
    return True


def free_port() -> int:
    """A port no other test process on this machine hands out, that nothing has bound
    right now."""
    global _next_port
    while _next_port < len(_PORTS):
        port = _PORTS[_next_port]
        _next_port += 1
        if not _reserve(port):
            continue  # another worker or run has it
        with socket.socket(family=socket.AF_INET, type=socket.SOCK_STREAM) as sock:
            try:
                sock.bind(("127.0.0.1", port))
            except OSError:
                continue  # in use by something else (or lingering): try the next one
        return port
    pytest.fail(reason=f"no free port left in {_PORTS_FIRST}-{_PORTS_END - 1}")


def _test_home() -> pathlib.Path:
    """A HOME of the run's own for every server, so none of them sees this machine's
    ~/.duckdb persistent secrets (a server loads every one of them at startup). Only the
    extension cache is shared, so extensions download once."""
    global _HOME
    if _HOME is None:
        _HOME = pathlib.Path(tempfile.mkdtemp(prefix="hardcharger-test-home-"))
        real = pathlib.Path.home() / ".duckdb" / "extensions"
        real.mkdir(parents=True, exist_ok=True)
        (_HOME / ".duckdb").mkdir()
        if sys.platform == "win32":
            import _winapi
            _winapi.CreateJunction(str(real), str(_HOME / ".duckdb" / "extensions"))  # no privilege needed
        else:
            (_HOME / ".duckdb" / "extensions").symlink_to(real)
    return _HOME


_HOME = None


@contextlib.contextmanager
def installing(extension: str):
    """Holds this machine's lock on installing `extension` while the block starts a server that
    INSTALLs it (in its init SQL), so one process at a time does: the next one finds the
    extension in the cache and its INSTALL does nothing.

    Every test server shares one extension cache (_test_home), so that an extension downloads
    once. Two servers that install the same extension at the same moment both download it and
    each renames its copy into place; the first also loads it, and Windows refuses to replace a
    file that is in use: the second server's init SQL fails ("Could not move file ...
    spatial.duckdb_extension ...: Access is denied") and it exits. Two pytest-xdist workers did
    exactly that on Windows CI, twice in a row, once test_geoarrow.py and
    test_client_cli_geometry.py happened to start together on a cold cache (2026-11-13). The
    lock is the port locks' kind: a file lock the OS drops when its holder ends, however it
    ends. Waiting for it is bounded by the longest a server may take to start, and a wait is
    reported as a warning, so a run's log says when two installers met."""
    _PORT_LOCKS.mkdir(parents=True, exist_ok=True)
    fd = os.open(_PORT_LOCKS / f"install-{extension}.lock", os.O_RDWR | os.O_CREAT, 0o600)
    asked = time.monotonic()
    deadline = asked + 300 * TIMEOUT_SCALE
    waited = False
    try:
        while True:
            try:
                if sys.platform == "win32":
                    import msvcrt
                    msvcrt.locking(fd, msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except OSError:
                if time.monotonic() > deadline:
                    pytest.fail(reason=f"another process has been installing {extension} for too long")
                waited = True
                time.sleep(0.1)
        if waited:
            # In the run's warnings summary, so its log shows when the lock had work to do.
            warnings.warn(message=f"waited {time.monotonic() - asked:.1f} s for another test process "
                                  f"installing the {extension} extension", category=UserWarning, stacklevel=3)
        yield
    finally:
        os.close(fd)  # closing the file drops the lock


# The login guard and the password policy at their defaults would trip over the suite itself:
# every test signs in from 127.0.0.1, many send wrong passwords on purpose to shared servers,
# and test users have short passwords. So test servers get rules that never fire (the guard
# still counts and records), unless a test sets its own (test_login_guard.py does).
LENIENT_SIGN_IN = {
    "HARDCHARGER_LOGIN_LOCKOUT_THRESHOLD": "0",
    "HARDCHARGER_LOGIN_BACKOFF_MAX_SECONDS": "0",
    "HARDCHARGER_PASSWORD_MIN_LENGTH": "1",
}


def clean_environment() -> dict[str, str]:
    # A value this shell exports (for a real server) must never reach a test server.
    env = {k: v for k, v in os.environ.items() if not k.startswith("HARDCHARGER_")}
    env["HOME"] = str(_test_home())
    if sys.platform == "win32":
        env["USERPROFILE"] = str(_test_home())  # DuckDB's (and the server's) home there
    return env


@dataclasses.dataclass
class Running:
    base_url: str
    username: str
    password: str
    secret_key: str
    process: subprocess.Popen
    log_path: pathlib.Path
    port: int

    def log(self) -> str:
        return self.log_path.read_text(errors="replace")

    def log_records(self) -> list[dict]:
        """The JSON log lines (servers started with log_format json)."""
        records = []
        for line in self.log().splitlines():
            line = line.strip()
            if line.startswith("{"):
                try:
                    records.append(json.loads(line))
                except json.JSONDecodeError:
                    pass
        return records

    def token(self, username: str | None = None, password: str | None = None) -> str:
        response = httpx.post(url=f"{self.base_url}/chargewire/v1/auth/token",
                              json={"grant_type": "password",
                                    "username": self.username if username is None else username,
                                    "password": self.password if password is None else password},
                              timeout=120)  # as the clients' (httpx's 5 s is short for sanitizer builds)
        assert response.status_code == 200, response.text
        return response.json()["access_token"]

    def session(self, token: str) -> str:
        response = httpx.post(url=f"{self.base_url}/chargewire/v1/sessions",
                              headers={"Authorization": f"Bearer {token}"}, json={}, timeout=120)
        assert response.status_code == 201, response.text
        return response.json()["session_id"]

    def run(self, token: str, session_id: str, sql: str) -> httpx.Response:
        return httpx.post(url=f"{self.base_url}/chargewire/v1/sessions/{session_id}/statements",
                          headers={"Authorization": f"Bearer {token}"}, json={"sql": sql},
                          timeout=60)

    # ---- Clients ----

    def client(self, token: str | None = None) -> Client:
        """A client for `token` (default: the admin, signed in with the password)."""
        return Client(base_url=self.base_url, token=self.token() if token is None else token)

    def admin(self):
        """A session of the admin."""
        return self.client().new_session()

    def as_role(self, role: str, subject: str = "tester", **claims):
        """A session of a principal with `role`, from a token in the server's own format."""
        token = mint_server_token(secret_key=self.secret_key, subject=subject, role=role, **claims)
        return self.client(token=token).new_session()

    def stop(self) -> None:
        if self.process.poll() is None:
            self.process.send_signal(STOP_SIGNAL)
            self.process.send_signal(STOP_SIGNAL)
            try:
                self.process.wait(timeout=20)
            except subprocess.TimeoutExpired:
                self.process.kill()


class Launcher:
    def __init__(self, tmp_path: pathlib.Path):
        self.tmp_path = tmp_path
        self.started: list[Running] = []

    def start(self, args: list[str] | None = None, env: dict[str, str] | None = None,
              password: str | None = None, expect_up: bool = True, username: str = "admin",
              secret_key: str | None = None, binary: pathlib.Path | None = None, wait_for: str = "/chargewire",
              startup_seconds: float = 30, port: int | None = None, stdin=None) -> Running:
        """Starts a server (the administrator `username` with `password`, by default a
        random one) on a free port, or `port`. `stdin` is Popen's (a pipe for a server that
        stops when it closes)."""
        binary = binary or BINARY
        env = dict(env or {})
        if not binary.exists():
            pytest.fail(reason=f"{binary} is missing: build the server first")
        port = port or free_port()
        password = password or secrets.token_urlsafe(nbytes=12) + ":p@ss"
        given = env.get("HARDCHARGER_SECRET_KEY")
        secret_key = secret_key or given or secrets.token_hex(nbytes=32)
        if given is None:
            env["HARDCHARGER_SECRET_KEY"] = secret_key
        log_path = self.tmp_path / f"server-{port}.log"
        process = subprocess.Popen(
            args=[str(binary), "--host", "127.0.0.1", "--port", str(port), *(args or [])],
            env={**clean_environment(), **LENIENT_SIGN_IN, "HARDCHARGER_ADMIN_PASSWORD": password,
                 "HARDCHARGER_ADMIN_USERNAME": username, **env},
            stdin=stdin, stdout=subprocess.DEVNULL, stderr=log_path.open("w"), cwd=self.tmp_path, **POPEN_FLAGS)
        running = Running(base_url=f"http://127.0.0.1:{port}", username=username, password=password,
                          secret_key=secret_key, process=process, log_path=log_path, port=port)
        self.started.append(running)
        _RECENT_SERVERS.append(running)
        del _RECENT_SERVERS[:-8]
        if expect_up:
            # A sanitizer build starts several times slower (a DuckLake attach under TSan took 30 s).
            deadline = time.monotonic() + startup_seconds * TIMEOUT_SCALE
            while time.monotonic() < deadline:
                if process.poll() is not None:
                    pytest.fail(reason=f"server exited: {running.log()}")
                try:
                    if httpx.get(url=f"{running.base_url}{wait_for}", timeout=1).status_code == 200:
                        # The ready line is an info record on stderr: a log in a file, or a level
                        # above info, has none to wait for.
                        argv = list(args or [])
                        level = env.get("HARDCHARGER_LOG_LEVEL", "")
                        if "--log-level" in argv and argv.index("--log-level") + 1 < len(argv):
                            level = argv[argv.index("--log-level") + 1]
                        level = next((a.split("=", 1)[1] for a in argv if a.startswith("--log-level=")), level)
                        logs_elsewhere = ("HARDCHARGER_LOG_FILE" in env or "--log-file" in argv
                                          or level.lower() in ("warning", "warn", "error"))
                        self._confirm_ours(running=running, deadline=deadline, logs_elsewhere=logs_elsewhere)
                        return running
                except httpx.HTTPError:
                    time.sleep(0.1)
            pytest.fail(reason=f"server did not come up: {running.log()}")
        return running

    @staticmethod
    def _confirm_ours(running: "Running", deadline: float, logs_elsewhere: bool) -> None:
        """The answer came from this server, not from another process on the port: on macOS a
        listener on another address can hold the same port, and a server that then failed to
        bind exits while the other one answers its tests (and drops their connections when its
        owner stops it). This server logs that it is ready on its port; until then it is still
        starting (slowly, under a sanitizer) or it has exited, which says the answer wasn't its.
        A server whose log goes to a file can only be checked for still running."""
        port = f":{running.port}"
        if logs_elsewhere:
            time.sleep(0.5)
            if running.process.poll() is not None:
                pytest.fail(reason=f"port {running.port} answered, but this server exited: {running.log()}")
            return
        while time.monotonic() < deadline:
            log = running.log_path.read_text(errors="replace") if running.log_path.exists() else ""
            if any("is ready" in line and port in line for line in log.splitlines()):
                return
            if running.process.poll() is not None:
                pytest.fail(reason=f"port {running.port} answered, but by another process: this server "
                                   f"exited: {running.log()}")
            time.sleep(0.05)
        pytest.fail(reason=f"port {running.port} answered, but this server never said it was ready there: "
                           f"{running.log()}")

    @staticmethod
    def wait_healthy(running: "Running", timeout: float = 10) -> None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if httpx.get(url=f"{running.base_url}/chargewire/v1/health", timeout=2).status_code == 200:
                return
            time.sleep(0.05)
        pytest.fail(reason=f"server never became healthy: {running.log()}")

    def stop_all(self) -> None:
        for running in self.started:
            running.stop()


@pytest.fixture
def launcher(tmp_path):
    launch = Launcher(tmp_path=tmp_path)
    yield launch
    launch.stop_all()


def run_unit_tests(gtest_filter: str, env: dict[str, str] | None = None) -> dict[str, bool]:
    """Runs the C++ unit tests matching `gtest_filter` (with `env` added to a clean
    environment: the run's own HOME, so DuckDB sees none of this machine's secrets);
    returns pass/fail by test name. Fails (never skips) when the binary is missing or no
    test matched; a skipped test counts as failed."""
    if not UNIT_TEST_BINARY.exists():
        pytest.fail(reason=f"{UNIT_TEST_BINARY} is missing: build the server first")
    out = subprocess.run(args=[str(UNIT_TEST_BINARY), f"--gtest_filter={gtest_filter}", "--gtest_brief=0"],
                         capture_output=True, text=True, timeout=300, env={**clean_environment(), **(env or {})})
    results = {}
    for line in out.stdout.splitlines():
        for marker, passed in (("[       OK ] ", True), ("[  FAILED  ] ", False), ("[  SKIPPED ] ", False)):
            if line.startswith(marker) and "(" in line:
                results[line[len(marker):].split(" (")[0]] = passed
    assert results, f"no unit test matched {gtest_filter}:\n{out.stdout}\n{out.stderr}"
    if not all(results.values()):
        # Pytest includes fixture output on failure: keep the C++ assertion or setup
        # exception, rather than reporting only a dictionary of failed test names.
        print(out.stdout + out.stderr)
    assert out.returncode == 0 or not all(results.values()), out.stdout + out.stderr
    return results


def run_client_tests(gtest_filter: str, env: dict[str, str] | None = None, timeout: float = 600) -> dict[str, bool]:
    """Runs the client's ported C++ tests matching `gtest_filter` (with `env` added to a
    clean environment); returns pass/fail by test name. Fails (never skips) when the
    binary is missing or no test matched."""
    if not CLIENT_TESTS_BINARY.exists():
        pytest.fail(reason=f"{CLIENT_TESTS_BINARY} is missing: build the server first")
    out = subprocess.run(args=[str(CLIENT_TESTS_BINARY), f"--gtest_filter={gtest_filter}", "--gtest_brief=0"],
                         capture_output=True, text=True, timeout=timeout, env={**clean_environment(), **(env or {})})
    results = {}
    for line in out.stdout.splitlines():
        for marker, passed in (("[       OK ] ", True), ("[  FAILED  ] ", False)):
            if line.startswith(marker) and "(" in line:
                results[line[len(marker):].split(" (")[0]] = passed
    assert results, f"no client test matched {gtest_filter}:\n{out.stdout}\n{out.stderr}"
    if not all(results.values()):
        print(out.stdout[-20000:], out.stderr[-5000:])
    assert out.returncode == 0 or not all(results.values()), out.stdout + out.stderr
    return results


def gtest_cases(source: pathlib.Path) -> list[str]:
    """The Suite.Name of every TEST/TEST_F in a C++ test file, in order; a case written once
    per platform (#ifdef _WIN32 ... #else) counts once."""
    import re
    return list(dict.fromkeys(
        f"{suite}.{name}" for suite, name in
        re.findall(pattern=r"^TEST(?:_F)?\((\w+),\s*(\w+)\)", string=source.read_text(), flags=re.M)))


@pytest.fixture(scope="module")
def module_launcher(tmp_path_factory):
    """A launcher whose servers live for the whole test module."""
    launch = Launcher(tmp_path=tmp_path_factory.mktemp("module"))
    yield launch
    launch.stop_all()


def problem(response: httpx.Response, status: int, code: str) -> dict:
    """Asserts `response` is the problem document with `status` and `code`."""
    assert response.status_code == status, response.text
    body = response.json()
    assert body["code"] == code, body
    return body


@pytest.fixture(scope="session")
def store():
    """The stores the access-control tests keep their grants in: PostgreSQL databases, or
    DuckDB files with HARDCHARGER_TEST_RBAC_STORE=duckdb (rbac.py)."""
    from rbac import STORE_KIND, Store
    databases = Store(kind=STORE_KIND)
    yield databases
    databases.drop_all()


@pytest.fixture(scope="session")
def pg_store():
    """PostgreSQL databases, whatever HARDCHARGER_TEST_RBAC_STORE says: for several replicas
    on one store, and for tests that look into the store or attach PostgreSQL."""
    from rbac import Store
    databases = Store(kind="postgres")
    yield databases
    databases.drop_all()


# The servers this worker started most recently, so a failure report can show what they logged
# (pytest deletes all but its last three runs' directories, and agents' runs rotate them fast).
_RECENT_SERVERS: list = []


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_makereport(item, call):
    outcome = yield
    report = outcome.get_result()
    if not report.failed or report.when not in ("setup", "call"):
        return
    for running in _RECENT_SERVERS[-4:]:
        try:
            tail = running.log_path.read_text(errors="replace").splitlines()[-30:]
        except OSError:
            continue
        state = "running" if running.process.poll() is None else f"exited {running.process.returncode}"
        report.sections.append((f"server :{running.port} ({state}), last {len(tail)} log lines", "\n".join(tail)))


# Timings a test records for the log (record_property("timing: <what>", seconds)): printed at
# the end of every run, passed tests included, so CI shows the margin under a bound, not only
# that it held.
def pytest_terminal_summary(terminalreporter):
    lines = []
    for reports in terminalreporter.stats.values():
        for report in reports:
            if getattr(report, "when", None) != "call":
                continue
            for name, value in getattr(report, "user_properties", ()):
                if str(name).startswith("timing: "):
                    lines.append(f"{report.nodeid}: {name[len('timing: '):]} {value}")
    if lines:
        terminalreporter.write_sep("-", "recorded timings")
        for line in sorted(lines):
            terminalreporter.write_line(line)


def tsan_shard(filename: str) -> int:
    """Assign whole modules independently of collection order and the other files present."""
    # The December 11 release spent 8 vs 45 minutes in serial tests, plus 18 minutes
    # of Chargewire conformance on shard 1. Give shard 1 the plan exchange suite
    # (~9 minutes) and leave the long TPC suites on shard 2. Keep the other files
    # stable across additions, including calls from the repository root.
    name = pathlib.PurePath(filename).name
    if name == "test_cluster_plan_exchange.py":
        return 1
    if name in {"test_cluster_tpcds.py", "test_cluster_tpch.py"}:
        return 2
    digest = hashlib.sha256()
    digest.update(name.encode(encoding="utf-8"))
    return 1 + digest.digest()[0] % 2


def pytest_collection_modifyitems(config, items):
    # Real Ranger Admin tests need the compose file's "ranger" profile, which nothing starts
    # by default: run them only when the -m expression asks for them by name.
    if "ranger_admin" not in (config.option.markexpr or ""):
        kept = [item for item in items if item.get_closest_marker("ranger_admin") is None]
        if len(kept) != len(items):
            config.hook.pytest_deselected(items=[item for item in items if item not in kept])
            items[:] = kept
    # The tests that run on whichever store `store` hands out: CI runs them once more on
    # the DuckDB store (-m rbac_store, HARDCHARGER_TEST_RBAC_STORE=duckdb).
    for item in items:
        if "store" in getattr(item, "fixturenames", ()):
            item.add_marker(pytest.mark.rbac_store)
    # HARDCHARGER_TEST_SHARD=k/n: whole files, with a measured split for the two TSan
    # runners. Other counts and local runs keep the existing round-robin assignment.
    shard = os.environ.get("HARDCHARGER_TEST_SHARD", "")
    if shard:
        index, count = (int(part) for part in shard.split("/"))
        if not 1 <= index <= count:
            raise pytest.UsageError(f"HARDCHARGER_TEST_SHARD={shard}: expected k/n with 1 <= k <= n")
        files = sorted({item.nodeid.split("::", 1)[0] for item in items})
        if TSAN_EXTENSIONS and count == 2:
            mine = {name for name in files if tsan_shard(filename=name) == index}
        else:
            mine = {name for at, name in enumerate(iterable=files) if at % count == index - 1}
        kept = [item for item in items if item.nodeid.split("::", 1)[0] in mine]
        config.hook.pytest_deselected(items=[item for item in items if item.nodeid.split("::", 1)[0] not in mine])
        items[:] = kept
