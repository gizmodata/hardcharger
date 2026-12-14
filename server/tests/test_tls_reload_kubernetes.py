"""The server's TLS certificate and key reloaded when Kubernetes rotates a mounted Secret (issue
#100). The kubelet never rewrites those files in place: it writes the new ones to a fresh
directory and atomically renames a `..data` symlink over the old one, and tls.crt and tls.key
are symlinks through `..data`. The server checks its TLS files at most every 5 s, on new
connections, and rebuilds its TLS context when one changed. No cluster needed: the tests
build the kubelet's layout in a temporary directory."""

import datetime
import hashlib
import ipaddress
import os
import pathlib
import shutil
import socket
import ssl
import sys
import time

import httpx
import pytest
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID

from conftest import TIMEOUT_SCALE, free_port

# The check interval (5 s) and a margin, as the other timed tests scale it.
RELOAD_WAIT = 20 * TIMEOUT_SCALE

# The kubelet's layout is POSIX symlinks and a rename over a directory symlink, which Windows
# doesn't do the same way; Secret volumes are rotated like this on Linux nodes.
pytestmark = pytest.mark.skipif(condition=sys.platform == "win32",
                                reason="a Kubernetes Secret volume's symlink swap is a Linux/POSIX layout")


class Pair:
    """A certificate for 127.0.0.1 and its key, as PEM."""

    def __init__(self, name: str, days: int):
        key = ec.generate_private_key(curve=ec.SECP256R1())
        now = datetime.datetime.now(tz=datetime.UTC).replace(microsecond=0)
        self.cert = (x509.CertificateBuilder()
                     .subject_name(x509.Name([x509.NameAttribute(oid=NameOID.COMMON_NAME, value=name)]))
                     .issuer_name(x509.Name([x509.NameAttribute(oid=NameOID.COMMON_NAME, value=name)]))
                     .public_key(key.public_key()).serial_number(x509.random_serial_number())
                     .not_valid_before(now - datetime.timedelta(days=1)).not_valid_after(now + datetime.timedelta(days=days))
                     .add_extension(extval=x509.SubjectAlternativeName([x509.IPAddress(ipaddress.ip_address("127.0.0.1"))]),
                                    critical=False)
                     .add_extension(extval=x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH]), critical=False)
                     .sign(private_key=key, algorithm=hashes.SHA256()))
        self.cert_pem = self.cert.public_bytes(encoding=serialization.Encoding.PEM)
        self.key_pem = key.private_bytes(encoding=serialization.Encoding.PEM, format=serialization.PrivateFormat.PKCS8,
                                         encryption_algorithm=serialization.NoEncryption())
        self.fingerprint = hashlib.sha256(self.cert.public_bytes(encoding=serialization.Encoding.DER)).hexdigest()


def same_size_as(pair: Pair, name: str, days: int) -> Pair:
    """Another pair whose certificate and key files have exactly `pair`'s sizes (an ECDSA
    signature's length varies by a byte or two): only the modification time can tell. 1 in 500
    pairs is of a rare size (505 bytes, not 509), where 200 tries missed 2 times in 3 (seen on CI):
    5,000 find one (usually at once: the loop ends at the first)."""
    for _ in range(5000):
        other = Pair(name=name, days=days)
        if len(other.cert_pem) == len(pair.cert_pem) and len(other.key_pem) == len(pair.key_pem):
            return other
    raise AssertionError("no certificate of the same size in 5000 tries")


class SecretVolume:
    """A mounted Secret as the kubelet lays it out: tls.crt -> ..data/tls.crt,
    tls.key -> ..data/tls.key, ..data -> ..<timestamp>."""

    def __init__(self, directory: pathlib.Path):
        self.directory = directory
        self.generation = 0
        self.current: pathlib.Path | None = None
        for name in ("tls.crt", "tls.key"):
            (directory / name).symlink_to(target=f"..data/{name}")

    @property
    def cert(self) -> pathlib.Path:
        return self.directory / "tls.crt"

    @property
    def key(self) -> pathlib.Path:
        return self.directory / "tls.key"

    def publish(self, cert_pem: bytes, key_pem: bytes, mtimes_ns: dict[str, int] | None = None) -> None:
        """What the kubelet does on an update: a new timestamped directory, a temporary symlink
        to it renamed over ..data in one step (the key and certificate change together), then
        the old directory removed. `mtimes_ns` gives the new files these modification times."""
        self.generation += 1
        fresh = self.directory / f"..2026_12_08_00_00_0{self.generation}.000000000"
        fresh.mkdir()
        (fresh / "tls.crt").write_bytes(cert_pem)
        (fresh / "tls.key").write_bytes(key_pem)
        for name, mtime_ns in (mtimes_ns or {}).items():
            os.utime(path=fresh / name, ns=(mtime_ns, mtime_ns))
        temporary = self.directory / "..data_tmp"
        temporary.symlink_to(target=fresh.name, target_is_directory=True)
        os.replace(src=temporary, dst=self.directory / "..data")
        if self.current is not None:
            shutil.rmtree(path=self.current)
        self.current = fresh

    def mtimes_ns(self) -> dict[str, int]:
        return {name: (self.directory / name).stat().st_mtime_ns for name in ("tls.crt", "tls.key")}  # through the links


def served(port: int) -> str:
    """The SHA-256 of the leaf certificate a new connection to the server gets."""
    context = ssl.SSLContext(protocol=ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    with socket.create_connection(address=("127.0.0.1", port), timeout=10) as raw:
        with context.wrap_socket(sock=raw) as tls:
            return hashlib.sha256(tls.getpeercert(binary_form=True)).hexdigest()


def wait_for_listener(server, port: int) -> None:
    deadline = time.monotonic() + 30 * TIMEOUT_SCALE
    while True:
        try:
            served(port=port)
            return
        except OSError:
            assert server.process.poll() is None, server.log()
            assert time.monotonic() < deadline, server.log()
            time.sleep(0.2)


def served_eventually(port: int, fingerprint: str) -> bool:
    """New connections until one is served `fingerprint`, for up to RELOAD_WAIT."""
    deadline = time.monotonic() + RELOAD_WAIT
    while time.monotonic() < deadline:
        if served(port=port) == fingerprint:
            return True
        time.sleep(0.25)
    return False


def expiry(metrics_port: int) -> float:
    text = httpx.get(url=f"http://127.0.0.1:{metrics_port}/metrics", timeout=10).text
    for line in text.splitlines():
        if line.startswith("hardcharger_tls_certificate_expiry_seconds "):
            return float(line.rsplit(" ", 1)[1])
    raise AssertionError("no hardcharger_tls_certificate_expiry_seconds in the scrape")


def start(launcher, volume: SecretVolume, metrics_port: int):
    port = free_port()
    server = launcher.start(args=["--tls-cert", str(volume.cert), "--tls-key", str(volume.key),
                                  "--enable-metrics", "--metrics-port", str(metrics_port),
                                  "--metrics-bind-address", "127.0.0.1"], port=port, expect_up=False)
    wait_for_listener(server=server, port=port)
    return server, port


def test_a_secret_rotated_by_the_kubelet_is_served_without_a_restart(launcher, tmp_path):
    volume = SecretVolume(directory=tmp_path)
    first = Pair(name="cert-a", days=30)
    volume.publish(cert_pem=first.cert_pem, key_pem=first.key_pem)
    metrics_port = free_port()
    server, port = start(launcher=launcher, volume=volume, metrics_port=metrics_port)
    assert served(port=port) == first.fingerprint
    assert expiry(metrics_port=metrics_port) == first.cert.not_valid_after_utc.timestamp()
    # A connection opened before the rotation keeps working across it.
    context = ssl.SSLContext(protocol=ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    with httpx.Client(base_url=f"https://127.0.0.1:{port}", verify=context, timeout=10) as open_before:
        assert open_before.get(url="/chargewire/v1/health").status_code == 200

        # The renewal: files of the same sizes, the kubelet's swap.
        second = same_size_as(pair=first, name="cert-b", days=90)
        volume.publish(cert_pem=second.cert_pem, key_pem=second.key_pem)
        assert served_eventually(port=port, fingerprint=second.fingerprint), server.log()
        assert expiry(metrics_port=metrics_port) == second.cert.not_valid_after_utc.timestamp()
        assert "reloaded the TLS files" in server.log(), server.log()
        assert open_before.get(url="/chargewire/v1/health").status_code == 200

        # A broken pair (this key doesn't match the certificate) keeps the last good one
        # serving, says so, and is tried again: the valid pair after it is served.
        third = same_size_as(pair=first, name="cert-c", days=120)
        volume.publish(cert_pem=third.cert_pem, key_pem=second.key_pem)
        deadline = time.monotonic() + RELOAD_WAIT
        while "failed" not in server.log() or "the last one loaded stays in force" not in server.log():
            assert served(port=port) == second.fingerprint
            assert time.monotonic() < deadline, server.log()
            time.sleep(0.25)
        assert served(port=port) == second.fingerprint
        assert expiry(metrics_port=metrics_port) == second.cert.not_valid_after_utc.timestamp()
        volume.publish(cert_pem=third.cert_pem, key_pem=third.key_pem)
        assert served_eventually(port=port, fingerprint=third.fingerprint), server.log()
        assert open_before.get(url="/chargewire/v1/health").status_code == 200


def test_a_rotation_to_files_with_the_same_size_and_time_is_still_seen(launcher, tmp_path):
    # A filesystem with coarse timestamps, or a Secret copied with its times kept, can give
    # the new files the old ones' size and modification time; the files are still others.
    volume = SecretVolume(directory=tmp_path)
    first = Pair(name="cert-a", days=30)
    volume.publish(cert_pem=first.cert_pem, key_pem=first.key_pem)
    server, port = start(launcher=launcher, volume=volume, metrics_port=free_port())
    assert served(port=port) == first.fingerprint
    second = same_size_as(pair=first, name="cert-b", days=90)
    before = volume.mtimes_ns()
    volume.publish(cert_pem=second.cert_pem, key_pem=second.key_pem, mtimes_ns=before)
    assert volume.mtimes_ns() == before
    assert (volume.cert.stat().st_size, volume.key.stat().st_size) == (len(first.cert_pem), len(first.key_pem))
    assert served_eventually(port=port, fingerprint=second.fingerprint), server.log()
