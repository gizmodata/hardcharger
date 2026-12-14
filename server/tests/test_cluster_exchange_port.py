"""The exchange port (exchange_net.hpp) as a door: who gets through it and what it costs to knock.

With node certificates: the cluster's CRL (cluster_crl_file) holds on the exchange port as on the cluster port, for
new connections and, once it changes, for open ones; a renewed node certificate is served without a restart; a
connection that never completes its TLS handshake holds no thread, and only so many are let in at once. With
cluster_insecure_peers: the key proof of one node can't be passed on to another as a third party's own."""

import datetime
import socket
import ssl
import struct
import subprocess
import sys
import time
import uuid
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization

from conftest import free_port
from test_cluster import alive_names, eventually, pki, start_node, two_nodes  # noqa: F401
from test_cluster_exchange_net import run

NODE_TIMEOUT = 2


def write_crl(pki, revoked: list[Path], out: Path, number: int) -> None:
    """A CRL of the cluster CA naming the certificates in `revoked` (none: an empty list)."""
    now = datetime.datetime.now(datetime.timezone.utc)
    builder = (x509.CertificateRevocationListBuilder().issuer_name(pki.ca.subject)
               .last_update(now - datetime.timedelta(minutes=1)).next_update(now + datetime.timedelta(days=1))
               .add_extension(x509.CRLNumber(number), critical=False))
    for path in revoked:
        cert = x509.load_pem_x509_certificate(data=path.read_bytes())
        builder = builder.add_revoked_certificate(
            x509.RevokedCertificateBuilder().serial_number(cert.serial_number)
            .revocation_date(now - datetime.timedelta(minutes=1)).build())
    crl = builder.sign(private_key=pki.ca_key, algorithm=hashes.SHA256())
    out.write_bytes(crl.public_bytes(encoding=serialization.Encoding.PEM))


def exchange_port(node) -> int:
    admin = node.running.admin()
    try:
        return int(admin.scalar(sql="SELECT endpoint FROM hardcharger_cluster_exchange_endpoint()").rsplit(":", 1)[1])
    finally:
        admin.close()
        admin.client.close()


def handshake(pki, identity, port: int) -> str:
    """'accepted' when the port takes `identity` through TLS and says its hello, else why not."""
    context = pki.context(identity=identity)
    context.check_hostname = False
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=10) as raw:
            with context.wrap_socket(raw, server_hostname="localhost") as tls:
                # TLS 1.3: the server checks the client's certificate after the client's Finished; a refusal
                # arrives as an alert on the first read.
                tls.settimeout(5)
                try:
                    data = tls.recv(4096)
                except socket.timeout:
                    return "no hello"
                except (ssl.SSLError, ConnectionError) as e:
                    return f"refused: {e}"
                return "accepted" if data else "closed"
    except (ssl.SSLError, ConnectionError) as e:
        return f"refused: {e}"


def served_serial(pki, port: int) -> int:
    with socket.create_connection(("127.0.0.1", port), timeout=10) as raw:
        context = pki.context()
        context.check_hostname = False
        with context.wrap_socket(raw, server_hostname="localhost") as tls:
            return x509.load_der_x509_certificate(data=tls.getpeercert(binary_form=True)).serial_number


def records(node, message: str) -> list[dict]:
    return [r for r in node.running.log_records() if r.get("message") == message]


def test_a_revoked_node_certificate_is_refused_on_the_exchange_port(launcher, pki, tmp_path):
    """The exchange port refuses a certificate the cluster's CRL revokes, as the cluster port does, and
    still takes one it doesn't."""
    cluster_id = str(uuid.uuid4())
    revoked = pki.node(cluster_id=cluster_id, node_name="node-x")
    kept = pki.node(cluster_id=cluster_id, node_name="node-y")
    crl = tmp_path / "nodes.crl.pem"
    write_crl(pki=pki, revoked=[revoked[0]], out=crl, number=1)
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, args=["--cluster-crl-file", str(crl)])
    port = exchange_port(a)
    assert handshake(pki=pki, identity=revoked, port=a.cluster_port).startswith("refused")
    assert handshake(pki=pki, identity=revoked, port=port).startswith("refused")
    assert handshake(pki=pki, identity=kept, port=port) == "accepted"


def test_a_new_crl_ends_the_exchange_connections_of_the_node_it_revokes(launcher, pki, tmp_path):
    """Rows cross between two nodes; then the CRL is replaced by one revoking node-b: node-a ends its open
    exchange connections with node-b (checked again under the new CRL) and refuses node-b's certificate on new
    ones, with no restart."""
    cluster_id = str(uuid.uuid4())
    crl = tmp_path / "nodes.crl.pem"
    write_crl(pki=pki, revoked=[pki.node(cluster_id=cluster_id, node_name="node-x")[0]], out=crl, number=1)
    ports = [free_port(), free_port()]
    nodes = [start_node(launcher, cluster_id=cluster_id, node_name=name, pki=pki, cluster_port=port,
                        peers=[f"https://127.0.0.1:{p}" for p in ports if p != port],
                        args=["--cluster-crl-file", str(crl), "--cluster-node-timeout-seconds", str(NODE_TIMEOUT),
                              "--init-sql-commands", "SET threads=2"])
             for name, port in zip(("node-a", "node-b"), ports)]
    a, b = nodes
    assert eventually(check=lambda: all(alive_names(node=n) == {"node-a", "node-b"} for n in nodes), timeout=30)
    session = a.running.admin()
    try:
        rows = run(session=session, producer="SELECT i AS k FROM range(3000) t(i)", keys="k",
                   consumer="SELECT count(*) AS n FROM {exchange}")
        assert sum(r["n"] for r in rows) == 6000
    finally:
        session.close()
        session.client.close()
    assert any(r.get("node") == "node-b" for r in records(a, "exchange connection up"))
    assert handshake(pki=pki, identity=b.identity, port=exchange_port(a)) == "accepted"
    time.sleep(1.1)  # a modification time the file system tells apart
    write_crl(pki=pki, revoked=[b.identity[0]], out=crl, number=2)
    assert eventually(check=lambda: any(r.get("node") == "node-b"
                                        for r in records(a, "exchange: a connection's certificate was refused on a new check")),
                      timeout=30), [r.get("message") for r in a.running.log_records() if "exchange" in str(r.get("message"))]
    assert records(a, "exchange network: reloaded the TLS files")
    assert handshake(pki=pki, identity=b.identity, port=exchange_port(a)).startswith("refused")


def test_a_renewed_node_certificate_is_served_on_the_exchange_port_without_a_restart(launcher, pki):
    """The node's certificate and key are replaced on disk (a renewal): within a few seconds the exchange port
    presents the new certificate to new connections, as the cluster port does."""
    cluster_id = str(uuid.uuid4())
    node = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki)
    port = exchange_port(node)
    before = served_serial(pki=pki, port=port)
    assert before == x509.load_pem_x509_certificate(data=node.identity[0].read_bytes()).serial_number
    time.sleep(1.1)  # a modification time the file system tells apart
    pki.node(cluster_id=cluster_id, node_name="node-a")
    after = x509.load_pem_x509_certificate(data=node.identity[0].read_bytes()).serial_number
    assert after != before
    assert eventually(check=lambda: served_serial(pki=pki, port=port) == after, timeout=30)
    assert records(node, "exchange network: reloaded the TLS files")


def windows_process(pid: int, field: str) -> int:
    """A count Windows keeps for the process (Threads.Count, HandleCount: its sockets are handles)."""
    out = subprocess.run(["powershell", "-NoProfile", "-Command", f"(Get-Process -Id {pid}).{field}"],
                         capture_output=True, text=True, check=True).stdout
    return int(out.strip())


def threads_of(pid: int) -> int:
    if sys.platform.startswith("linux"):
        return len(list(Path(f"/proc/{pid}/task").iterdir()))
    if sys.platform == "win32":
        return windows_process(pid=pid, field="Threads.Count")
    out = subprocess.run(["ps", "-M", "-p", str(pid)], capture_output=True, text=True, check=True).stdout
    return max(0, len(out.splitlines()) - 1)


def files_of(pid: int) -> int:
    if sys.platform.startswith("linux"):
        return len(list(Path(f"/proc/{pid}/fd").iterdir()))
    if sys.platform == "win32":
        return windows_process(pid=pid, field="HandleCount")
    out = subprocess.run(["lsof", "-n", "-P", "-p", str(pid)], capture_output=True, text=True).stdout
    return max(0, len(out.splitlines()) - 1)


def test_connections_that_never_say_anything_hold_no_thread_and_are_capped(launcher, pki):
    """1500 TCP connections to the exchange port that never start TLS: the node gives them no thread, holds
    only so many open (they are closed past the cap, and at the handshake time limit), keeps answering on its
    client port meanwhile, and exchanges rows with another node once they are gone."""
    connections = 1500
    if sys.platform != "win32":  # Windows has no descriptor limit for sockets (and no resource module)
        import resource
        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        if soft < connections + 500:
            resource.setrlimit(resource.RLIMIT_NOFILE, (min(hard, 10240), hard))
    cluster_id = str(uuid.uuid4())
    ports = [free_port(), free_port()]
    nodes = [start_node(launcher, cluster_id=cluster_id, node_name=name, pki=pki, cluster_port=port,
                        peers=[f"https://127.0.0.1:{p}" for p in ports if p != port],
                        args=["--init-sql-commands", "SET threads=2"])
             for name, port in zip(("node-a", "node-b"), ports)]
    a = nodes[0]
    assert eventually(check=lambda: all(alive_names(node=n) == {"node-a", "node-b"} for n in nodes), timeout=30)
    pid = a.running.process.pid
    port = exchange_port(a)
    threads_before, files_before = threads_of(pid), files_of(pid)
    sockets = []
    try:
        for _ in range(connections):
            s = socket.socket()
            s.settimeout(10)
            try:
                s.connect(("127.0.0.1", port))  # no TLS, no bytes
            except OSError:
                s.close()
                continue
            sockets.append(s)
        time.sleep(1.0)
        threads_during, files_during = threads_of(pid), files_of(pid)
        print(f"threads {threads_before} -> {threads_during}, open files {files_before} -> {files_during}")
        assert threads_during - threads_before < 20, (threads_before, threads_during)
        assert files_during - files_before < 300, (files_before, files_during)
        admin = a.running.admin()
        try:
            assert admin.scalar(sql="SELECT count(*) FROM range(1000)") == 1000
        finally:
            admin.close()
            admin.client.close()
        refused = records(a, "exchange: incoming connections closed at once: too many are not through their handshake")
        assert refused, "no connection was refused past the cap"
    finally:
        for s in sockets:
            s.close()
    session = a.running.admin()
    try:
        rows = run(session=session, producer="SELECT i AS k FROM range(3000) t(i)", keys="k",
                   consumer="SELECT count(*) AS n FROM {exchange}")
        assert sum(r["n"] for r in rows) == 6000
    finally:
        session.close()
        session.client.close()


# ---- cluster_insecure_peers ----

HELLO, PROOF = 11, 12


def read_exact(sock, n: int) -> bytes:
    out = b""
    while len(out) < n:
        chunk = sock.recv(n - len(out))
        if not chunk:
            raise EOFError("closed")
        out += chunk
    return out


def read_message(sock) -> bytes:
    header_len, payload_len = struct.unpack("<II", read_exact(sock, 8))
    assert payload_len == 0
    return read_exact(sock, header_len)


def send_message(sock, body: bytes) -> None:
    sock.sendall(struct.pack("<II", len(body), 0) + body)


def str16(text: str) -> bytes:
    data = text.encode()
    return struct.pack("<H", len(data)) + data


def hello_nonce(body: bytes) -> bytes:
    assert body[0] == HELLO
    at = 1
    for _ in range(3):
        (n,) = struct.unpack_from("<H", body, at)
        at += 2 + n
    return body[at:at + 16]


def test_a_nodes_key_proof_is_not_accepted_from_a_third_party(launcher):
    """Without the cluster's key, a party that talks to node-a and node-b at once tries to have node-b compute
    the proof node-a expects of node-b (each node's nonce handed to the other): node-b gives no proof to a party
    that has not proved itself, and node-a takes no connection as node-b. The nodes' own connections still work."""
    cluster_id = str(uuid.uuid4())
    _, a, b = two_nodes(launcher, pki=None, cluster_id=cluster_id)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    target = socket.create_connection(("127.0.0.1", exchange_port(a)), timeout=10)
    oracle = socket.create_connection(("127.0.0.1", exchange_port(b)), timeout=10)
    try:
        nonce_a = hello_nonce(read_message(target))
        nonce_b = hello_nonce(read_message(oracle))
        send_message(oracle, bytes([HELLO]) + str16(cluster_id) + str16("node-a") + str16("x") + nonce_a)
        try:
            proof = read_message(oracle)
        except (EOFError, OSError):
            proof = bytes([PROOF]) + b"\0" * 32  # node-b said nothing: the party has no proof to pass on
        send_message(target, bytes([HELLO]) + str16(cluster_id) + str16("node-b") + str16("y") + nonce_b)
        try:
            send_message(target, proof)
            target.settimeout(4)
            while target.recv(4096):
                pass
        except OSError:
            pass
    finally:
        target.close()
        oracle.close()
    taken = [r for r in records(a, "exchange connection up") if r.get("node") == "node-b" and r.get("direction") == "in"]
    assert not taken, taken
    # The nodes themselves still prove themselves to each other.
    session = a.running.admin()
    try:
        rows = run(session=session, producer="SELECT i AS k FROM range(3000) t(i)", keys="k",
                   consumer="SELECT count(*) AS n FROM {exchange}")
        assert sum(r["n"] for r in rows) == 6000
    finally:
        session.close()
        session.client.close()
    assert any(r.get("node") == "node-b" and r.get("direction") == "in" for r in records(a, "exchange connection up"))
