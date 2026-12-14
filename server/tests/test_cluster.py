"""A cluster's membership: nodes find each other over the cluster port, through the
static peer list or the PostgreSQL store; hardcharger_cluster_members() shows them; the
cluster port takes node certificates of this cluster and nothing else; a node certificate
is nobody on the client port; the options' checks; the development mode."""

import datetime
import ipaddress
import os
import ssl
import time
import uuid

import httpx
import pytest
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID

from conftest import TIMEOUT_SCALE, free_port
from rbac import rbac_env

NOW = datetime.datetime.now(tz=datetime.UTC)
SECRET_KEY = "cluster-test-secret-key-0123456789abcdef0123456789abcdef"


class ClusterPki:
    """A cluster CA and the node certificates it issues: a DNS and an IP name for the
    cluster port, and the node identity hardcharger://<cluster_id>/<node> as the SAN URI."""

    def __init__(self, directory, name: str = "hardcharger-test-cluster-ca"):
        self.directory = directory
        self.name = name
        self.ca_key = ec.generate_private_key(curve=ec.SECP256R1())
        subject = x509.Name([x509.NameAttribute(oid=NameOID.COMMON_NAME, value=name)])
        self.ca = (x509.CertificateBuilder().subject_name(subject).issuer_name(subject)
                   .public_key(self.ca_key.public_key()).serial_number(x509.random_serial_number())
                   .not_valid_before(NOW - datetime.timedelta(minutes=5))
                   .not_valid_after(NOW + datetime.timedelta(days=1))
                   .add_extension(extval=x509.BasicConstraints(ca=True, path_length=None), critical=True)
                   .add_extension(extval=x509.KeyUsage(digital_signature=True, content_commitment=False,
                                                       key_encipherment=False, data_encipherment=False,
                                                       key_agreement=False, key_cert_sign=True, crl_sign=True,
                                                       encipher_only=False, decipher_only=False), critical=True)
                   .add_extension(extval=x509.SubjectKeyIdentifier.from_public_key(self.ca_key.public_key()),
                                  critical=False)
                   .sign(private_key=self.ca_key, algorithm=hashes.SHA256()))
        self.ca_path = directory / f"{name}.pem"
        self.ca_path.write_bytes(self.ca.public_bytes(encoding=serialization.Encoding.PEM))

    def issue(self, file_name: str, sans: list, usages=(ExtendedKeyUsageOID.SERVER_AUTH, ExtendedKeyUsageOID.CLIENT_AUTH)):
        key = ec.generate_private_key(curve=ec.SECP256R1())
        cert = (x509.CertificateBuilder()
                .subject_name(x509.Name([x509.NameAttribute(oid=NameOID.COMMON_NAME, value=file_name)]))
                .issuer_name(self.ca.subject).public_key(key.public_key())
                .serial_number(x509.random_serial_number())
                .not_valid_before(NOW - datetime.timedelta(minutes=5))
                .not_valid_after(NOW + datetime.timedelta(days=1))
                .add_extension(extval=x509.ExtendedKeyUsage(list(usages)), critical=False)
                .add_extension(extval=x509.SubjectAlternativeName(sans), critical=False)
                .add_extension(extval=x509.AuthorityKeyIdentifier.from_issuer_public_key(self.ca_key.public_key()),
                               critical=False)
                .sign(private_key=self.ca_key, algorithm=hashes.SHA256()))
        cert_path, key_path = self.directory / f"{file_name}.pem", self.directory / f"{file_name}.key"
        cert_path.write_bytes(cert.public_bytes(encoding=serialization.Encoding.PEM))
        key_path.write_bytes(key.private_bytes(encoding=serialization.Encoding.PEM,
                                               format=serialization.PrivateFormat.PKCS8,
                                               encryption_algorithm=serialization.NoEncryption()))
        return cert_path, key_path

    def node(self, cluster_id: str, node_name: str, file_name: str | None = None, *, uri_scheme: str = "hardcharger"):
        """A node certificate: cluster port names plus the node identity URI."""
        return self.issue(file_name=file_name or node_name,
                          sans=[x509.DNSName("localhost"), x509.IPAddress(ipaddress.ip_address("127.0.0.1")),
                                x509.UniformResourceIdentifier(value=f"{uri_scheme}://{cluster_id}/{node_name}")])

    def context(self, identity=None) -> ssl.SSLContext:
        context = ssl.create_default_context(cafile=str(self.ca_path))
        if identity is not None:
            context.load_cert_chain(certfile=str(identity[0]), keyfile=str(identity[1]))
        return context


MEMBER_PATH = "/hardcharger/cluster/v1/member"


def certificate_thumbprint(certificate_path) -> str:
    """x5t#S256 of a PEM certificate: what a token is bound to (Chargewire's cnf)."""
    import base64
    cert = x509.load_pem_x509_certificate(data=certificate_path.read_bytes())
    return base64.urlsafe_b64encode(s=cert.fingerprint(algorithm=hashes.SHA256())).rstrip(b"=").decode()


def member_token(*, cluster_id: str, node_name: str = "node-b", bound_to=None, key: str = SECRET_KEY, **claims) -> str:
    """A token as the nodes mint for the member endpoint's poll: a node's, bound to `bound_to`'s certificate."""
    import jwt
    now = datetime.datetime.now(tz=datetime.UTC)
    payload = {"iss": "hardcharger", "sub": "hardcharger", "role": "admin", "auth_method": "cluster", "iat": now,
               "exp": now + datetime.timedelta(minutes=10), "cluster_id": cluster_id, "cluster_node": node_name}
    if bound_to is not None:
        payload["cnf"] = {"x5t#S256": certificate_thumbprint(certificate_path=bound_to[0])}
    payload.update(claims)
    return jwt.encode(payload={k: v for k, v in payload.items() if v is not None}, key=key, algorithm="HS256")


@pytest.fixture
def pki(tmp_path):
    return ClusterPki(directory=tmp_path)


class Node:
    """A started cluster node: its main port (HTTP), its cluster port and its identity."""

    def __init__(self, running, cluster_port: int, node_name: str, identity=None, client_url: str = "", cluster_id: str = ""):
        self.running = running
        self.cluster_id = cluster_id
        self.cluster_port = cluster_port
        self.node_name = node_name
        self.identity = identity
        self.cluster_url = f"https://127.0.0.1:{cluster_port}" if identity else f"http://127.0.0.1:{cluster_port}"
        self.client_url = client_url  # cluster_client_url, when the node was started with one

    def members(self) -> list[dict]:
        return self.running.admin().rows(sql="SELECT * FROM hardcharger_cluster_members() ORDER BY this_node DESC, node_name")

    def member(self, node_name: str) -> dict | None:
        return next((m for m in self.members() if m["node_name"] == node_name), None)

    def stop(self) -> None:
        self.running.stop()


def start_node(launcher, cluster_id: str, node_name: str, pki: ClusterPki | None = None, peers: list[str] = (),
               cluster_port: int | None = None, env: dict | None = None, args: list[str] = (),
               client_url: bool = False) -> Node:
    """`client_url`: the node tells the cluster where clients reach its client port
    (cluster_client_url), so a scan's shares can be read straight from it."""
    cluster_port = cluster_port or free_port()
    identity = pki.node(cluster_id=cluster_id, node_name=node_name) if pki else None
    trust = (["--cluster-ca-cert", str(pki.ca_path), "--cluster-cert", str(identity[0]), "--cluster-key", str(identity[1])]
             if pki else ["--cluster-insecure-peers"])
    scheme = "https" if pki else "http"
    port = free_port()
    reached_at = f"http://127.0.0.1:{port}/chargewire" if client_url else ""
    running = launcher.start(
        args=["--cluster-id", cluster_id, "--cluster-node-name", node_name, "--cluster-port", str(cluster_port),
              "--cluster-advertise-url", f"{scheme}://127.0.0.1:{cluster_port}", "--cluster-heartbeat-seconds", "1",
              *trust, *(["--cluster-peers", ",".join(peers)] if peers else []),
              *(["--cluster-client-url", reached_at] if client_url else []), *args],
        env={"HARDCHARGER_SECRET_KEY": SECRET_KEY, "HARDCHARGER_LOG_FORMAT": "json",
             "HARDCHARGER_PRINT_QUERIES": "false", **(env or {})},
        startup_seconds=60, port=port)
    return Node(running=running, cluster_port=cluster_port, node_name=node_name, identity=identity, client_url=reached_at,
                cluster_id=cluster_id)


def eventually(check, timeout: float = 15) -> bool:
    deadline = time.monotonic() + timeout * TIMEOUT_SCALE
    while time.monotonic() < deadline:
        if check():
            return True
        time.sleep(0.2)
    return False


def two_nodes(launcher, pki: ClusterPki | None, cluster_id: str | None = None, args_a: list[str] = (), env: dict | None = None):
    """Two nodes that list each other as peers (a cluster without a store); `args_a`: node-a's own options;
    `env`: both nodes' environment."""
    cluster_id = cluster_id or str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    scheme = "https" if pki else "http"
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, cluster_port=port_a,
                   peers=[f"{scheme}://127.0.0.1:{port_b}"], args=list(args_a), env=env)
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b,
                   peers=[f"{scheme}://127.0.0.1:{port_a}"], env=env)
    return cluster_id, a, b


def alive_names(node: Node) -> set[str]:
    return {m["node_name"] for m in node.members() if m["alive"]}


# ---- Finding each other ----

def test_nodes_find_each_other_over_the_peer_list(launcher, pki):
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    assert eventually(check=lambda: alive_names(b) == {"node-a", "node-b"}), b.members()
    me, other = a.member("node-a"), a.member("node-b")
    assert me["this_node"] and me["source"] == "self" and me["state"] == "ready" and me["role"] == "both"
    assert me["cluster_id"] == cluster_id and me["url"] == a.cluster_url
    assert not other["this_node"] and other["source"] == "peer" and other["state"] == "ready"
    assert other["url"] == b.cluster_url and other["error"] is None
    assert other["hardcharger_version"] == me["hardcharger_version"]
    assert other["duckdb_version"] == me["duckdb_version"]
    assert other["instance_id"] == b.member("node-b")["instance_id"]
    assert other["instance_id"] != me["instance_id"]
    assert me["threads"] >= 1 and me["memory_limit_bytes"] > 0
    assert other["heartbeat_age_seconds"] < 10
    # The node's log says what it joined.
    joined = [r for r in a.running.log_records() if r.get("message") == "joined the cluster"]
    assert joined and joined[0]["membership"] == "peers" and joined[0]["node"] == "node-a"
    ready = [r for r in a.running.log_records() if r.get("message") == "Hardcharger is ready"]
    assert ready[0]["cluster_port"] == str(a.cluster_port) and ready[0]["cluster_membership"] == "peers"


def test_a_peer_that_stops_is_no_longer_alive(launcher, pki):
    _, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    b.stop()
    assert eventually(check=lambda: alive_names(a) == {"node-a"}), a.members()
    # Its last row stays (operators see who left), aging, with why it doesn't answer: the error
    # once a poll of it has failed (on Windows a refused connect takes about 2 s, after the
    # row has aged out of alive).
    def gone_with_error():
        gone = a.member("node-b")
        return gone is not None and not gone["alive"] and bool(gone["error"])
    assert eventually(check=gone_with_error), a.member("node-b")
    assert any(r.get("message") == "cluster: a peer did not answer" for r in a.running.log_records())


def test_the_development_mode_trusts_the_shared_key(launcher):
    cluster_id, a, b = two_nodes(launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    assert a.member("node-b")["url"].startswith("http://")
    warnings = [r for r in a.running.log_records() if r.get("level") == "warning" and "cluster_insecure_peers" in r.get("message", "")]
    assert warnings, "the plaintext cluster port must be warned about"


# ---- The cluster port's trust ----

def test_the_cluster_port_takes_this_clusters_node_certificates_only(launcher, pki, tmp_path):
    cluster_id = str(uuid.uuid4())
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki)
    url = f"{a.cluster_url}/chargewire/v1/auth/token"
    grant = {"grant_type": "client_certificate"}

    # A node certificate of this cluster signs in, as the administrator, and sees the cluster.
    node = pki.node(cluster_id=cluster_id, node_name="node-b")
    with httpx.Client(verify=pki.context(identity=node), timeout=30) as http:
        response = http.post(url=url, json=grant)
        assert response.status_code == 200, response.text
        token = response.json()["access_token"]
        session = http.post(url=f"{a.cluster_url}/chargewire/v1/sessions", json={},
                            headers={"Authorization": f"Bearer {token}"})
        assert session.status_code == 201, session.text
        statement = http.post(url=f"{a.cluster_url}/chargewire/v1/sessions/{session.json()['session_id']}/statements",
                              json={"sql": "SELECT count(*) AS n FROM hardcharger_cluster_members()"},
                              headers={"Authorization": f"Bearer {token}", "Accept": "application/json"})
        assert statement.status_code in (200, 201), statement.text
    signed_in = [r for r in a.running.log_records() if r.get("message") == "a cluster node signed in"]
    assert signed_in and signed_in[0]["node"] == "node-b"

    # A certificate from the cluster CA for another cluster: refused at sign-in, saying which.
    other = pki.node(cluster_id=str(uuid.uuid4()), node_name="node-x", file_name="other-cluster")
    with httpx.Client(verify=pki.context(identity=other), timeout=30) as http:
        response = http.post(url=url, json=grant)
        assert response.status_code == 401, response.text
        assert response.json()["code"] == "unknown_certificate_identity"
        assert "not this cluster" in response.json()["detail"]

    # A certificate from the cluster CA that is no node identity (an e-mail SAN): refused.
    person = pki.issue(file_name="person", sans=[x509.RFC822Name("ops@example.com")],
                       usages=(ExtendedKeyUsageOID.CLIENT_AUTH,))
    with httpx.Client(verify=pki.context(identity=person), timeout=30) as http:
        response = http.post(url=url, json=grant)
        assert response.status_code == 401, response.text
        assert response.json()["code"] == "unknown_certificate_identity"

    # No client certificate at all: the handshake refuses the connection.
    with httpx.Client(verify=pki.context(), timeout=30) as http:
        with pytest.raises(httpx.HTTPError):
            http.post(url=url, json=grant)

    # A stranger's CA, even with the right identity in it: the handshake refuses the connection.
    (tmp_path / "stranger").mkdir()
    stranger = ClusterPki(directory=tmp_path / "stranger", name="stranger-ca")
    impostor = stranger.node(cluster_id=cluster_id, node_name="node-a")
    context = pki.context()
    context.load_cert_chain(certfile=str(impostor[0]), keyfile=str(impostor[1]))
    with httpx.Client(verify=context, timeout=30) as http:
        with pytest.raises(httpx.HTTPError):
            http.post(url=url, json=grant)

    # The client port is untouched: plain HTTP, a password sign-in, no certificate asked for.
    assert a.running.admin().scalar(sql="SELECT 1") == 1


def test_the_member_endpoint_answers_only_this_clusters_nodes(launcher, pki):
    """A node polls its peers' rows over the member endpoint, answered on an I/O thread: only with a
    token of this cluster's that names a node and is bound to the certificate the connection shows.
    A certificate the cluster CA issued to anyone else, or to another cluster's node, gets nothing."""
    cluster_id, a, b = two_nodes(launcher=launcher, pki=pki)
    try:
        assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"} and alive_names(b) == {"node-a", "node-b"}), \
            (a.members(), b.members())
        url = f"{a.cluster_url}{MEMBER_PATH}"
        node = pki.node(cluster_id=cluster_id, node_name="node-b", file_name="poller")

        def get(identity, token=None):
            headers = {"Authorization": f"Bearer {token}"} if token else {}
            with httpx.Client(verify=pki.context(identity=identity), timeout=30) as http:
                return http.get(url=url, headers=headers)

        # A node of this cluster, with its certificate-bound token: node-a's row.
        answer = get(identity=node, token=member_token(cluster_id=cluster_id, bound_to=node))
        assert answer.status_code == 200, answer.text
        row = answer.json()
        assert row["node_name"] == "node-a" and row["cluster_id"] == cluster_id and row["state"] == "ready", row
        assert answer.headers["cache-control"] == "no-store"
        # The same node without a token, with one bound to no certificate, with one bound to
        # another certificate, and with a token that names no node.
        assert get(identity=node).status_code == 401
        assert get(identity=node, token=member_token(cluster_id=cluster_id)).status_code == 403
        assert get(identity=node, token=member_token(cluster_id=cluster_id, bound_to=a.identity)).status_code == 401
        assert get(identity=node, token=member_token(cluster_id=cluster_id, bound_to=node, cluster_node=None)).status_code == 403

        # Another cluster's node, from the same CA: its own cluster's token is refused here.
        other_cluster = str(uuid.uuid4())
        other = pki.node(cluster_id=other_cluster, node_name="node-b", file_name="other-cluster")
        assert get(identity=other).status_code == 401
        refused = get(identity=other, token=member_token(cluster_id=other_cluster, bound_to=other))
        assert refused.status_code == 401 and "not for this cluster" in refused.text, refused.text
        # A certificate from the CA that is no node identity: it can't sign in for a token, and one
        # signed with any other key is refused.
        person = pki.issue(file_name="person", sans=[x509.RFC822Name("ops@example.com")],
                           usages=(ExtendedKeyUsageOID.CLIENT_AUTH,))
        assert get(identity=person).status_code == 401
        forged = member_token(cluster_id=cluster_id, bound_to=person, key="not-" + SECRET_KEY)
        assert get(identity=person, token=forged).status_code == 401
        with httpx.Client(verify=pki.context(identity=person), timeout=30) as http:
            assert http.post(url=f"{a.cluster_url}/chargewire/v1/auth/token",
                             json={"grant_type": "client_certificate"}).status_code == 401
        # No client certificate: the handshake refuses the connection.
        with pytest.raises(httpx.HTTPError):
            get(identity=None, token=member_token(cluster_id=cluster_id, bound_to=node))
        # The nodes poll each other this way (above, each saw the other alive): neither fell back to SQL.
        for n in (a, b):
            assert not [r for r in n.running.log_records() if r.get("message") == "cluster: a peer has no member endpoint"], n
    finally:
        a.stop()
        b.stop()


def test_a_node_certificate_is_nobody_on_the_client_port(launcher, pki):
    """A deployment that uses the cluster CA for its clients too: a node certificate still
    can't sign in on the client port (it would be the administrator)."""
    cluster_id = str(uuid.uuid4())
    server = pki.issue(file_name="server", sans=[x509.DNSName("localhost"),
                                                  x509.IPAddress(ipaddress.ip_address("127.0.0.1"))],
                       usages=(ExtendedKeyUsageOID.SERVER_AUTH,))
    node_port = free_port()
    identity = pki.node(cluster_id=cluster_id, node_name="node-a")
    running = launcher.start(
        args=["--tls-cert", str(server[0]), "--tls-key", str(server[1]), "--mtls-ca-cert", str(pki.ca_path),
              "--mtls-certificate-sign-in", "--mtls-identity-source", "san_uri",
              # Certificate sign-in is offered once some identity could use it.
              "--mtls-admin-identities", "spiffe://example.com/ops",
              "--cluster-id", cluster_id, "--cluster-node-name", "node-a", "--cluster-port", str(node_port),
              "--cluster-ca-cert", str(pki.ca_path), "--cluster-cert", str(identity[0]), "--cluster-key", str(identity[1])],
        env={"HARDCHARGER_SECRET_KEY": SECRET_KEY, "HARDCHARGER_LOG_FORMAT": "json"}, expect_up=False)
    base = f"https://127.0.0.1:{running.port}"
    deadline = time.monotonic() + 60 * TIMEOUT_SCALE
    with httpx.Client(verify=pki.context(identity=identity), timeout=30) as http:
        while time.monotonic() < deadline:
            assert running.process.poll() is None, running.log()
            try:
                if http.get(url=f"{base}/chargewire").status_code == 200:
                    break
            except httpx.HTTPError:
                time.sleep(0.2)
        else:
            pytest.fail(reason=f"server did not come up: {running.log()}")
        response = http.post(url=f"{base}/chargewire/v1/auth/token", json={"grant_type": "client_certificate"})
        assert response.status_code == 401, response.text
        assert response.json()["code"] == "unknown_certificate_identity"
        assert "cluster port" in response.json()["detail"]
        # The same certificate signs in on the cluster port.
        response = http.post(url=f"https://127.0.0.1:{node_port}/chargewire/v1/auth/token",
                             json={"grant_type": "client_certificate"})
        assert response.status_code == 200, response.text


# ---- Membership in the PostgreSQL store ----

@pytest.mark.services
def test_store_membership_advances_during_catalog_replay(launcher, pg_store, pki):
    import psycopg
    from psycopg.conninfo import conninfo_to_dict

    cluster_id = str(uuid.uuid4())
    uri = pg_store.new_database()
    env = rbac_env(store_uri=uri)
    source = conninfo_to_dict(conninfo=uri)
    # Node-b's local table macro reads the source through PostgreSQL. The view from
    # node-a will need its schema when replayed, so a real table lock can hold that bind.
    pg_options = {"host": "PGHOST", "port": "PGPORT", "dbname": "PGDATABASE", "user": "PGUSER",
                  "password": "PGPASSWORD", "sslmode": "PGSSLMODE"}
    pg_env = {variable: source[option] for option, variable in pg_options.items() if option in source}
    with psycopg.connect(conninfo=uri, autocommit=True) as pg:
        pg.execute(query="CREATE TABLE replay_input (v INTEGER)")
        a = start_node(launcher=launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, env=env,
                       args=["--init-sql-commands", "CREATE MACRO replay_source() AS TABLE SELECT 1 AS v"])
        b = start_node(launcher=launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, env={**env, **pg_env},
                       args=["--init-sql-commands", "ATTACH '' AS input (TYPE postgres); "
                             "CREATE MACRO replay_source() AS TABLE SELECT * FROM postgres_query("
                             "'input', 'SELECT v FROM replay_input')"])
        assert eventually(check=lambda: alive_names(node=a) == {"node-a", "node-b"})
        with pg.transaction():
            pg.execute(query="LOCK TABLE replay_input IN ACCESS EXCLUSIVE MODE")
            a.running.admin().execute(sql="CREATE VIEW replayed_view AS SELECT * FROM replay_source()")
            assert eventually(check=lambda: pg.execute(
                query="SELECT EXISTS (SELECT 1 FROM pg_locks WHERE relation = 'replay_input'::regclass "
                      "AND NOT granted AND pg_backend_pid() = ANY(pg_blocking_pids(pid)))").fetchone()[0])
            blocked_at = pg.execute(query="SELECT clock_timestamp()").fetchone()[0]

            def renewed():
                member = a.member(node_name="node-b")
                return member and member["alive"] and member["heartbeat_at"] > blocked_at

            assert eventually(check=renewed), "no new heartbeat reached node-a while node-b was replaying its view"
        assert eventually(check=lambda: b.running.admin().scalar(
            sql="SELECT count(*) FROM hardcharger_cluster_objects() WHERE name='replayed_view' AND applied") == 1)


@pytest.mark.services
def test_nodes_find_each_other_through_the_store(launcher, pg_store, pki):
    cluster_id = str(uuid.uuid4())
    uri = pg_store.new_database()
    env = rbac_env(store_uri=uri)
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, env=env)
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, env=env)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    assert eventually(check=lambda: alive_names(b) == {"node-a", "node-b"}), b.members()
    other = a.member("node-b")
    assert other["source"] == "store" and other["state"] == "ready" and other["url"] == b.cluster_url
    assert other["heartbeat_at"] is not None and other["started_at"] is not None
    joined = [r for r in a.running.log_records() if r.get("message") == "joined the cluster"]
    assert joined and joined[0]["membership"] == "store"
    # A node that stops records itself as gone, and the other sees it at once.
    b.stop()
    assert eventually(check=lambda: (a.member("node-b") or {}).get("state") == "gone"), a.members()
    assert not a.member("node-b")["alive"]
    # A third node joining during the grace period sees the live and recently gone nodes.
    c = start_node(launcher, cluster_id=cluster_id, node_name="node-c", pki=pki, env=env)
    assert eventually(check=lambda: alive_names(c) == {"node-a", "node-c"}), c.members()
    assert c.member("node-b")["state"] == "gone"

    # Advance only the stopped row's heartbeat clock; do not wait five minutes in the
    # test. Cleanup runs every 30 one-second heartbeats, and a later read drops it.
    import psycopg
    old_instance = other["instance_id"]
    with psycopg.connect(conninfo=uri) as pg:
        pg.execute(query="UPDATE hardcharger_cluster.members SET heartbeat_at = now() - interval '6 minutes' "
                         "WHERE cluster_id = %s AND instance_id = %s",
                   params=(cluster_id, old_instance))
    assert eventually(check=lambda: a.member("node-b") is None, timeout=45), a.members()
    assert alive_names(a) == {"node-a", "node-c"}
    with psycopg.connect(conninfo=uri) as pg:
        assert pg.execute(query="SELECT count(*) FROM hardcharger_cluster.members "
                                "WHERE cluster_id = %s AND instance_id = %s",
                          params=(cluster_id, old_instance)).fetchone()[0] == 0
    # Expiry is not a ban: a restarted node registers a new instance normally.
    b_again = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, env=env)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b", "node-c"}), a.members()
    assert a.member("node-b")["instance_id"] != old_instance
    assert eventually(check=lambda: alive_names(b_again) == {"node-a", "node-b", "node-c"})


@pytest.mark.services
def test_a_duckdb_file_store_holds_no_cluster(launcher, pki, tmp_path):
    """A DuckDB-file store serves one server: with it, membership can only come from peers,
    and the node says so."""
    cluster_id = str(uuid.uuid4())
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki,
                   env=rbac_env(store_uri=f"duckdb:{tmp_path / 'rbac.duckdb'}"))
    assert [m["node_name"] for m in a.members()] == ["node-a"]
    assert any("sees only itself" in r.get("message", "") for r in a.running.log_records())


# ---- The options' checks ----

@pytest.mark.parametrize("args, message", [
    (["--cluster-port", "0"], None),  # no cluster: fine
    (["--cluster-port", "31338"], "cluster_port needs cluster_id"),
    (["--cluster-id", str(uuid.uuid4()), "--cluster-port", "31338"],
     "cluster_port needs cluster_ca_cert, cluster_cert and cluster_key"),
    (["--cluster-id", str(uuid.uuid4()), "--cluster-port", "31338", "--cluster-insecure-peers"],
     "cluster_port needs secret_key"),
    (["--cluster-peers", "https://a:1"], "cluster_peers needs cluster_port"),
    (["--cluster-id", str(uuid.uuid4()), "--cluster-port", "31338", "--cluster-insecure-peers",
      "--cluster-peers", "https://a:1"], "must be a http:// URL"),
    (["--cluster-id", str(uuid.uuid4()), "--cluster-port", "31338", "--cluster-insecure-peers",
      "--cluster-role", "manager"], "cluster_role must be coordinator, worker or both"),
    (["--cluster-id", str(uuid.uuid4()), "--cluster-port", "31338", "--cluster-insecure-peers",
      "--cluster-heartbeat-seconds", "0"], "cluster_heartbeat_seconds must be from 1 to 60"),
    (["--cluster-id", str(uuid.uuid4()), "--cluster-port", "31338", "--cluster-insecure-peers",
      "--cluster-exchange-port", "65536"], "cluster_exchange_port must be from 0 to 65535"),
    (["--cluster-id", str(uuid.uuid4()), "--cluster-port", "31338", "--cluster-insecure-peers",
      "--cluster-exchange-port", "-1"], "cluster_exchange_port must be from 0 to 65535"),
    (["--cluster-id", str(uuid.uuid4()), "--cluster-port", "31338", "--cluster-insecure-peers",
      "--cluster-node-timeout-seconds", "1"], "cluster_node_timeout_seconds must be from 2 to 3600"),
])
def test_cluster_options_are_checked(launcher, args, message):
    # The launcher sets a secret key unless the test names one: an empty one is none.
    no_key = message == "cluster_port needs secret_key"
    env = {"HARDCHARGER_SECRET_KEY": "" if no_key else SECRET_KEY}
    if message is None:
        running = launcher.start(args=args, env=env)
        assert running.admin().scalar(sql="SELECT 1") == 1
        return
    running = launcher.start(args=args, env=env, expect_up=False)
    assert running.process.wait(timeout=20) != 0
    assert message in running.log(), running.log()


def enabled_setting(session):
    return session.scalar(sql="SELECT value FROM hardcharger_settings() WHERE name = 'hardcharger.cluster_enabled'")


@pytest.mark.parametrize("disabled_by", ["yaml", "env", "cli"])
def test_cluster_can_be_disabled_and_reenabled_without_losing_yaml(launcher, pki, tmp_path, disabled_by):
    import socket
    import yaml

    cluster_id = str(uuid.uuid4())
    cert, key = pki.node(cluster_id=cluster_id, node_name="saved-node")
    held = socket.socket()
    # Keep this port reserved across the gap between releasing the listener
    # and re-enabling the saved cluster, outside the OS ephemeral range.
    held.bind(("127.0.0.1", free_port()))
    held.listen()
    port = held.getsockname()[1]
    config = {"cluster_enabled": disabled_by != "yaml", "cluster_id": cluster_id,
              "cluster_node_name": "saved-node", "cluster_port": port,
              "cluster_advertise_url": f"https://127.0.0.1:{port}",
              "cluster_ca_cert": str(pki.ca_path), "cluster_cert": str(cert), "cluster_key": str(key),
              "cluster_distribution": "force"}
    path = tmp_path / "saved-cluster.yaml"
    path.write_text(yaml.safe_dump(config))
    args = ["--config", str(path)]
    env = {"HARDCHARGER_SECRET_KEY": SECRET_KEY}
    if disabled_by == "env": env["HARDCHARGER_CLUSTER_ENABLED"] = "false"
    if disabled_by == "cli": args += ["--cluster-enabled=false"]
    try:
        dormant = launcher.start(args=args, env=env)
        admin = dormant.admin()
        assert admin.scalar(sql="SELECT 42") == 42  # saved force policy is dormant too
        assert admin.rows(sql="SELECT * FROM hardcharger_cluster_members()") == []
        assert admin.scalar(sql="SELECT hardcharger_cluster_node()") is None
        assert enabled_setting(session=admin) == "false"  # what the server is, not the saved file
        assert "joined the cluster" not in dormant.log()
        # Saved certificates stay protected even while their listener is disabled.
        from chargewire_client import ChargewireError
        with pytest.raises(ChargewireError, match="Hardcharger blocked access"):
            admin.rows(sql=f"SELECT * FROM read_text('{key}')")
        dormant.stop()
    finally:
        held.close()
    # The same file, with only the enable flag overridden, starts the saved node.
    enabled = launcher.start(args=["--config", str(path), "--cluster-enabled=true"], env=env)
    admin = enabled.admin()
    admin.execute(sql="SET hardcharger.distribution='off'")
    assert admin.scalar(sql="SELECT hardcharger_cluster_node()") == "saved-node"
    assert enabled_setting(session=admin) == "true"
    members = admin.rows(sql="SELECT node_name, alive FROM hardcharger_cluster_members()")
    assert members == [{"node_name": "saved-node", "alive": True}]
    assert yaml.safe_load(path.read_text()) == config


def test_disabled_cluster_does_not_require_its_certificate_files(launcher, tmp_path):
    args = ["--cluster-port", str(free_port()), "--cluster-id", str(uuid.uuid4()),
            "--cluster-ca-cert", str(tmp_path / "not-mounted-ca.pem"),
            "--cluster-cert", str(tmp_path / "not-mounted-node.pem"),
            "--cluster-key", str(tmp_path / "not-mounted-node.key")]
    dormant = launcher.start(args=[*args, "--cluster-enabled=false"])
    assert dormant.admin().scalar(sql="SELECT 1") == 1
    dormant.stop()
    enabled = launcher.start(args=[*args, "--cluster-enabled=true"], expect_up=False)
    assert enabled.process.wait(timeout=20) != 0
    assert "cluster_ca_cert: no such file" in enabled.log()


def test_a_secret_key_of_one_repeated_character_is_refused(launcher):
    """The sample key a copied .env would carry (all zeros) signs every token: refused."""
    running = launcher.start(args=[], env={"HARDCHARGER_SECRET_KEY": "0" * 64}, expect_up=False)
    assert running.process.wait(timeout=20) != 0
    assert "secret_key is one repeated character" in running.log(), running.log()


def test_a_nodes_certificate_files_are_the_servers_own(launcher, pki):
    """No SQL reads the node's cluster key, certificate or CA, as none reads its TLS files:
    the key is what makes the node a node."""
    from chargewire_client import ChargewireError
    node = start_node(launcher, cluster_id=str(uuid.uuid4()), node_name="node-a", pki=pki)
    admin = node.running.admin()
    cert_path, key_path = node.identity
    for path in (key_path, cert_path, pki.ca_path):
        with pytest.raises(ChargewireError, match="Hardcharger blocked access") as refused:
            admin.scalar(sql=f"SELECT length(content) FROM read_text('{path}')")
        assert "server" in str(refused.value), refused.value
    listed = admin.rows(sql=f"SELECT file FROM glob('{pki.directory}/*') ORDER BY file")
    assert not any(row["file"].endswith((".key", ".pem")) for row in listed), listed
    # The guard is the server's: the administrator's own role makes no difference.
    with pytest.raises(ChargewireError, match="Hardcharger blocked access"):
        admin.scalar(sql=f"SELECT count(*) FROM read_blob('{key_path}')")


def test_the_cluster_port_needs_the_node_certificates_to_exist(launcher, pki, tmp_path):
    cluster_id = str(uuid.uuid4())
    running = launcher.start(
        args=["--cluster-id", cluster_id, "--cluster-port", str(free_port()), "--cluster-ca-cert", str(pki.ca_path),
              "--cluster-cert", str(tmp_path / "missing.pem"), "--cluster-key", str(tmp_path / "missing.key")],
        env={"HARDCHARGER_SECRET_KEY": SECRET_KEY}, expect_up=False)
    assert running.process.wait(timeout=20) != 0
    assert f"cluster_cert: no such file: {tmp_path / 'missing.pem'}" in running.log(), running.log()


# ---- Cluster-wide views, and kills that reach another node ----

def wait_running(node: Node, session_id: str) -> None:
    deadline = time.monotonic() + 10 * TIMEOUT_SCALE
    admin = node.running.admin()
    while not admin.scalar(sql="SELECT count(*) FROM hardcharger_sessions() WHERE session_id = ? AND running",
                           parameters=[session_id]):
        assert time.monotonic() < deadline, "the statement never reached the engine"
        time.sleep(0.05)


def test_cluster_wide_views_show_every_node(launcher, pki):
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    # Any SQL, on every node, as the administrator: each node's rows carry its name.
    rows = admin.rows(sql="SELECT node_name, node_url, node_error, threads FROM hardcharger_cluster_query("
                          "'SELECT current_setting(''threads'')::INTEGER AS threads') ORDER BY node_name")
    assert [r["node_name"] for r in rows] == ["node-a", "node-b"], rows
    assert rows[0]["node_url"] == a.cluster_url and rows[1]["node_url"] == b.cluster_url
    assert all(r["node_error"] is None and r["threads"] >= 1 for r in rows), rows
    # A statement without rows: one row per node that ran it, nothing else.
    rows = admin.rows(sql="SELECT * FROM hardcharger_cluster_query('SET SESSION TimeZone = ''UTC''') ORDER BY node_name")
    assert [(r["node_name"], r["node_error"]) for r in rows] == [("node-a", None), ("node-b", None)], rows
    # Sessions of every node, by node; the asking session is among this node's.
    mine = admin.scalar(sql="SELECT HARDCHARGER_CURRENT_SESSION()")
    sessions = admin.rows(sql="SELECT node_name, session_id, username FROM hardcharger_cluster_sessions()")
    by_node = {}
    for row in sessions:
        by_node.setdefault(row["node_name"], set()).add(row["session_id"])
    assert mine in by_node["node-a"], sessions
    assert by_node.get("node-b"), "node-b answers with its sessions (at least the asking node's link)"
    # The query needs the SQL.
    assert "needs the SQL" in admin.error(sql="SELECT * FROM hardcharger_cluster_query(NULL)")["detail"]
    # Not an administrator: refused, like every server-state function.
    user = a.running.as_role(role="user", subject="pat")
    assert user.error(sql="SELECT * FROM hardcharger_cluster_sessions()")["status"] in (403, 400)


def test_a_kill_reaches_the_node_that_has_the_session(launcher, pki):
    import threading
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    victim = b.running.client().new_session()
    victim_id = victim.scalar(sql="SELECT HARDCHARGER_CURRENT_SESSION()")
    outcome = {}

    def run():
        outcome["problem"] = victim.error(sql="SELECT count(*) FROM range(10000000000) x, range(1000) y")

    worker = threading.Thread(target=run)
    worker.start()
    wait_running(b, session_id=victim_id)
    # From the other node: the running statement is visible cluster-wide (instrumentation
    # is off here, so through the sessions view), and the kill finds its node.
    rows = a.running.admin().rows(sql="SELECT node_name, running FROM hardcharger_cluster_sessions() WHERE session_id = ?",
                                  parameters=[victim_id])
    assert rows == [{"node_name": "node-b", "running": True}], rows
    a.running.admin().execute(sql=f"KILL SESSION '{victim_id}'")
    worker.join(timeout=30)
    assert not worker.is_alive(), "the killed statement kept running"
    assert outcome["problem"]["code"] in ("session_ended", "statement_cancelled"), outcome
    assert any(r.get("message") == "KILL SESSION forwarded" and r.get("node") == "node-b"
               for r in a.running.log_records()), "the forward is logged on the asking node"
    # A session nobody has: not found, after asking around.
    assert "not found" in a.running.admin().error(sql="KILL SESSION 's_nobody'")["detail"]


def test_a_cancel_reaches_the_node_that_has_the_session(launcher, pki):
    import threading
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    victim = b.running.client().new_session()
    victim_id = victim.scalar(sql="SELECT HARDCHARGER_CURRENT_SESSION()")
    outcome = {}

    def run():
        outcome["problem"] = victim.error(sql="SELECT count(*) FROM range(10000000000) x, range(1000) y")

    worker = threading.Thread(target=run)
    worker.start()
    wait_running(b, session_id=victim_id)
    assert a.running.admin().scalar(sql="SELECT hardcharger_cancel(?)", parameters=[victim_id]) is True
    worker.join(timeout=30)
    assert not worker.is_alive(), "the cancelled statement kept running"
    assert outcome["problem"]["code"] == "statement_cancelled", outcome
    # The session lives on (a cancel is not a kill), on its node.
    assert victim.scalar(sql="SELECT 1") == 1
    assert "not found" in a.running.admin().error(sql="SELECT hardcharger_cancel('s_nobody')")["detail"]


# ---- The certificates the client mints ----

def test_the_clients_certificates_make_a_cluster(launcher, tmp_path):
    """hardcharger cluster-cert: a CA and node certificates that pass a real handshake
    between two nodes, with the identity, names and key permissions they need."""
    import stat
    import subprocess
    from conftest import CLIENT_BINARY
    if not CLIENT_BINARY.exists():
        pytest.fail(reason=f"{CLIENT_BINARY} is missing: build the client first")
    cluster_id = str(uuid.uuid4())
    pki_dir = tmp_path / "pki"

    def tool(*args) -> subprocess.CompletedProcess:
        # With the loosest umask: a key file is private because of how it is created, not
        # because of what the shell happened to allow.
        loose = {"preexec_fn": lambda: os.umask(0)} if hasattr(os, "getuid") else {}
        return subprocess.run(args=[str(CLIENT_BINARY), "cluster-cert", *args], capture_output=True, text=True,
                              timeout=60, **loose)

    created = tool("create-ca", "--cluster-id", cluster_id, "--out-dir", str(pki_dir))
    assert created.returncode == 0, created.stderr
    assert "cluster_ca_cert" in created.stdout
    ca_cert, ca_key = pki_dir / "cluster-ca.pem", pki_dir / "cluster-ca.key"
    assert ca_cert.exists() and ca_key.exists()
    if hasattr(os, "getuid"):
        assert stat.S_IMODE(ca_key.stat().st_mode) == 0o600, "the CA's key is its owner's alone, whatever the umask"
    ca_subject = x509.load_pem_x509_certificate(data=ca_cert.read_bytes()).subject
    assert ca_subject.get_attributes_for_oid(NameOID.ORGANIZATION_NAME)[0].value == f"Hardcharger cluster {cluster_id}", \
        "the CA's subject names its cluster"
    # A node named after the CA's files would replace them.
    clobber = tool("create-node", "--cluster-id", cluster_id, "--node", "cluster-ca", "--ca-cert", str(ca_cert),
                   "--ca-key", str(ca_key), "--out-dir", str(pki_dir), "--overwrite")
    assert clobber.returncode != 0 and "cluster-ca" in clobber.stderr, clobber.stderr
    assert ca_key.read_text().startswith("-----BEGIN PRIVATE KEY-----")
    # Existing files stay unless asked.
    again = tool("create-ca", "--cluster-id", cluster_id, "--out-dir", str(pki_dir))
    assert again.returncode != 0 and "exists" in again.stderr and "--overwrite" in again.stderr, again.stderr
    assert tool("create-ca", "--cluster-id", cluster_id, "--out-dir", str(pki_dir), "--overwrite").returncode == 0
    # Checked inputs.
    assert "UUID" in tool("create-ca", "--cluster-id", "not-a-uuid", "--out-dir", str(pki_dir)).stderr
    assert "--node" in tool("create-node", "--cluster-id", cluster_id, "--node", "bad/name", "--ca-cert", str(ca_cert),
                            "--ca-key", str(ca_key), "--out-dir", str(pki_dir)).stderr
    assert "unknown command" in tool("revoke").stderr
    assert tool("--help").returncode == 0 and "create-node" in tool("--help").stdout

    ports = {}
    for node in ("node-a", "node-b"):
        ports[node] = free_port()
        made = tool("create-node", "--cluster-id", cluster_id, "--node", node, "--ca-cert", str(ca_cert),
                    "--ca-key", str(ca_key), "--out-dir", str(pki_dir), "--dns", "localhost", "--ip", "127.0.0.1")
        assert made.returncode == 0, made.stderr
        assert f"hardcharger://{cluster_id}/{node}" in made.stdout
        cert_path, key_path = pki_dir / f"{node}.pem", pki_dir / f"{node}.key"
        if hasattr(os, "getuid"):
            assert stat.S_IMODE(key_path.stat().st_mode) == 0o600, "a private key is its owner's alone"
        # What the certificate says, read back with another library.
        cert = x509.load_pem_x509_certificate(data=cert_path.read_bytes())
        sans = cert.extensions.get_extension_for_class(x509.SubjectAlternativeName).value
        assert sans.get_values_for_type(x509.UniformResourceIdentifier) == [f"hardcharger://{cluster_id}/{node}"]
        assert set(sans.get_values_for_type(x509.DNSName)) == {node, "localhost"}
        assert [str(a) for a in sans.get_values_for_type(x509.IPAddress)] == ["127.0.0.1"]
        eku = cert.extensions.get_extension_for_class(x509.ExtendedKeyUsage).value
        assert ExtendedKeyUsageOID.SERVER_AUTH in eku and ExtendedKeyUsageOID.CLIENT_AUTH in eku
        assert cert.issuer == x509.load_pem_x509_certificate(data=ca_cert.read_bytes()).subject
        assert cert_path.read_text().count("BEGIN CERTIFICATE") == 2, "the node's certificate, then the CA's"
    # The wrong key for the CA is refused.
    wrong = tool("create-node", "--cluster-id", cluster_id, "--node", "node-c", "--ca-cert", str(ca_cert),
                 "--ca-key", str(pki_dir / "node-a.key"), "--out-dir", str(pki_dir))
    assert wrong.returncode != 0 and "not the private key of" in wrong.stderr, wrong.stderr

    # And they work: two nodes, each other's peers, over the minted certificates.
    nodes = {}
    for node, other in (("node-a", "node-b"), ("node-b", "node-a")):
        running = launcher.start(
            args=["--cluster-id", cluster_id, "--cluster-node-name", node, "--cluster-port", str(ports[node]),
                  "--cluster-advertise-url", f"https://127.0.0.1:{ports[node]}", "--cluster-heartbeat-seconds", "1",
                  "--cluster-ca-cert", str(ca_cert), "--cluster-cert", str(pki_dir / f"{node}.pem"),
                  "--cluster-key", str(pki_dir / f"{node}.key"), "--cluster-peers", f"https://127.0.0.1:{ports[other]}"],
            env={"HARDCHARGER_SECRET_KEY": SECRET_KEY, "HARDCHARGER_LOG_FORMAT": "json"}, startup_seconds=60)
        nodes[node] = Node(running=running, cluster_port=ports[node], node_name=node, identity=True)
    assert eventually(check=lambda: alive_names(nodes["node-a"]) == {"node-a", "node-b"}), nodes["node-a"].members()
    assert eventually(check=lambda: alive_names(nodes["node-b"]) == {"node-a", "node-b"}), nodes["node-b"].members()


# ---- A cluster on one machine: hardcharger cluster init / up ----

def consecutive_free_ports(count: int) -> int:
    """Reserve every port in the lab's consecutive range across concurrent test runs."""
    assert count > 0
    base = previous = free_port()
    while previous - base + 1 < count:
        port = free_port()
        if port != previous + 1:
            base = port
        previous = port
    return base


def test_cluster_init_writes_a_lab_and_up_runs_it(launcher, tmp_path):
    import subprocess
    import sys
    import yaml
    from conftest import BINARY, CLIENT_BINARY, STOP_SIGNAL
    if not CLIENT_BINARY.exists():
        pytest.fail(reason=f"{CLIENT_BINARY} is missing: build the client first")
    lab = tmp_path / "lab"
    base = consecutive_free_ports(count=4)
    made = subprocess.run(args=[str(CLIENT_BINARY), "cluster", "init", "--dir", str(lab), "--nodes", "2",
                                "--base-port", str(base), "--no-web-ui"], capture_output=True, text=True, timeout=60)
    assert made.returncode == 0, made.stderr
    assert "hardcharger cluster up --dir" in made.stdout and "administrator: hardcharger / " in made.stdout
    # One config per node, the shared secrets in each, the ports laid out, the peers the others.
    configs = [yaml.safe_load((lab / f"node-{n}.yaml").read_text()) for n in (1, 2)]
    assert [c["port"] for c in configs] == [base, base + 2]
    assert [c["cluster_port"] for c in configs] == [base + 1, base + 3]
    assert configs[0]["admin_password"] == configs[1]["admin_password"] and len(configs[0]["admin_password"]) >= 16
    assert configs[0]["secret_key"] == configs[1]["secret_key"] and len(configs[0]["secret_key"]) == 64
    assert configs[0]["cluster_id"] == configs[1]["cluster_id"]
    assert configs[0]["cluster_peers"] == [f"https://localhost:{base + 3}"]
    # Each node says where clients reach it: a scan's shares can go straight to the client.
    assert [c["cluster_client_url"] for c in configs] == [f"http://localhost:{base}/chargewire",
                                                          f"http://localhost:{base + 2}/chargewire"]
    assert configs[1]["cluster_peers"] == [f"https://localhost:{base + 1}"]
    assert configs[0]["cluster_node_name"] == "node-1" and configs[0]["web_ui"] is False
    assert (lab / "pki" / "cluster-ca.pem").exists() and (lab / "pki" / "node-2.key").exists()
    assert (lab / "init.sql").exists()
    if hasattr(os, "getuid"):
        import stat
        assert stat.S_IMODE((lab / "node-1.yaml").stat().st_mode) == 0o600, "the config holds the password"
    # init again: refused (the files exist), unless told.
    again = subprocess.run(args=[str(CLIENT_BINARY), "cluster", "init", "--dir", str(lab)], capture_output=True, text=True, timeout=60)
    assert again.returncode != 0 and "exists" in again.stderr, again.stderr
    if sys.platform == "win32":
        pytest.skip(reason="hardcharger cluster up is not available on Windows yet")

    # up: both nodes start, find each other, and stop on the first signal.
    up = subprocess.Popen(args=[str(CLIENT_BINARY), "cluster", "up", "--dir", str(lab), "--server", str(BINARY)],
                          stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    try:
        password = configs[0]["admin_password"]
        deadline = time.monotonic() + 60 * TIMEOUT_SCALE
        token = None
        while time.monotonic() < deadline and token is None:
            assert up.poll() is None, up.stderr.read()
            try:
                response = httpx.post(url=f"http://127.0.0.1:{base}/chargewire/v1/auth/token",
                                      json={"grant_type": "password", "username": "hardcharger", "password": password},
                                      timeout=2)
                if response.status_code == 200:
                    token = response.json()["access_token"]
            except httpx.HTTPError:
                time.sleep(0.2)
        assert token, "node-1 never came up"
        from rbac import Client
        admin = Client(base_url=f"http://127.0.0.1:{base}", token=token)
        assert eventually(check=lambda: {r["node_name"] for r in admin.run(
            sql="SELECT node_name FROM hardcharger_cluster_members() WHERE alive").to_pylist()} == {"node-1", "node-2"})
        # The same token works on the other node (one secret key).
        other = Client(base_url=f"http://127.0.0.1:{base + 2}", token=token)
        assert other.run(sql="SELECT HARDCHARGER_CURRENT_SESSION() IS NOT NULL AS ok").to_pylist()[0]["ok"]
        # The nodes' pids, for whoever has to find them by hand.
        pids = dict(line.split() for line in (lab / "cluster-up.pids").read_text().splitlines())
        assert set(pids) == {"node-1", "node-2"} and all(int(p) > 0 for p in pids.values()), pids
    finally:
        # The terminal going away (a hangup) stops the lab as Ctrl-C does.
        import signal
        up.send_signal(signal.SIGHUP if hasattr(signal, "SIGHUP") else STOP_SIGNAL)
        try:
            output = up.communicate(timeout=30 * TIMEOUT_SCALE)[1]
        except subprocess.TimeoutExpired:
            up.kill()
            pytest.fail(reason="cluster up did not stop its nodes")
    assert up.returncode == 0, output
    assert "[node-1]" in output and "[node-2]" in output, output  # each node's log, prefixed
    assert "[cluster] stopped" in output, output
    assert not (lab / "cluster-up.pids").exists(), "the pids file goes with the nodes"
    # Nothing is left listening.
    for port in (base, base + 2):
        with pytest.raises(httpx.HTTPError):
            httpx.get(url=f"http://127.0.0.1:{port}/chargewire", timeout=1)


def test_cluster_up_stops_the_lab_when_a_node_stops_on_its_own(launcher, tmp_path):
    """A node that cannot start (its port taken) takes the lab down with it: half a cluster
    left running, with no way to tell, is worse than a prompt failure.

    Twelve labs: the node that fails has its cluster port open by then, and the other node signs in on
    it within milliseconds of the failure. Where that sign-in's session met the failing node while it
    let go of what the session uses, the node neither started nor stopped (one lab in three on a release
    build), and the lab waited for it for good."""
    import signal
    import socket
    import subprocess
    import sys
    from conftest import BINARY, CLIENT_BINARY
    if sys.platform == "win32":
        pytest.skip(reason="hardcharger cluster up is not available on Windows yet")
    if not CLIENT_BINARY.exists():
        pytest.fail(reason=f"{CLIENT_BINARY} is missing: build the client first")
    for round_ in range(12):
        lab = tmp_path / f"lab{round_}"
        base = consecutive_free_ports(count=4)
        made = subprocess.run(args=[str(CLIENT_BINARY), "cluster", "init", "--dir", str(lab), "--nodes", "2",
                                    "--base-port", str(base), "--no-web-ui"], capture_output=True, text=True, timeout=60)
        assert made.returncode == 0, made.stderr
        taken = socket.socket()
        taken.bind(("127.0.0.1", base + 2))  # node-2's client port
        taken.listen(1)
        up = subprocess.Popen(args=[str(CLIENT_BINARY), "cluster", "up", "--dir", str(lab), "--server", str(BINARY)],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            _, stderr = up.communicate(timeout=60 * TIMEOUT_SCALE)
        except subprocess.TimeoutExpired:
            # Nothing of the lab outlives the test: its nodes first (the lab's own list), then the lab.
            pids = lab / "cluster-up.pids"
            for line in pids.read_text().splitlines() if pids.exists() else []:
                try:
                    os.kill(int(line.split()[-1]), signal.SIGKILL)
                except (ValueError, IndexError, ProcessLookupError):
                    pass
            up.kill()
            _, stderr = up.communicate()
            pytest.fail(reason=f"lab {round_}: cluster up did not stop when node-2 could not start:\n{stderr[-3000:]}")
        finally:
            taken.close()
        assert up.returncode == 1, stderr
        assert "a node stopped on its own" in stderr and "[cluster] a node failed" in stderr, stderr
        assert not (lab / "cluster-up.pids").exists()
        with pytest.raises(httpx.HTTPError):  # node-1 did not stay up alone
            httpx.get(url=f"http://127.0.0.1:{base}/chargewire", timeout=1)


@pytest.mark.parametrize("host, listen, san", [
    ("localhost", "127.0.0.1", ("dns", "localhost")),
    ("lab.example", "0.0.0.0", ("dns", "lab.example")),
    ("192.0.2.7", "0.0.0.0", ("ip", "192.0.2.7")),
])
def test_cluster_init_host_decides_where_the_nodes_listen(tmp_path, host, listen, san):
    """--host is where peers reach the nodes: another machine's name or address makes them
    listen on every interface (the lab never formed on loopback), and an address goes into
    the certificates as one."""
    import subprocess
    import yaml
    from conftest import CLIENT_BINARY
    if not CLIENT_BINARY.exists():
        pytest.fail(reason=f"{CLIENT_BINARY} is missing: build the client first")
    lab = tmp_path / "lab"
    made = subprocess.run(args=[str(CLIENT_BINARY), "cluster", "init", "--dir", str(lab), "--nodes", "2",
                                "--host", host], capture_output=True, text=True, timeout=60)
    assert made.returncode == 0, made.stderr
    config = yaml.safe_load((lab / "node-1.yaml").read_text())
    assert config["host"] == listen
    assert config["cluster_advertise_url"] == f"https://{host}:31338"
    assert config["cluster_peers"] == [f"https://{host}:31340"]
    assert ("every interface" in made.stdout) == (listen == "0.0.0.0"), made.stdout
    cert = x509.load_pem_x509_certificate(data=(lab / "pki" / "node-1.pem").read_bytes())
    sans = cert.extensions.get_extension_for_class(x509.SubjectAlternativeName).value
    kind, value = san
    if kind == "dns":
        assert value in sans.get_values_for_type(x509.DNSName)
    else:
        assert value in [str(a) for a in sans.get_values_for_type(x509.IPAddress)]
        assert value not in sans.get_values_for_type(x509.DNSName)


# ---- Drift between nodes ----

def test_cluster_check_reports_what_differs(launcher, pki):
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin_a, admin_b = a.running.admin(), b.running.admin()
    report = admin_a.rows(sql="SELECT kind, name, status, detail FROM hardcharger_cluster_check()")
    by_item = {(r["kind"], r["name"]): r for r in report}
    assert by_item[("version", "hardcharger")]["status"] == "ok"
    assert by_item[("version", "duckdb")]["status"] == "ok"
    assert by_item[("clock", "node-a")]["status"] == "ok" and by_item[("clock", "node-b")]["status"] == "ok"
    assert by_item[("setting", "TimeZone")]["status"] == "ok"
    assert all(r["status"] == "ok" for r in report), [r for r in report if r["status"] != "ok"]
    # A secret on one node only, and a global setting changed on one node: both show, by name,
    # never with the secret's value.
    admin_b.execute(sql="CREATE SECRET drifting (TYPE s3, KEY_ID 'AKIAEXAMPLE', SECRET 'hunter2')")
    admin_b.execute(sql="SET GLOBAL TimeZone = 'Asia/Tokyo'")
    report = admin_a.rows(sql="SELECT kind, name, status, detail FROM hardcharger_cluster_check() WHERE status <> 'ok'")
    by_item = {(r["kind"], r["name"]): r for r in report}
    assert by_item[("secret", "drifting")]["status"] == "missing", report
    assert "missing on node-a" in by_item[("secret", "drifting")]["detail"]
    assert "hunter2" not in str(report) and "AKIAEXAMPLE" not in str(report)
    assert by_item[("setting", "TimeZone")]["status"] == "differs", report
    assert "node-b=Asia/Tokyo" in by_item[("setting", "TimeZone")]["detail"]
    # Creating the S3 secret autoloaded httpfs on node-b alone: real drift, reported as such.
    others = set(by_item) - {("secret", "drifting"), ("setting", "TimeZone")}
    assert all(kind == "extension" and by_item[(kind, name)]["status"] == "missing" for kind, name in others), report
    # A node that goes away is reported, not silently dropped: stop node-b and ask again
    # while its row is still alive (within five heartbeats).
    b.stop()
    report = admin_a.rows(sql="SELECT kind, name, status FROM hardcharger_cluster_check() WHERE kind = 'node'")
    assert report == [{"kind": "node", "name": "node-b", "status": "unreachable"}], report


# ---- Cluster objects: what one node makes, every node makes ----

@pytest.mark.services
def test_cluster_objects_reach_every_node_and_late_joiners(launcher, pg_store, pki, tmp_path):
    from conftest import home_env
    cluster_id = str(uuid.uuid4())
    uri = pg_store.new_database()
    # Each node its own home: a persistent secret lands in the node's own DuckDB profile.
    def env_for(node: str) -> dict:
        home = tmp_path / f"home-{node}"
        home.mkdir()
        return {**rbac_env(store_uri=uri), **home_env(home=home)}
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, env=env_for("node-a"))
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, env=env_for("node-b"))
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin_a, admin_b = a.running.admin(), b.running.admin()

    # A persistent secret, a macro, a view and an attached catalog made on
    # node-a reach node-b; a temporary macro and a temporary secret do not.
    admin_a.execute(sql="CREATE PERSISTENT SECRET shared_s3 (TYPE s3, KEY_ID 'AKIAEXAMPLE', SECRET 'hunter2', REGION 'us-east-1')")
    admin_a.execute(sql="CREATE MACRO twice(x) AS 2 * x")
    admin_a.execute(sql="CREATE VIEW forty_two AS SELECT 42 AS answer")
    admin_a.execute(sql="ATTACH ':memory:' AS scratch")
    admin_a.execute(sql="CREATE TEMP MACRO only_here(x) AS x")
    admin_a.execute(sql="CREATE SECRET temp_s3 (TYPE s3, KEY_ID 'k', SECRET 's')")
    assert eventually(check=lambda: admin_b.scalar(sql="SELECT count(*) FROM duckdb_secrets() WHERE name = 'shared_s3' AND persistent") == 1), \
        admin_b.rows(sql="SELECT * FROM hardcharger_cluster_objects()")
    def has_macro(admin) -> bool:
        try:
            return admin.scalar(sql="SELECT twice(21)") == 42
        except AssertionError:
            return False
    assert eventually(check=lambda: has_macro(admin_b)), admin_b.rows(sql="SELECT * FROM hardcharger_cluster_objects()")
    # The records apply in order, one loopback statement each: the last lands a moment later.
    assert eventually(check=lambda: admin_b.scalar(sql="SELECT count(*) FROM duckdb_views() WHERE view_name = 'forty_two'") == 1)
    assert admin_b.scalar(sql="SELECT answer FROM forty_two") == 42
    assert eventually(check=lambda: admin_b.scalar(sql="SELECT count(*) FROM duckdb_databases() WHERE database_name = 'scratch'") == 1)
    assert "only_here" in admin_b.error(sql="SELECT only_here(1)")["detail"]
    assert admin_b.scalar(sql="SELECT count(*) FROM duckdb_secrets() WHERE name = 'temp_s3'") == 0
    # The log says what, where and by whom, never the statement; node-b applied all of it. (A
    # batch of records lands in the log once all of it has applied: the ATTACH's last step, this
    # node taking up the attached catalog's names in the access-control store, a moment after
    # the catalog shows.)
    assert eventually(check=lambda: admin_b.scalar(sql="SELECT count(*) FROM hardcharger_cluster_objects()") >= 4)
    log = admin_b.rows(sql="SELECT seq, kind, name, created_by, origin_node, applied, error FROM hardcharger_cluster_objects() ORDER BY seq")
    assert [(r["kind"], r["name"]) for r in log] == [("secret", "shared_s3"), ("macro", "twice"), ("view", "forty_two"),
                                                      ("catalog", "scratch")], log
    assert all(r["applied"] and r["error"] is None and r["origin_node"] == "node-a" and r["created_by"] == a.running.username for r in log), log
    assert "hunter2" not in str(log) and "AKIAEXAMPLE" not in str(log)
    # The replay on node-b was not recorded again: node-a's log has the same four rows (as node-a
    # has read the log: its own records too come back on its next read, a moment later on a busy
    # machine).
    count_a = lambda: admin_a.scalar(sql="SELECT count(*) FROM hardcharger_cluster_objects()")  # noqa: E731
    assert eventually(check=lambda: count_a() >= 4), admin_a.rows(sql="SELECT * FROM hardcharger_cluster_objects()")
    assert count_a() == 4
    # The store holds the statements encrypted: no secret in clear on the wire to PostgreSQL.
    import psycopg
    with psycopg.connect(conninfo=uri) as pg:
        payloads = [row[0] for row in pg.execute(query="SELECT payload FROM hardcharger_cluster.objects").fetchall()]
    assert len(payloads) == 4 and all(p.startswith("v1:") and "hunter2" not in p and "CREATE" not in p for p in payloads)
    # The drift report agrees the nodes match (the secret and the catalog), once
    # node-a's temporary secret, which is its own by design, is gone.
    admin_a.execute(sql="DROP SECRET temp_s3")
    drift = admin_a.rows(sql="SELECT kind, name, status FROM hardcharger_cluster_check() WHERE status <> 'ok' AND kind <> 'extension'")
    assert drift == [], drift
    # A drop reaches the other node too.
    admin_b.execute(sql="DROP PERSISTENT SECRET shared_s3")
    admin_b.execute(sql="DROP MACRO twice")
    assert eventually(check=lambda: admin_a.scalar(sql="SELECT count(*) FROM duckdb_secrets() WHERE name = 'shared_s3'") == 0)
    assert eventually(check=lambda: not has_macro(admin_a))
    # (node-b's log has the two drops as its own records once it reads them back; nothing
    # was recorded twice.)
    assert eventually(check=lambda: admin_b.scalar(sql="SELECT count(*) FROM hardcharger_cluster_objects()") == 6)
    # A node that joins later gets everything, in order: the view and the catalog, not the
    # dropped secret and macro.
    c = start_node(launcher, cluster_id=cluster_id, node_name="node-c", pki=pki, env=env_for("node-c"))
    admin_c = c.running.admin()
    where = admin_c.rows(sql="SELECT database_name, schema_name, view_name FROM duckdb_views() WHERE NOT internal")
    assert admin_c.scalar(sql="SELECT count(*) FROM duckdb_views() WHERE view_name = 'forty_two'") == 1, \
        (where, admin_c.scalar(sql="SELECT current_catalog() || '.' || current_schema()"),
         admin_c.rows(sql="SELECT seq, kind, name, applied, error FROM hardcharger_cluster_objects()"))
    assert admin_c.scalar(sql="SELECT answer FROM forty_two") == 42
    assert admin_c.scalar(sql="SELECT count(*) FROM duckdb_secrets() WHERE name = 'shared_s3'") == 0
    assert "twice" in admin_c.error(sql="SELECT twice(1)")["detail"]
    applied = [r for r in c.running.log_records() if r.get("message") == "cluster: applied the cluster's objects"]
    assert applied and applied[0]["records"] == "6", applied


@pytest.mark.services
def test_cluster_objects_made_at_the_same_time_are_all_recorded(launcher, pg_store, pki):
    """Eight sessions each make twenty-five macros at once on node-a: every one is in the
    log and reaches node-b. (The store's one connection took one caller at a time; the
    others' records were lost with "connection has an open result".)"""
    import threading
    cluster_id = str(uuid.uuid4())
    uri = pg_store.new_database()
    env = rbac_env(store_uri=uri)
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, env=env)
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, env=env)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    problems = []

    def make(t: int) -> None:
        try:
            admin = a.running.admin()
            for i in range(25):
                admin.execute(sql=f"CREATE OR REPLACE MACRO cm_{t}_{i}() AS {i}")
        except Exception as e:  # noqa: BLE001
            problems.append(repr(e))

    workers = [threading.Thread(target=make, args=(t,)) for t in range(8)]
    for w in workers:
        w.start()
    for w in workers:
        w.join()
    assert problems == [], problems
    import psycopg
    with psycopg.connect(conninfo=uri) as pg:
        assert pg.execute(query="SELECT count(*) FROM hardcharger_cluster.objects").fetchone()[0] == 200
    admin_a, admin_b = a.running.admin(), b.running.admin()
    recorded = "SELECT count(*) FROM hardcharger_cluster_objects() WHERE kind = 'macro'"
    assert eventually(check=lambda: admin_a.scalar(sql=recorded) == 200), admin_a.scalar(sql=recorded)
    assert not any("cluster object not recorded" in r.get("message", "") for r in a.running.log_records())
    macros = "SELECT count(DISTINCT function_name) FROM duckdb_functions() WHERE function_name LIKE 'cm_%'"
    assert eventually(check=lambda: admin_b.scalar(sql=macros) == 200, timeout=60), admin_b.scalar(sql=macros)
    assert admin_b.scalar(sql="SELECT cm_7_24()") == 24


@pytest.mark.services
def test_a_replayed_view_keeps_its_grants_and_its_owner(launcher, pg_store, pki):
    """A node replays another node's views as the administrator, on joining and on each
    heartbeat. The shared store already has the first node's records: the replay used to
    write them again, which dropped every grant made on the view since (a fresh name forgets
    what an earlier object left) and made a user's view the system's."""
    from rbac import mint

    cluster_id = str(uuid.uuid4())
    env = rbac_env(store_uri=pg_store.new_database())
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, env=env)
    admin = a.running.admin()
    for sql in ["CREATE VIEW v_admin AS SELECT range AS x FROM range(5)",
                # Made, dropped and made again: the replayed DROP forgets nothing either.
                "CREATE VIEW v_again AS SELECT 1 AS x", "DROP VIEW v_again", "CREATE VIEW v_again AS SELECT range AS x FROM range(3)",
                "CREATE ROLE readers", "CREATE USER vic", "CREATE USER uma", "CREATE ROLE makers",
                "GRANT SELECT ON v_admin TO readers", "GRANT SELECT ON v_again TO readers", "GRANT readers TO USER vic",
                "GRANT makers TO USER uma", "GRANT CREATE VIEW ON SCHEMA main TO makers"]:
        admin.execute(sql=sql)
    a.running.client(token=mint(user="uma")).new_session().execute(sql="CREATE VIEW v_user AS SELECT range AS x FROM range(4)")

    def records():
        return sorted((r["grantee"], r["privilege"], r["object_name"]) for r in admin.rows(
            sql="SELECT grantee, privilege, object_name FROM hardcharger_grants() WHERE object_name LIKE 'v\\_%' ESCAPE '\\'"))

    before = records()
    assert before == [("readers", "SELECT", "v_admin"), ("readers", "SELECT", "v_again"), ("uma", "OWNERSHIP", "v_user")]
    # node-b joins after all of it, and replays every record.
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, env=env)
    assert eventually(check=lambda: alive_names(a) == alive_names(b) == {"node-a", "node-b"}, timeout=30)
    admin_b = b.running.admin()
    assert eventually(check=lambda: admin_b.rows(
        sql="SELECT count(*) AS n, bool_and(applied) AS ok FROM hardcharger_cluster_objects()") == [{"n": 5, "ok": True}],
        timeout=30)
    assert records() == before
    for node in (a, b):
        vic = node.running.client(token=mint(user="vic")).new_session()

        def reads(session=vic) -> bool:
            try:
                return len(session.rows(sql="SELECT * FROM v_admin")) == 5
            except Exception:  # noqa: BLE001 (node-b sees the users with its next look at the store)
                return False

        assert eventually(check=reads, timeout=15), node.node_name
        assert len(vic.rows(sql="SELECT * FROM v_again")) == 3, node.node_name


@pytest.mark.services
def test_a_replay_that_fails_is_reported_and_tried_again(launcher, pg_store, pki):
    """A view over a table only node-a has fails to replay on node-b: the log says so
    (it used to say "applied" because the error contained "does not exist"), and once the
    table exists on node-b the record is applied on a later try."""
    cluster_id = str(uuid.uuid4())
    env = rbac_env(store_uri=pg_store.new_database())
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, env=env)
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, env=env)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin_a, admin_b = a.running.admin(), b.running.admin()
    admin_a.execute(sql="CREATE TABLE only_on_a (i INTEGER)")
    admin_a.execute(sql="CREATE VIEW over_local AS SELECT * FROM only_on_a")

    def record():
        rows = admin_b.rows(sql="SELECT applied, error FROM hardcharger_cluster_objects() WHERE name = 'over_local'")
        return rows[0] if rows else None

    assert eventually(check=lambda: record() is not None and not record()["applied"]), record()
    assert "only_on_a" in record()["error"], record()
    assert "over_local" in admin_b.error(sql="SELECT * FROM over_local")["detail"]
    # A DROP of what is not there, or a CREATE of what is, still counts as applied: the
    # error names the object itself.
    admin_a.execute(sql="CREATE MACRO settled_m() AS 1")
    admin_b.execute(sql="CREATE MACRO settled_m() AS 1")  # before the replay lands, most likely
    assert eventually(check=lambda: admin_b.rows(
        sql="SELECT applied FROM hardcharger_cluster_objects() WHERE name = 'settled_m' AND origin_node = 'node-a'") == [{"applied": True}])
    # The missing table arrives on node-b: the failed record applies on a later try.
    admin_b.execute(sql="CREATE TABLE only_on_a (i INTEGER)")
    assert eventually(check=lambda: record()["applied"], timeout=40), record()
    assert record()["error"] is None
    assert admin_b.scalar(sql="SELECT count(*) FROM over_local") == 0


def test_a_kept_link_that_idled_out_is_remade(launcher, pki):
    """A cluster-wide call after the node's own link sat idle past the session timeout
    works at once (the first one used to fail with "session not found")."""
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    args = ["--session-idle-timeout", "2"]
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, cluster_port=port_a,
                   peers=[f"https://127.0.0.1:{port_b}"], args=args)
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b,
                   peers=[f"https://127.0.0.1:{port_a}"], args=args)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    query = "SELECT node_name, node_error FROM hardcharger_cluster_query('SELECT 1 AS one') ORDER BY node_name"
    first = admin.rows(sql=query)
    assert [r["node_error"] for r in first] == [None, None], first
    time.sleep(6)  # past the idle timeout and the sweep that enforces it
    admin = a.running.admin()  # the test's own session idled out too
    again = admin.rows(sql=query)
    assert [r["node_error"] for r in again] == [None, None], again
    assert [r["node_name"] for r in again] == ["node-a", "node-b"]


def test_a_renewed_node_certificate_is_served_without_a_restart(launcher, pki):
    """The node's certificate and key are replaced on disk (a renewal, the chart's
    cluster.regenerateCertificates, cert-manager): within a few seconds the cluster port
    presents the new certificate to new connections, with no restart. (The server used to
    reload on a CRL change only.)"""
    cluster_id = str(uuid.uuid4())
    port_b = free_port()
    node = start_node(launcher=launcher, cluster_id=cluster_id, node_name="node-a", pki=pki,
                      peers=[f"https://127.0.0.1:{port_b}"])
    cert_path, key_path = node.identity

    def served_serial() -> int:
        import socket
        context = pki.context()
        with socket.create_connection(("127.0.0.1", node.cluster_port), timeout=10) as raw:
            with context.wrap_socket(raw, server_hostname="localhost") as tls:
                return x509.load_der_x509_certificate(data=tls.getpeercert(binary_form=True)).serial_number

    before = served_serial()
    assert before == x509.load_pem_x509_certificate(data=cert_path.read_bytes()).serial_number
    # Renewed in place: the same names, a new key and serial, under the same CA.
    time.sleep(1.1)  # a modification time the file system tells apart
    pki.node(cluster_id=cluster_id, node_name="node-a", uri_scheme="HardCharger")
    after = x509.load_pem_x509_certificate(data=cert_path.read_bytes()).serial_number
    assert after != before
    assert eventually(check=lambda: served_serial() == after, timeout=30), (before, after, served_serial())
    # And the node still works as itself: a second node joins it over the renewed certificate.
    other = start_node(launcher=launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b,
                       peers=[node.cluster_url])
    assert eventually(check=lambda: alive_names(other) == {"node-a", "node-b"}), other.members()
    assert eventually(check=lambda: alive_names(node=node) == {"node-a", "node-b"}), node.members()
    assert any(r.get("message", "").startswith("reloaded the TLS files") for r in node.running.log_records()), \
        [r.get("message") for r in node.running.log_records() if "TLS" in r.get("message", "")]


# ---- Node certificates that carry the node's name as their CN ----

def test_a_node_certificate_may_carry_its_name_as_the_cn(launcher, pki):
    """cluster_identity_source: subject_cn, for issuers that write no URI SAN (Helm's own
    certificate functions): the CN is the node's name, the cluster CA alone says which cluster."""
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()

    def cn_cert(node: str):
        return pki.issue(file_name=f"cn-{node}", sans=[x509.DNSName("localhost"), x509.IPAddress(ipaddress.ip_address("127.0.0.1"))])

    nodes = {}
    for node, port, peer in (("node-a", port_a, port_b), ("node-b", port_b, port_a)):
        cert = cn_cert(node)
        # The CN is the file name the helper gives: cn-<node>; so the node is named cn-<node>.
        running = launcher.start(
            args=["--cluster-id", cluster_id, "--cluster-node-name", f"cn-{node}", "--cluster-port", str(port),
                  "--cluster-advertise-url", f"https://127.0.0.1:{port}", "--cluster-heartbeat-seconds", "1",
                  "--cluster-ca-cert", str(pki.ca_path), "--cluster-cert", str(cert[0]), "--cluster-key", str(cert[1]),
                  "--cluster-identity-source", "subject_cn", "--cluster-peers", f"https://127.0.0.1:{peer}"],
            env={"HARDCHARGER_SECRET_KEY": SECRET_KEY, "HARDCHARGER_LOG_FORMAT": "json"}, startup_seconds=60)
        nodes[node] = Node(running=running, cluster_port=port, node_name=f"cn-{node}", identity=cert)
    a = nodes["node-a"]
    assert eventually(check=lambda: alive_names(a) == {"cn-node-a", "cn-node-b"}), a.members()
    # A URI-identity certificate is refused on such a cluster port: its CN is not a node's name.
    uri_cert = pki.node(cluster_id=cluster_id, node_name="node-c")
    with httpx.Client(verify=pki.context(identity=uri_cert), timeout=30) as http:
        response = http.post(url=f"{a.cluster_url}/chargewire/v1/auth/token", json={"grant_type": "client_certificate"})
        assert response.status_code == 200, response.text  # its CN "node-c" is a plausible node name
    bad = pki.issue(file_name="not a node", sans=[x509.DNSName("localhost")])
    with httpx.Client(verify=pki.context(identity=bad), timeout=30) as http:
        response = http.post(url=f"{a.cluster_url}/chargewire/v1/auth/token", json={"grant_type": "client_certificate"})
        assert response.status_code == 401 and "not a node's name" in response.json()["detail"], response.text


def test_a_node_in_its_own_peer_list_is_itself(launcher, pki):
    """One peer list for every node (a chart hands each pod the whole StatefulSet): a node's
    own URL is skipped, so it shows up once, as itself."""
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    everyone = [f"https://127.0.0.1:{port_a}", f"https://127.0.0.1:{port_b}"]
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, cluster_port=port_a, peers=everyone)
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b, peers=everyone)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"} and alive_names(b) == {"node-a", "node-b"}), (a.members(), b.members())
    members = a.members()
    assert [m["node_name"] for m in members] == ["node-a", "node-b"], members
    assert [m["source"] for m in members] == ["self", "peer"], members


def test_a_token_for_the_nodes_work_is_taken_only_with_this_clusters_id(launcher):
    """A token with a claim only the nodes use for one another's work (cluster_node), signed with the shared
    key, opens a session on the cluster port only when it names this cluster: without a cluster id, or with
    another cluster's, it is refused; a plain user's token without one still works on the client port."""
    import jwt

    from chargewire_client import Client

    def token(**claims) -> str:
        now = datetime.datetime.now(tz=datetime.UTC)
        return jwt.encode(payload={"iss": "hardcharger", "sub": "hardcharger", "role": "admin", "iat": now,
                                   "exp": now + datetime.timedelta(minutes=10), **claims},
                          key=SECRET_KEY, algorithm="HS256")

    cluster_id, a, b = two_nodes(launcher, pki=None)
    try:
        def opens(**claims):
            return Client(base_url=a.cluster_url, token=token(cluster_node="node-b", **claims)).open_session()

        assert opens(cluster_id=cluster_id).status_code == 201
        for claims in [{}, {"cluster_id": str(uuid.uuid4())}, {"cluster_id": ""}]:
            refused = opens(**claims)
            assert refused.status_code == 401 and "not for this cluster" in refused.text, (claims, refused.text)
        a.running.client(token=token()).new_session().rows(sql="SELECT 1 AS one")
    finally:
        a.stop()
        b.stop()
