"""Opening the access-control store at startup is retried while the store can't be reached
yet (issue #102): PostgreSQL still starting, a failover, a refused connection. The server
waits 0.5 s, 1 s, 2 s ... between attempts for up to rbac_store_startup_timeout_seconds,
logging each, then exits with the last error. Errors a retry can't fix (a wrong password)
end startup at once. Statements are not retried: that is rbac_store_timeout_seconds."""

import socket
import sys
import threading
import time
import urllib.parse

import pytest

from conftest import TIMEOUT_SCALE, free_port
from rbac import rbac_env, start_rbac_server

RETRYING = "the access control store can't be reached yet; trying again"
# Windows retries a refused connect inside connect() itself (2 to 4.5 s an attempt), so fewer
# attempts fit, and an attempt begun while nothing listens can connect once something does.
WINDOWS = sys.platform == "win32"


class LateProxy:
    """A TCP port that refuses connections (nothing listens) until open() is called, then
    forwards each connection to `target` (the test PostgreSQL)."""

    def __init__(self, target: tuple[str, int]):
        self.target = target
        self.port = free_port()
        self.listener: socket.socket | None = None
        self.connections = 0
        self.sockets: list[socket.socket] = []
        self.closed = threading.Event()

    def open(self) -> None:
        self.listener = socket.create_server(address=("127.0.0.1", self.port))
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self) -> None:
        while not self.closed.is_set():
            try:
                client, _ = self.listener.accept()
            except OSError:
                return
            if self.closed.is_set():
                client.close()
                return
            self.connections += 1
            upstream = socket.create_connection(address=self.target)
            self.sockets += [client, upstream]
            for source, sink in ((client, upstream), (upstream, client)):
                threading.Thread(target=self._pump, args=(source, sink), daemon=True).start()

    @staticmethod
    def _pump(source: socket.socket, sink: socket.socket) -> None:
        try:
            while data := source.recv(65536):
                sink.sendall(data)
        except OSError:
            pass
        finally:
            for end in (source, sink):
                try:
                    end.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass

    def cut(self) -> None:
        """Stops answering: no new connections, and the open ones are dropped."""
        self.close()
        for end in self.sockets:
            try:
                end.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def close(self) -> None:
        self.closed.set()
        if self.listener is not None:
            # On Linux, close() alone leaves a thread blocked in accept() listening and accepting;
            # shutdown() wakes it (macOS wakes it either way).
            try:
                self.listener.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            self.listener.close()


def through(uri: str, port: int) -> str:
    parts = urllib.parse.urlsplit(uri)
    return urllib.parse.urlunsplit(parts._replace(netloc=f"{parts.username}:{parts.password}@127.0.0.1:{port}"))


def test_a_store_that_comes_up_late_is_waited_for(launcher, pg_store):
    uri = pg_store.new_database()
    parts = urllib.parse.urlsplit(uri)
    proxy = LateProxy(target=(parts.hostname, parts.port))
    try:
        late = 3 * TIMEOUT_SCALE
        threading.Timer(interval=late, function=proxy.open).start()
        started = time.monotonic()
        server = start_rbac_server(launcher=launcher, store_uri=through(uri=uri, port=proxy.port),
                                   env={"HARDCHARGER_RBAC_STORE_STARTUP_TIMEOUT_SECONDS": str(int(60 * TIMEOUT_SCALE))})
        assert time.monotonic() - started >= late
        assert proxy.connections > 0
        log = server.log()
        if not WINDOWS:
            assert log.count(RETRYING) >= 2, log  # 0.5 s, 1 s, ... while nothing listens
            assert "the access control store answered; startup goes on" in log, log
            assert "attempt=1" in log and "retry_in_seconds=0.50" in log, log
        # And it serves: the store is the one the server uses.
        assert server.admin().run(sql="SELECT 1 AS one").to_pylist() == [{"one": 1}]
    finally:
        proxy.close()


def test_a_store_that_never_comes_up_fails_at_the_limit(launcher):
    # The limit counts from the server's start, and each attempt takes its time too (0.5 to
    # 0.7 s on CI's loaded 2-CPU runners, where 3 s fit only two retries): 5 s fits the three
    # waits below whatever the runner.
    limit = 15 if WINDOWS else 5  # a refused attempt alone takes 4.5 to 5.5 s on Windows
    uri = "postgresql://hardcharger:never-logged-pw@127.0.0.1:1/nowhere"
    started = time.monotonic()
    running = launcher.start(env=rbac_env(store_uri=uri, HARDCHARGER_RBAC_STORE_STARTUP_TIMEOUT_SECONDS=str(limit)),
                             expect_up=False)
    assert running.process.wait(timeout=60 * TIMEOUT_SCALE) == 1
    took = time.monotonic() - started
    log = running.log()
    assert took >= limit, (took, log)
    assert log.count(RETRYING) >= (1 if WINDOWS else 3), log  # 0.5 + 1 + 1.5 (the last cut to the limit); Windows: 2+ attempts
    assert "could not connect to the PostgreSQL store" in log, log
    assert "rbac_store_startup_timeout_seconds" in log and "attempts in" in log, log
    assert "never-logged-pw" not in log, log


def test_a_wrong_password_fails_on_the_first_attempt(launcher, pg_store):
    parts = urllib.parse.urlsplit(pg_store.new_database())
    wrong = urllib.parse.urlunsplit(parts._replace(netloc=f"{parts.username}:not-the-password@{parts.hostname}:{parts.port}"))
    started = time.monotonic()
    running = launcher.start(env=rbac_env(store_uri=wrong, HARDCHARGER_RBAC_STORE_STARTUP_TIMEOUT_SECONDS="600"),
                             expect_up=False)
    assert running.process.wait(timeout=60 * TIMEOUT_SCALE) == 1
    log = running.log()
    assert "password authentication failed" in log, log
    assert RETRYING not in log, log
    assert time.monotonic() - started < 60 * TIMEOUT_SCALE


@pytest.mark.parametrize("value", ["-1", "3601"])
def test_the_limit_is_checked(launcher, value):
    running = launcher.start(env=rbac_env(store_uri="postgresql://x@127.0.0.1:1/x",
                                          HARDCHARGER_RBAC_STORE_STARTUP_TIMEOUT_SECONDS=value), expect_up=False)
    assert running.process.wait(timeout=60) != 0
    assert "rbac_store_startup_timeout_seconds must be from 0 to 3600" in running.log()
