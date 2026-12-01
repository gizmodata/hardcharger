"""Build downloads retry with exponential backoff, up to a limit (issue #97).

server/cmake/RetryDownload.cmake (the server's FetchContent archives) and
server/scripts/download.sh (the dependency scripts) against a local HTTP server that fails
the first N requests for a path (GitHub's release assets answer "618 jwt:expired" for a few
seconds), always fails, or serves a file whose hash isn't the pinned one.
"""

import hashlib
import http.server
import io
import pathlib
import subprocess
import tarfile
import threading
import time

import pytest

from conftest import BASH

SERVER = pathlib.Path(__file__).resolve().parents[1]
HELPER = (SERVER / "cmake" / "RetryDownload.cmake").as_posix()
SHELL_HELPER = (SERVER / "scripts" / "download.sh").as_posix()
PAYLOAD = b"the pinned archive\n" * 100
PAYLOAD_SHA256 = hashlib.sha256(PAYLOAD).hexdigest()
WRONG_SHA256 = "0" * 64


def tarball() -> bytes:
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w:gz") as archive:
        info = tarfile.TarInfo(name="dep-1.0/hello.txt")
        info.size = len(PAYLOAD)
        archive.addfile(tarinfo=info, fileobj=io.BytesIO(PAYLOAD))
    return data.getvalue()


TARBALL = tarball()


class Flaky(http.server.ThreadingHTTPServer):
    """GET /fail/<n>/<status>/<name>: <status> for the first <n> requests of that path, then
    the file (/fail/always/<status>/<name>: never the file). <name> ending .tar.gz: TARBALL."""

    def __init__(self):
        super().__init__(server_address=("127.0.0.1", 0), RequestHandlerClass=Handler)
        self.requests: dict[str, int] = {}
        self.lock = threading.Lock()

    def url(self, path: str) -> str:
        return f"http://127.0.0.1:{self.server_address[1]}{path}"


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        with self.server.lock:
            count = self.server.requests.get(self.path, 0) + 1
            self.server.requests[self.path] = count
        _, kind, failures, status, name = self.path.split("/", 4)
        assert kind == "fail"
        if failures == "always" or count <= int(failures):
            self.send_response(code=int(status), message="jwt:expired" if status == "618" else None)
            self.send_header(keyword="Content-Length", value="0")
            self.end_headers()
            return
        body = TARBALL if name.endswith(".tar.gz") else PAYLOAD
        self.send_response(code=200)
        self.send_header(keyword="Content-Length", value=str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


@pytest.fixture
def server():
    httpd = Flaky()
    thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    thread.start()
    yield httpd
    httpd.shutdown()
    httpd.server_close()


def unwrapped(result):
    # CMake wraps long messages over lines: compare with whitespace runs as one space.
    result.stdout = " ".join(result.stdout.split())
    result.stderr = " ".join(result.stderr.split())
    return result


def cmake_download(tmp_path, url, sha256="", **settings):
    target = tmp_path / "out" / "file.bin"
    script = tmp_path / "download.cmake"
    hash_argument = f' SHA256 "{sha256}"' if sha256 else ""
    script.write_text(f'include("{HELPER}")\n'
                      f'hardcharger_download(URL "{url}" FILE "{target.as_posix()}"{hash_argument})\n')
    definitions = [f"-DHARDCHARGER_DOWNLOAD_{key.upper()}={value}" for key, value in settings.items()]
    started = time.monotonic()
    result = subprocess.run(args=["cmake", *definitions, "-P", script.as_posix()],
                            capture_output=True, text=True, timeout=120)
    return unwrapped(result), target, time.monotonic() - started


def shell_download(tmp_path, url, sha256="", **settings):
    target = tmp_path / "out" / "file.bin"
    target.parent.mkdir(parents=True, exist_ok=True)
    env_settings = " ".join(f"HARDCHARGER_DOWNLOAD_{key.upper()}={value}" for key, value in settings.items())
    command = (f'set -eo pipefail; source "{SHELL_HELPER}"; '
               f'{env_settings} hardcharger_download "{url}" "{target.as_posix()}" "{sha256}"')
    started = time.monotonic()
    result = subprocess.run(args=[BASH, "-c", command], capture_output=True, text=True, timeout=120)
    return unwrapped(result), target, time.monotonic() - started


DOWNLOADERS = [pytest.param(cmake_download, id="cmake"), pytest.param(shell_download, id="shell")]


@pytest.mark.parametrize("download", DOWNLOADERS)
def test_transient_failures_are_retried_with_growing_waits(download, server, tmp_path):
    path = "/fail/2/618/zlib-1.4.tar"
    result, target, elapsed = download(tmp_path, server.url(path), PAYLOAD_SHA256, first_wait=1)
    assert result.returncode == 0, result.stdout + result.stderr
    assert target.read_bytes() == PAYLOAD
    assert server.requests[path] == 3
    log = result.stdout + result.stderr
    assert "(attempt 1 of 5)" in log and "(attempt 2 of 5)" in log
    assert server.url(path) in log
    assert "in 1 s" in log and "in 2 s" in log  # waits of 1, then 2 seconds
    assert elapsed >= 3
    assert not target.with_name(target.name + ".part").exists()


@pytest.mark.parametrize("download", DOWNLOADERS)
def test_a_download_that_keeps_failing_stops_after_the_attempt_limit(download, server, tmp_path):
    path = "/fail/always/503/dep.tar"
    result, target, _ = download(tmp_path, server.url(path), PAYLOAD_SHA256, attempts=3, first_wait=1)
    assert result.returncode != 0
    assert server.requests[path] == 3
    assert "(attempt 3 of 3)" in result.stderr
    assert "after 3 attempt(s)" in result.stderr or "3 attempt(s)" in result.stderr
    if download is cmake_download:
        assert "Could not download" in result.stderr and "503" in result.stderr
    assert not target.exists()


@pytest.mark.parametrize("download", DOWNLOADERS)
def test_a_download_stops_at_the_time_limit(download, server, tmp_path):
    # Waits of 1, 2, 4, 8 s would need 15 s; within 3 s there is time for the 1 s wait only
    # (after it, the 2 s wait would end at the limit).
    path = "/fail/always/618/dep.tar"
    result, _, elapsed = download(tmp_path, server.url(path), attempts=5, first_wait=1, max_seconds=3)
    assert result.returncode != 0
    assert server.requests[path] == 2, result.stderr
    assert elapsed < 10


@pytest.mark.parametrize("download", DOWNLOADERS)
def test_a_hash_mismatch_fails_at_once(download, server, tmp_path):
    path = "/fail/0/618/dep.tar"
    result, target, _ = download(tmp_path, server.url(path), WRONG_SHA256)
    assert result.returncode != 0
    assert server.requests[path] == 1  # not retried
    assert "SHA256 mismatch" in result.stderr and "ot retried" in result.stderr
    assert not target.exists()


@pytest.mark.parametrize("download", DOWNLOADERS)
def test_only_https_urls(download, tmp_path):
    result, _, _ = download(tmp_path, "http://example.invalid/archive.tar.gz")
    assert result.returncode != 0
    assert "not an https URL" in result.stderr


def test_shell_retry_runs_a_command_until_it_succeeds(tmp_path):
    counter = tmp_path / "count"
    command = (f'set -eo pipefail; source "{SHELL_HELPER}"; '
               f'flaky() {{ n=$(cat "{counter.as_posix()}" 2>/dev/null || echo 0); n=$((n + 1)); '
               f'echo "$n" > "{counter.as_posix()}"; [ "$n" -ge 3 ]; }}; '
               'HARDCHARGER_DOWNLOAD_FIRST_WAIT=1 hardcharger_retry flaky; echo done')
    result = subprocess.run(args=[BASH, "-c", command], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "done"
    assert counter.read_text().strip() == "3"
    assert "(attempt 2 of 5)" in result.stderr


def test_fetchcontent_gets_the_retried_download(server, tmp_path):
    # The server's own path: hardcharger_fetchcontent_declare with URL_HASH, default waits.
    path = "/fail/1/618/dep-1.0.tar.gz"
    project = tmp_path / "project"
    project.mkdir()
    (project / "CMakeLists.txt").write_text(f"""cmake_minimum_required(VERSION 3.28)
project(retry_fetch NONE)
include(FetchContent)
include("{HELPER}")
hardcharger_fetchcontent_declare(
  dep
  URL {server.url(path)}
  URL_HASH SHA256={hashlib.sha256(TARBALL).hexdigest()}
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(dep)
file(READ "${{dep_SOURCE_DIR}}/hello.txt" content)
message(STATUS "fetched ${{content}}")
""")
    started = time.monotonic()
    result = unwrapped(subprocess.run(args=["cmake", "-S", project.as_posix(), "-B", (tmp_path / "build").as_posix()],
                                      capture_output=True, text=True, timeout=120))
    assert result.returncode == 0, result.stdout + result.stderr
    assert "the pinned archive" in result.stdout
    assert server.requests[path] == 2
    assert "Retrying" in result.stderr and "in 2 s" in result.stderr  # the default first wait
    assert time.monotonic() - started >= 2
    assert (tmp_path / "build" / "_downloads" / "dep-dep-1.0.tar.gz").read_bytes() == TARBALL
    # A reconfigure uses the downloaded file: no new request.
    again = subprocess.run(args=["cmake", "-S", project.as_posix(), "-B", (tmp_path / "build").as_posix()],
                           capture_output=True, text=True, timeout=120)
    assert again.returncode == 0, again.stdout + again.stderr
    assert server.requests[path] == 2


@pytest.mark.parametrize("download", DOWNLOADERS)
def test_a_complete_earlier_download_is_reused(download, server, tmp_path):
    path = "/fail/0/618/dep.tar"
    first, target, _ = download(tmp_path, server.url(path), PAYLOAD_SHA256)
    assert first.returncode == 0, first.stderr
    again, _, _ = download(tmp_path, server.url(path), PAYLOAD_SHA256)
    assert again.returncode == 0, again.stderr
    assert server.requests[path] == 1
    assert target.read_bytes() == PAYLOAD
