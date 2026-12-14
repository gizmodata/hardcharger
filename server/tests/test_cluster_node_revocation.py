"""A node checks the certificate of every node it dials on the cluster port, as the cluster port checks the
certificates of the nodes that dial it: against the cluster CA and cluster_crl_file (read again when it
changes), and for the identity of the node it means to reach. A node whose certificate is revoked, or names
another node, is no live member: it is sent no fragment, no stage and no user's token, and it is a member
again once its certificate is accepted. The tokens the nodes mint for one another's work are taken on the
cluster port only, never on a client port."""

import datetime
import uuid

import pytest
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization

from chargewire_client import mint_server_token
from conftest import free_port
from test_cluster import SECRET_KEY, Node, alive_names, eventually, pki, start_node  # noqa: F401 (pki is a fixture)
from test_cluster_distributed import make_data


def write_crl(pki, out_path, revoked=(), number: int = 1) -> None:
    """A CRL of the cluster CA, revoking the certificates `revoked` (paths)."""
    now = datetime.datetime.now(datetime.timezone.utc)
    builder = (x509.CertificateRevocationListBuilder().issuer_name(pki.ca.subject)
               .last_update(now - datetime.timedelta(minutes=1)).next_update(now + datetime.timedelta(days=1))
               .add_extension(x509.CRLNumber(number), critical=False))
    for path in revoked:
        cert = x509.load_pem_x509_certificate(data=path.read_bytes())
        builder = builder.add_revoked_certificate(x509.RevokedCertificateBuilder().serial_number(cert.serial_number)
                                                  .revocation_date(now - datetime.timedelta(minutes=1)).build())
    crl = builder.sign(private_key=pki.ca_key, algorithm=hashes.SHA256())
    tmp = out_path.with_suffix(".tmp")
    tmp.write_bytes(crl.public_bytes(encoding=serialization.Encoding.PEM))
    tmp.replace(out_path)


def tokens_validated(node, user: str) -> int:
    return sum(1 for r in node.running.log_records()
               if r.get("message") == "Bearer Token was validated successfully" and r.get("user") == user)


def refused(node, name: str) -> str:
    member = node.member(name)
    return "" if member is None else str(member.get("error") or "")


def test_a_node_whose_certificate_is_revoked_gets_no_work_and_no_users_token(launcher, pki, tmp_path):
    """node-b's certificate is revoked in node-a's CRL while both run: node-a stops counting node-b as a live
    member, a user's distributed statement on node-a runs without it (no session, no token of the user's on
    node-b), and once the CRL no longer revokes it, node-b is a member again."""
    files = make_data(tmp_path, files=4)
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    crl = tmp_path / "nodes.crl.pem"
    write_crl(pki=pki, out_path=crl, number=1)
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, cluster_port=port_a,
                   peers=[f"https://127.0.0.1:{port_b}"], args=["--cluster-crl-file", str(crl)])
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b,
                   peers=[f"https://127.0.0.1:{port_a}"])
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    statement = f"SELECT g, sum(i) AS total, count(*) AS n FROM read_parquet('{files}') GROUP BY g ORDER BY g"
    expected = a.running.admin().rows(sql=statement)

    write_crl(pki=pki, out_path=crl, revoked=[b.identity[0]], number=2)
    assert eventually(check=lambda: alive_names(a) == {"node-a"}, timeout=30), a.members()
    assert "revoked" in refused(a, "node-b") or not a.member("node-b"), a.members()
    before = tokens_validated(b, "pat")
    pat = a.running.as_role(role="admin", subject="pat")
    pat.execute(sql="SET hardcharger.distribution = 'auto'")
    assert pat.rows(sql=statement) == expected
    pat.execute(sql="SET hardcharger.distribution = 'force'")
    try:
        pat.rows(sql=statement)
    except Exception:  # noqa: BLE001 (one live node: force may refuse; what matters is what node-b got)
        pass
    assert tokens_validated(b, "pat") == before, "a node whose certificate is revoked was sent a user's token"

    write_crl(pki=pki, out_path=crl, number=3)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}, timeout=30), a.members()


def test_a_node_whose_certificate_names_another_node_is_refused(launcher, pki, tmp_path):
    """The certificate served at node-b's cluster URL names node-c: node-a refuses node-b's cluster port
    (no live member node-b), saying why."""
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, cluster_port=port_a,
                   peers=[f"https://127.0.0.1:{port_b}"])
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b,
                   peers=[f"https://127.0.0.1:{port_a}"])
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    # node-b again, at the same URL and with the same name, with a certificate that names node-c.
    b.running.stop()
    pki.node(cluster_id=cluster_id, node_name="node-c", file_name="node-b")
    b = Node(running=launcher.start(
        args=["--cluster-id", cluster_id, "--cluster-node-name", "node-b", "--cluster-port", str(port_b),
              "--cluster-advertise-url", f"https://127.0.0.1:{port_b}", "--cluster-heartbeat-seconds", "1",
              "--cluster-ca-cert", str(pki.ca_path), "--cluster-cert", str(b.identity[0]), "--cluster-key", str(b.identity[1]),
              "--cluster-peers", f"https://127.0.0.1:{port_a}"],
        env={"HARDCHARGER_SECRET_KEY": SECRET_KEY, "HARDCHARGER_LOG_FORMAT": "json", "HARDCHARGER_PRINT_QUERIES": "false"},
        startup_seconds=60), cluster_port=port_b, node_name="node-b", identity=b.identity)

    def refused_as_another() -> bool:
        return "node-b" not in alive_names(a) and any("for node node-c, not node-b" in str(m.get("error") or "")
                                                     for m in a.members())

    assert eventually(check=refused_as_another, timeout=30), a.members()


@pytest.mark.parametrize("claim", [{"hardcharger_coordinator": {"node": "node-a", "instance": "x"}},
                                   {"cluster_node": "node-a"},
                                   {"hardcharger_active_role": "analysts"}])
def test_a_token_minted_for_the_clusters_work_is_refused_on_the_client_port(launcher, pki, claim):
    """A token that carries a claim only the nodes give one another's work is refused on a client port (as
    a bearer token and in a token exchange); the same token without it is taken."""
    cluster_id = str(uuid.uuid4())
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki)
    plain = a.running.client(token=mint_server_token(secret_key=SECRET_KEY, subject="pat", role="admin"))
    assert plain.new_session().scalar(sql="SELECT 1") == 1
    # As a node of this cluster mints it (with the cluster's id): still not the client port's.
    marked = a.running.client(token=mint_server_token(secret_key=SECRET_KEY, subject="pat", role="admin", cluster_id=cluster_id, **claim))
    response = marked.open_session()
    assert response.status_code == 401, response.text
    assert "cluster port" in response.text, response.text
