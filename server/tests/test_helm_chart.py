"""The Helm chart (helm/hardcharger): it renders a cluster whose every node option is one
the server knows, a certificate per node with the node's name as its CN, the CA's key in a
Secret no pod mounts, and the peer list or the store as the membership."""

import base64
import json
import re
import pathlib
import shutil
import subprocess

import pytest
import yaml
from cryptography import x509

from conftest import BASH, BINARY

CHART = pathlib.Path(__file__).resolve().parents[2] / "helm" / "hardcharger"
pytestmark = pytest.mark.helm


def helm(*args: str) -> str:
    binary = shutil.which("helm")
    if binary is None:
        pytest.fail(reason="helm is missing: install it (brew install helm) to test the chart")
    done = subprocess.run(args=[binary, *args], capture_output=True, text=True, timeout=120)
    assert done.returncode == 0, done.stderr
    return done.stdout


def render(*sets: str) -> dict[str, list[dict]]:
    out = helm("template", "demo", str(CHART), "--namespace", "lakes", *[a for s in sets for a in ("--set", s)])
    rendered: dict[str, list[dict]] = {}
    for document in yaml.safe_load_all(out):
        if document:
            rendered.setdefault(document["kind"], []).append(document)
    return rendered


def env_of(statefulset: dict) -> dict[str, str | dict]:
    container = statefulset["spec"]["template"]["spec"]["containers"][0]
    return {e["name"]: e.get("value", e.get("valueFrom")) for e in container["env"]}


def test_duckdb_settings_are_passed_to_each_pod():
    chart = render("server.duckdb.threads=4", "server.duckdb.preserve_insertion_order=false")
    env = env_of(statefulset=chart["StatefulSet"][0])
    assert env["HARDCHARGER_DUCKDB_THREADS"] == "4"
    assert env["HARDCHARGER_DUCKDB_PRESERVE_INSERTION_ORDER"] == "false"


def test_values_file_preserves_scalar_environment_settings(tmp_path):
    # Helm can load numbers from YAML as floats even when --set would give an integer.
    values = tmp_path / "settings.yaml"
    values.write_text(data="""server:
  extraEnv:
    MAX_INGEST_MESSAGE_BYTES: 134217728
    MAX_SESSIONS: "000123"
  duckdb:
    ordered_aggregate_threshold: 1000000
    memory_limit: 107374182400
    index_scan_percentage: 0.0025
    temp_directory: "000123"
    preserve_insertion_order: false
""", encoding="utf-8")
    out = helm("template", "demo", str(object=CHART), "--values", str(object=values),
               "--show-only", "templates/statefulset.yaml")
    env = env_of(statefulset=yaml.safe_load(stream=out))
    ingest_limit = env["HARDCHARGER_MAX_INGEST_MESSAGE_BYTES"]
    assert re.fullmatch(pattern=r"-?\d+", string=ingest_limit)
    assert ingest_limit == "134217728"
    assert env["HARDCHARGER_MAX_SESSIONS"] == "000123"
    assert env["HARDCHARGER_DUCKDB_ORDERED_AGGREGATE_THRESHOLD"] == "1000000"
    assert env["HARDCHARGER_DUCKDB_MEMORY_LIMIT"] == "107374182400"
    assert env["HARDCHARGER_DUCKDB_INDEX_SCAN_PERCENTAGE"] == "0.0025"
    assert env["HARDCHARGER_DUCKDB_TEMP_DIRECTORY"] == "000123"
    assert env["HARDCHARGER_DUCKDB_PRESERVE_INSERTION_ORDER"] == "false"


def test_quickstart_is_opt_in():
    chart = render()
    assert len(chart["StatefulSet"]) == 1 and len(chart["Service"]) == 2
    server = chart["StatefulSet"][0]
    assert "initContainers" not in server["spec"]["template"]["spec"]
    assert "HARDCHARGER_RBAC_STORE_URI" not in env_of(statefulset=server)
    assert "roles.sql" not in chart["ConfigMap"][0]["data"]
    assert all(obj["metadata"]["name"] != "demo-hc-quickstart" for obj in chart["Secret"])


def test_quickstart_adds_private_services_and_mounts_only_the_startup_sql():
    helm("lint", str(object=CHART), "--set", "quickstart.enabled=true")
    chart = render("quickstart.enabled=true", "quickstart.postgres.size=3Gi", "quickstart.minio.size=7Gi")
    sets = {obj["metadata"]["name"]: obj["spec"] for obj in chart["StatefulSet"]}
    services = {obj["metadata"]["name"]: obj["spec"] for obj in chart["Service"]}
    assert set(sets) == {"demo-hardcharger", "demo-hc-pg", "demo-hc-s3"}
    server = sets["demo-hardcharger"]
    env = env_of(statefulset={"spec": server})
    secret_name = "demo-hc-quickstart"
    assert env["HARDCHARGER_RBAC_STORE_URI"] == {
        "secretKeyRef": {"name": secret_name, "key": "HARDCHARGER_RBAC_STORE_URI"}
    }
    assert "HARDCHARGER_CLUSTER_PEERS" not in env
    assert set(chart["ConfigMap"][0]["data"]) == {"roles.sql"}
    pod = server["template"]["spec"]
    startup = next(volume["secret"] for volume in pod["volumes"] if volume["name"] == "init-sql")
    assert startup["secretName"] == secret_name
    assert startup["items"] == [{"key": "init.sql", "path": "init.sql"}]
    bootstrap = pod["initContainers"]
    assert [item["name"] for item in bootstrap] == ["wait-for-catalog", "create-bucket"]
    images = [item["image"] for item in bootstrap]
    for name, size in (("demo-hc-pg", "3Gi"), ("demo-hc-s3", "7Gi")):
        spec = sets[name]
        assert spec["volumeClaimTemplates"][0]["spec"]["resources"]["requests"]["storage"] == size
        images.append(spec["template"]["spec"]["containers"][0]["image"])
        assert services[name]["clusterIP"] == "None"
        assert services[name]["selector"] == spec["template"]["metadata"]["labels"]
        assert services[name]["selector"] != server["selector"]["matchLabels"]
    assert all(re.fullmatch(pattern=r".+@sha256:[0-9a-f]{64}", string=image) for image in images)
    private = next(obj["data"] for obj in chart["Secret"] if obj["metadata"]["name"] == secret_name)
    startup_sql = base64.b64decode(s=private["init.sql"]).decode(encoding="utf-8")
    assert all(part in startup_sql for part in ("ATTACH 'ducklake:shared_lake' AS lake", "USE lake", "s3://lake/"))
    # Check for accidental plaintext exposure without logging generated values.
    public = json.dumps(obj={kind: items for kind, items in chart.items() if kind != "Secret"})
    assert all(base64.b64decode(s=value).decode(encoding="utf-8") not in public for value in private.values())


@pytest.mark.parametrize(argnames="setting", argvalues=[
    "rbacStore.existingSecret=external", "rbacStore.uri=external", "rbacStore.shared=true",
    "server.extraEnv.RBAC_STORE_URI=external", "server.extraEnv.INIT_SQL_COMMANDS_FILE=external",
    "quickstart.minio.image=unversioned", "quickstart.postgres.image=unversioned",
    "quickstart.minio.clientImage=unversioned",
])
def test_quickstart_refuses_conflicting_settings_and_unpinned_images(setting):
    result = subprocess.run(args=["helm", "template", "demo", str(object=CHART), "--set",
                                  f"quickstart.enabled=true,{setting}"], capture_output=True, text=True, timeout=60)
    assert result.returncode != 0 and "quickstart" in result.stderr


def test_the_chart_is_versioned_as_the_server():
    """The chart is released with the server under the server's version, and its default image
    is that release's (a stale appVersion installed a server without distributed query)."""
    root = CHART.parents[1]
    version = subprocess.run(args=[BASH, str(root / ".github" / "scripts" / "release.sh"), "version"],
                             capture_output=True, text=True, check=True, timeout=30).stdout.strip()
    chart = yaml.safe_load((CHART / "Chart.yaml").read_text())
    assert (chart["version"], str(chart["appVersion"])) == (version, version)
    values = yaml.safe_load((CHART / "values.yaml").read_text())
    assert values["image"]["tag"] == ""
    image = render()["StatefulSet"][0]["spec"]["template"]["spec"]["containers"][0]["image"]
    assert image == f"ghcr.io/gizmodata/hardcharger:{version}"


def test_the_chart_lints():
    helm("lint", str(CHART))


def test_every_server_option_the_chart_sets_exists():
    """A HARDCHARGER_* variable the server doesn't know is a usage error at startup (exit 2)
    on every pod; the chart must only ever set the server's own options."""
    options = json.loads(subprocess.run(args=[str(BINARY), "--print-options-json"], capture_output=True, text=True,
                                        timeout=30).stdout)
    known = {o["env"] for o in options["options"]}
    env = env_of(render("server.extraEnv.MAX_SESSIONS=5")["StatefulSet"][0])
    unknown = {name for name in env if name.startswith("HARDCHARGER_") and name not in known}
    assert not unknown, unknown
    assert env["HARDCHARGER_MAX_SESSIONS"] == "5"
    # An integer option must render as a whole number: Helm hands a large YAML number to a
    # template as a float, and `{{ 1000000 | quote }}` is "1e+06", which the server refuses
    # at startup (found live on a kind cluster, 2026-11-04). The chart pipes them through int64.
    integer_options = {o["env"] for o in options["options"] if o["type"] == "integer"}
    for name, value in env.items():
        if name in integer_options and not value.startswith("$("):
            assert re.fullmatch(r"-?\d+", value), (name, value)
    # (A value over a million: 64 MiB, the chart's default Bloom filter ceiling.)
    assert env["HARDCHARGER_CLUSTER_EXCHANGE_BLOOM_MAX_BYTES"] == "67108864"


def test_scratch_volume_and_certificate_regeneration():
    """The scratch space is an emptyDir (staged rows spill there, never into the container's
    layer), and a renewal upgrade restarts the pods through an annotation that only then exists."""
    sts = render()["StatefulSet"][0]
    pod = sts["spec"]["template"]
    volumes = {v["name"]: v for v in pod["spec"]["volumes"]}
    assert "emptyDir" in volumes["scratch"] and "sizeLimit" not in volumes["scratch"]["emptyDir"], volumes["scratch"]
    mounts = {m["name"]: m for m in pod["spec"]["containers"][0]["volumeMounts"]}
    assert mounts["scratch"]["mountPath"] == "/tmp"
    assert "certificates/regenerated" not in pod["metadata"]["annotations"]
    sts = render("server.scratchVolume.sizeLimit=20Gi", "cluster.regenerateCertificates=true")["StatefulSet"][0]
    pod = sts["spec"]["template"]
    volumes = {v["name"]: v for v in pod["spec"]["volumes"]}
    assert volumes["scratch"]["emptyDir"]["sizeLimit"] == "20Gi"
    assert pod["metadata"]["annotations"]["certificates/regenerated"] == "1"
    sts = render("server.scratchVolume.enabled=false")["StatefulSet"][0]
    assert "scratch" not in {v["name"] for v in sts["spec"]["template"]["spec"]["volumes"]}


@pytest.mark.parametrize(argnames="nodes", argvalues=[1, 3])
def test_client_service_keeps_sessions_on_the_first_worker(nodes):
    rendered = render(f"cluster.nodes={nodes}")
    sts = rendered["StatefulSet"][0]
    name = sts["metadata"]["name"]
    services = {s["metadata"]["name"]: s["spec"] for s in rendered["Service"]}
    client = services[name]
    labels = sts["spec"]["selector"]["matchLabels"]
    assert services[sts["spec"]["serviceName"]]["selector"] == labels
    if nodes == 1:
        assert client["selector"] == labels
        assert client["sessionAffinity"] == "ClientIP"
    else:
        assert client["selector"] == {**labels, "statefulset.kubernetes.io/pod-name": f"{name}-0"}
        assert "sessionAffinity" not in client


def test_a_generated_cluster_renders_a_node_certificate_per_pod():
    rendered = render("cluster.nodes=3")
    sts = rendered["StatefulSet"][0]
    assert sts["spec"]["replicas"] == 3 and sts["spec"]["serviceName"] == "demo-hardcharger-nodes"
    env = env_of(sts)
    assert env["HARDCHARGER_CLUSTER_NODE_NAME"] == "$(POD_NAME)"
    assert env["HARDCHARGER_CLUSTER_IDENTITY_SOURCE"] == "subject_cn"
    assert env["HARDCHARGER_CLUSTER_ADVERTISE_URL"] == "https://$(POD_NAME).demo-hardcharger-nodes.lakes.svc:31339"
    assert env["HARDCHARGER_CLUSTER_PEERS"].split(",") == [
        f"https://demo-hardcharger-{i}.demo-hardcharger-nodes.lakes.svc:31339" for i in range(3)]
    assert env["HARDCHARGER_CLUSTER_CERT"] == "/etc/hardcharger/cluster/$(POD_NAME).pem"
    assert "HARDCHARGER_RBAC_STORE_URI" not in env
    assert "HARDCHARGER_CLUSTER_CLIENT_URL" not in env  # off unless a client URL is given
    secrets = {s["metadata"]["name"]: s for s in rendered["Secret"]}
    certs = secrets["demo-hardcharger-cluster-certs"]["data"]
    assert sorted(certs) == ["cluster-ca.pem", *sorted(f"demo-hardcharger-{i}.{ext}" for i in range(3) for ext in ("key", "pem"))]
    ca = x509.load_pem_x509_certificate(base64.b64decode(certs["cluster-ca.pem"]))
    for i in range(3):
        cert = x509.load_pem_x509_certificate(base64.b64decode(certs[f"demo-hardcharger-{i}.pem"]))
        assert cert.subject.rfc4514_string() == f"CN=demo-hardcharger-{i}"
        assert cert.issuer == ca.subject
        names = cert.extensions.get_extension_for_class(x509.SubjectAlternativeName).value.get_values_for_type(x509.DNSName)
        assert f"demo-hardcharger-{i}.demo-hardcharger-nodes.lakes.svc" in names
    # The CA's key is the chart's, in a Secret of its own; the pods mount the certificates only.
    assert secrets["demo-hardcharger-cluster-ca"]["type"] == "kubernetes.io/tls"
    mounted = [v["secret"]["secretName"] for v in sts["spec"]["template"]["spec"]["volumes"] if "secret" in v]
    assert mounted == ["demo-hardcharger-cluster-certs"]
    # The image's own user must be able to read the root-owned secret files: the pod's fsGroup
    # (found on kind: "use_certificate_chain_file: Permission denied" with 0400 and no fsGroup).
    pod = sts["spec"]["template"]["spec"]
    assert pod["securityContext"]["fsGroup"] == 999 and pod["securityContext"]["runAsUser"] == 999
    certs_volume = next(v for v in pod["volumes"] if v["name"] == "cluster-certs")
    assert certs_volume["secret"]["defaultMode"] == 0o440
    # The two Services: clients on the client port, the nodes' stable names on the cluster and
    # exchange ports.
    services = {s["metadata"]["name"]: s for s in rendered["Service"]}
    assert [p["port"] for p in services["demo-hardcharger"]["spec"]["ports"]] == [31337]
    assert services["demo-hardcharger-nodes"]["spec"]["clusterIP"] == "None"
    assert [p["port"] for p in services["demo-hardcharger-nodes"]["spec"]["ports"]] == [31339, 31340]


def test_your_own_certificates_and_a_store():
    rendered = render("cluster.certificates=secret", "cluster.certificatesSecret=my-certs",
                      "rbacStore.uri=postgresql://h@db/h", "cluster.id=5f4a3a1e-7f0e-4c9f-9a7e-2f0c7a5a1d11")
    sts = rendered["StatefulSet"][0]
    env = env_of(sts)
    assert env["HARDCHARGER_CLUSTER_IDENTITY_SOURCE"] == "san_uri"
    assert env["HARDCHARGER_CLUSTER_ID"] == "5f4a3a1e-7f0e-4c9f-9a7e-2f0c7a5a1d11"
    assert env["HARDCHARGER_RBAC_STORE_URI"] == "postgresql://h@db/h"
    assert "HARDCHARGER_CLUSTER_PEERS" not in env, "the store is the membership"
    mounted = [v["secret"]["secretName"] for v in sts["spec"]["template"]["spec"]["volumes"] if "secret" in v]
    assert mounted == ["my-certs"]
    assert {s["metadata"]["name"] for s in rendered["Secret"]} == {"demo-hardcharger-auth"}


def test_extra_volumes_reach_every_node():
    sts = render("extraVolumes[0].name=lake", "extraVolumes[0].hostPath.path=/data/lake",
                 "extraVolumeMounts[0].name=lake", "extraVolumeMounts[0].mountPath=/lake")["StatefulSet"][0]
    pod = sts["spec"]["template"]["spec"]
    assert {"name": "lake", "hostPath": {"path": "/data/lake"}} in pod["volumes"]
    assert {"name": "lake", "mountPath": "/lake"} in pod["containers"][0]["volumeMounts"]


def test_helm_test_checks_every_node_is_alive():
    pods = render("cluster.nodes=4")["Pod"]
    assert len(pods) == 1 and pods[0]["metadata"]["annotations"]["helm.sh/hook"] == "test"
    script = pods[0]["spec"]["containers"][0]["args"][0]
    assert 'WHERE alive' in script and '[ "$alive" = "4" ]' in script and "hardcharger_cluster_check()" in script


def test_the_cluster_id_is_stable_without_one():
    first, second = (env_of(render()["StatefulSet"][0])["HARDCHARGER_CLUSTER_ID"] for _ in range(2))
    assert first == second and len(first) == 36 and first[14] == "4", first


def test_a_client_url_reaches_every_node():
    """cluster.clientUrl, with $(POD_NAME), tells each node where clients reach it, so a
    scan's shares can go straight to a client inside the cluster."""
    rendered = render("cluster.clientUrl=http://$(POD_NAME).demo-hardcharger-nodes.lakes.svc:31337/chargewire")
    env = env_of(rendered["StatefulSet"][0])
    assert env["HARDCHARGER_CLUSTER_CLIENT_URL"] == "http://$(POD_NAME).demo-hardcharger-nodes.lakes.svc:31337/chargewire"
