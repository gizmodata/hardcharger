"""Apache Ranger as the authority for data access (rbac_ranger_*): the policies Hardcharger
downloads from Ranger Admin grant and deny object and column access and supply row filters
and masks, and every decision Ranger made is audited to Ranger's audit store. The native
store keeps users, tenants and system privileges.

Ranger is opt-in: without rbac_ranger_url the native store decides everything, as before
(test_the_native_store_is_the_default).

Ranger Admin and Solr are faked here (FakeRangerAdmin, FakeSolr). The fake Admin serves the
repository's own service definition, so mask types use the transformers that ship."""

import base64
import hashlib
import http.server
import json
import os
import pathlib
import secrets
import subprocess
import sys
import threading
import time
import urllib.parse

import pytest

from conftest import TIMEOUT_SCALE, free_port
from rbac import ChargewireError, expect_allowed, start_rbac_server

SERVICE = "hc_test"
SERVICEDEF_ID = 207  # what Ranger Admin assigned at registration; audit events carry it
SERVICEDEF = json.loads(
    (pathlib.Path(__file__).resolve().parent.parent / "src" / "authz" / "ranger" / "servicedef-hardcharger.json")
    .read_text())
# Obviously fake credentials: the fake Admin and Solr check that they arrive, nothing more.
PLUGIN_USER, PLUGIN_PASSWORD = "plugin-user", "plugin-pass"
AUDIT_USER, AUDIT_PASSWORD = "audit-user", "audit-pass"
POLL_MS = 200
# Metrics in SQL only: no /metrics port, so several servers can run at once.
METRICS_IN_SQL = {"HARDCHARGER_ENABLE_METRICS": "true", "HARDCHARGER_METRICS_PORT": "0"}


def basic(user: str, password: str) -> str:
    return "Basic " + base64.b64encode(f"{user}:{password}".encode()).decode()


def table_resources(*tables: str, columns: tuple[str, ...] = ("*",)) -> dict:
    return {"catalog": {"values": ["*"]}, "schema": {"values": ["main"]}, "table": {"values": list(tables)},
            "column": {"values": list(columns)}}


def item(accesses=("select",), users=(), groups=(), roles=(), **extra) -> dict:
    return {"accesses": [{"type": a, "isAllowed": True} for a in accesses], "users": list(users),
            "groups": list(groups), "roles": list(roles), "conditions": [], "delegateAdmin": False, **extra}


def access_policy(policy_id: int, name: str, resources: dict, allow=(), deny=()) -> dict:
    return {"id": policy_id, "name": name, "service": SERVICE, "policyType": 0, "isEnabled": True, "version": 1,
            "resources": resources, "policyItems": list(allow), "denyPolicyItems": list(deny),
            "allowExceptions": [], "denyExceptions": []}


def row_filter_policy(policy_id: int, name: str, table: str, items) -> dict:
    return {"id": policy_id, "name": name, "service": SERVICE, "policyType": 2, "isEnabled": True, "version": 1,
            "resources": {"catalog": {"values": ["*"]}, "schema": {"values": ["main"]},
                          "table": {"values": [table]}},
            "rowFilterPolicyItems": list(items)}


def mask_policy(policy_id: int, name: str, table: str, column: str, items) -> dict:
    return {"id": policy_id, "name": name, "service": SERVICE, "policyType": 1, "isEnabled": True, "version": 1,
            "resources": table_resources(table, columns=(column,)), "dataMaskPolicyItems": list(items)}


def baseline_policies() -> list[dict]:
    """analysts read orders and payroll (EMEA rows of orders, emails hashed); alice is denied
    payroll; the auditors role reads payroll."""
    return [
        access_policy(1, "analysts read", table_resources("orders", "payroll"), allow=[item(groups=["analysts"])]),
        row_filter_policy(2, "emea only", "orders",
                          [item(groups=["analysts"], rowFilterInfo={"filterExpr": "region = 'EMEA'"})]),
        mask_policy(3, "hash email", "orders", "email",
                    [item(groups=["analysts"], dataMaskInfo={"dataMaskType": "MASK_HASH"})]),
        access_policy(4, "not alice", table_resources("payroll"), deny=[item(users=["alice"])]),
        access_policy(5, "auditors read payroll", table_resources("payroll"), allow=[item(roles=["auditors"])]),
    ]


class FakeRangerAdmin:
    """Plays Ranger Admin's plugin download API for one service: policies, roles and the
    user store, each with its version (304 when the plugin already holds it)."""

    def __init__(self):
        self.lock = threading.Lock()
        self.down = False  # answers 503 to everything
        self.policies = baseline_policies()
        self.extra: dict = {}  # more of the ServicePolicies document: tagPolicies, securityZones
        self.tags: dict | None = None  # the ServiceTags document; None: no tag endpoint (404)
        self.version = 1
        self.roles = [{"name": "auditors", "users": [{"name": "carol", "isAdmin": False}], "groups": []}]
        self.role_version = 1
        self.user_groups = {"alice": ["analysts"], "dave": ["analysts"]}
        self.user_store_version = 1
        self.requests: list[dict] = []
        admin = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_GET(self):
                status, body = admin.answer(path=self.path, authorization=self.headers.get("Authorization", ""))
                self.send_response(status)
                payload = json.dumps(body).encode() if body is not None else b""
                if payload:
                    self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

        self.port = free_port()
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", self.port), Handler)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.url = f"http://127.0.0.1:{self.port}"

    def answer(self, path: str, authorization: str):
        parts = urllib.parse.urlsplit(path)
        query = {k: v[0] for k, v in urllib.parse.parse_qs(parts.query).items()}
        with self.lock:
            self.requests = [*self.requests[-199:], {"path": parts.path, "query": query, "auth": authorization}]
            if self.down:
                return 503, None
            if authorization != basic(user=PLUGIN_USER, password=PLUGIN_PASSWORD):
                return 401, None
            service = urllib.parse.quote(SERVICE)
            if parts.path == f"/service/plugins/secure/policies/download/{service}":
                if query.get("lastKnownVersion") == str(self.version):
                    return 304, None
                return 200, {"serviceName": SERVICE, "serviceId": 1, "policyVersion": self.version,
                             "policyUpdateTime": int(time.time() * 1000), "policies": self.policies,
                             "serviceDef": {**SERVICEDEF, "id": SERVICEDEF_ID}, **self.extra}
            if parts.path == f"/service/tags/secure/download/{service}":
                if self.tags is None:
                    return 404, None
                if query.get("lastKnownVersion") == str(self.tags["tagVersion"]):
                    return 304, None
                return 200, self.tags
            if parts.path == f"/service/roles/secure/download/{service}":
                if query.get("lastKnownRoleVersion") == str(self.role_version):
                    return 304, None
                return 200, {"serviceName": SERVICE, "roleVersion": self.role_version, "rangerRoles": self.roles}
            if parts.path == f"/service/xusers/secure/download/{service}":
                if query.get("lastKnownUserStoreVersion") == str(self.user_store_version):
                    return 304, None
                return 200, {"userStoreVersion": self.user_store_version, "userGroupMapping": self.user_groups}
            return 404, None

    def set_policies(self, policies: list[dict], extra: dict | None = None, tags: dict | None = None) -> None:
        with self.lock:
            self.policies = policies
            self.extra = extra or {}
            self.tags = tags
            self.version += 1

    def stop(self):
        self.server.shutdown()


class FakeSolr:
    """Plays the ranger_audits Solr collection: POST <url>/update with a JSON array."""

    def __init__(self):
        self.lock = threading.Lock()
        self.down = False
        self.documents: dict[str, dict] = {}  # by id: a resend is stored once, as in Solr
        self.posts = 0
        self.auth: set[str] = set()
        solr = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                with solr.lock:
                    solr.posts += 1
                    solr.auth.add(self.headers.get("Authorization", ""))
                    ok = not solr.down and urllib.parse.urlsplit(self.path).path == "/solr/ranger_audits/update"
                    if ok:
                        for document in json.loads(body):
                            solr.documents[document["id"]] = document
                self.send_response(200 if ok else 503)
                payload = b'{"responseHeader":{"status":0}}' if ok else b""
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

        self.port = free_port()
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", self.port), Handler)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.url = f"http://127.0.0.1:{self.port}/solr/ranger_audits"

    def find(self, **fields) -> list[dict]:
        with self.lock:
            return [d for d in self.documents.values() if all(d.get(k) == v for k, v in fields.items())]

    def stop(self):
        self.server.shutdown()


def ranger_env(admin: FakeRangerAdmin, **extra: str) -> dict[str, str]:
    return {"HARDCHARGER_RBAC_RANGER_URL": admin.url, "HARDCHARGER_RBAC_RANGER_SERVICE_NAME": SERVICE,
            "HARDCHARGER_RBAC_RANGER_USERNAME": PLUGIN_USER, "HARDCHARGER_RBAC_RANGER_PASSWORD": PLUGIN_PASSWORD,
            "HARDCHARGER_RBAC_RANGER_POLL_INTERVAL_MS": str(POLL_MS), **METRICS_IN_SQL, **extra}


def eventually(check, what: str, timeout: float = 10):
    deadline = time.monotonic() + timeout * TIMEOUT_SCALE
    while True:
        result = check()
        if result:
            return result
        if time.monotonic() > deadline:
            raise AssertionError(f"timed out waiting for {what}")
        time.sleep(0.05)


def error(client, sql: str) -> str:
    try:
        client.run(sql=sql)
        return ""
    except ChargewireError as raised:
        return raised.detail


def as_user(server, name: str, sql: str) -> str:
    """error() for a fresh session of `name`: a refused session counts as a refusal too."""
    try:
        return error(client=server.user(name=name), sql=sql)
    except ChargewireError as raised:
        return raised.detail


def metric(admin, name: str, result: str | None = None) -> float | None:
    where = f"name = '{name}'" + (f" AND labels['result'] = '{result}'" if result else "")
    values = admin.run(sql=f"SELECT value FROM hardcharger_metrics() WHERE {where}").column("value").to_pylist()
    return values[0] if values else None


def setup_tables(admin) -> None:
    """The tables (the test servers' database is in memory: a restart loses them)."""
    for sql in ["CREATE TABLE orders AS SELECT * FROM (VALUES (1, 'EMEA', 'a@example.com', 10), "
                "(2, 'APAC', 'b@example.com', 20)) t(id, region, email, amount)",
                "CREATE TABLE payroll AS SELECT 1 AS id, 5000 AS salary", "CREATE TABLE secrets AS SELECT 1 AS id"]:
        expect_allowed(client=admin, sql=sql)


def setup_data(admin) -> None:
    """The tables, and the users (kept in the store)."""
    setup_tables(admin=admin)
    for sql in ["CREATE USER alice", "CREATE USER bob", "CREATE USER carol", "CREATE USER dave"]:
        expect_allowed(client=admin, sql=sql)


@pytest.fixture(scope="module")
def ranger():
    admin = FakeRangerAdmin()
    yield admin
    admin.stop()


@pytest.fixture
def isolated_ranger():
    """Bad credentials and rejected downloads must not alter the shared Admin's history."""
    admin = FakeRangerAdmin()
    yield admin
    admin.stop()


@pytest.fixture(scope="module")
def solr():
    service = FakeSolr()
    yield service
    service.stop()


@pytest.fixture(scope="module")
def server(module_launcher, store, ranger, solr, tmp_path_factory):
    spool = tmp_path_factory.mktemp("ranger-spool")
    server = start_rbac_server(launcher=module_launcher, store_uri=store.new_database(),
                               env=ranger_env(admin=ranger,
                                              HARDCHARGER_RBAC_RANGER_AUDIT_URL=solr.url,
                                              HARDCHARGER_RBAC_RANGER_AUDIT_USERNAME=AUDIT_USER,
                                              HARDCHARGER_RBAC_RANGER_AUDIT_PASSWORD=AUDIT_PASSWORD,
                                              HARDCHARGER_RBAC_RANGER_AUDIT_FLUSH_MS="100",
                                              HARDCHARGER_RBAC_RANGER_AUDIT_SPOOL_DIR=str(spool)))
    server.admin_client = server.admin()
    setup_data(admin=server.admin_client)
    return server


def wait_adopted(server, ranger) -> None:
    """Until the server holds the fake Admin's current policy version."""
    eventually(lambda: metric(admin=server.admin_client, name="hardcharger_ranger_policy_version") == ranger.version,
               what=f"policy version {ranger.version}")


@pytest.fixture(autouse=True)
def baseline(request, ranger, solr):
    """Each test starts from the baseline policies, with Admin and Solr up."""
    ranger.down = False
    solr.down = False
    if ranger.policies != baseline_policies() or ranger.extra or ranger.tags is not None:
        ranger.set_policies(policies=baseline_policies())
    if "server" in request.fixturenames:
        wait_adopted(server=request.getfixturevalue("server"), ranger=ranger)
    yield
    ranger.down = False
    solr.down = False


# ---- Opt-in ----

def test_the_native_store_is_the_default(launcher, store):
    """Without rbac_ranger_url nothing Ranger does applies: grants work, no Ranger metrics."""
    server = start_rbac_server(launcher=launcher, store_uri=store.new_database(),
                               env=METRICS_IN_SQL)
    admin = server.admin()
    for sql in ["CREATE TABLE orders AS SELECT 1 AS id", "CREATE USER alice", "CREATE ROLE reader",
                "GRANT SELECT ON orders TO reader", "GRANT reader TO alice"]:
        expect_allowed(client=admin, sql=sql)
    assert error(client=server.user(name="alice"), sql="SELECT id FROM orders") == ""
    assert admin.run(sql="SELECT count(*) AS n FROM hardcharger_metrics() WHERE name LIKE 'hardcharger_ranger_%'") \
        .column("n").to_pylist() == [0]
    assert "Apache Ranger" not in server.log()


@pytest.mark.parametrize("env, store_needed, message", [
    ({"HARDCHARGER_RBAC_RANGER_URL": "http://127.0.0.1:1", "HARDCHARGER_RBAC_RANGER_SERVICE_NAME": SERVICE}, False,
     "rbac_ranger_url needs rbac_store_uri"),
    ({"HARDCHARGER_RBAC_RANGER_URL": "http://127.0.0.1:1"}, True, "rbac_ranger_url needs rbac_ranger_service_name"),
    ({"HARDCHARGER_RBAC_RANGER_SERVICE_NAME": SERVICE}, True, "rbac_ranger_service_name needs rbac_ranger_url"),
    ({"HARDCHARGER_RBAC_RANGER_URL": "ftp://ranger", "HARDCHARGER_RBAC_RANGER_SERVICE_NAME": SERVICE}, True,
     "rbac_ranger_url must be an http:// or https:// URL"),
    ({"HARDCHARGER_RBAC_RANGER_URL": "http://127.0.0.1:1", "HARDCHARGER_RBAC_RANGER_SERVICE_NAME": SERVICE,
      "HARDCHARGER_RBAC_RANGER_USERNAME": PLUGIN_USER}, True,
     "rbac_ranger_username and rbac_ranger_password go together"),
    ({"HARDCHARGER_RBAC_RANGER_URL": "http://127.0.0.1:1", "HARDCHARGER_RBAC_RANGER_SERVICE_NAME": SERVICE,
      "HARDCHARGER_RBAC_RANGER_AUDIT_TYPE": "elasticsearch"}, True,
     "rbac_ranger_audit_type needs rbac_ranger_audit_url"),
    ({"HARDCHARGER_RBAC_RANGER_URL": "http://127.0.0.1:1", "HARDCHARGER_RBAC_RANGER_SERVICE_NAME": SERVICE,
      "HARDCHARGER_RBAC_RANGER_AUDIT_URL": "http://127.0.0.1:1/solr/ranger_audits",
      "HARDCHARGER_RBAC_RANGER_AUDIT_TYPE": "kafka"}, True,
     "rbac_ranger_audit_type must be solr or elasticsearch"),
])
def test_ranger_options_are_checked_at_startup(launcher, store, env, store_needed, message):
    if store_needed:
        env = {"HARDCHARGER_RBAC_STORE_URI": store.new_database(), **env}
    running = launcher.start(env=env, expect_up=False)
    assert running.process.wait(timeout=20) == 2
    assert message in running.log()


@pytest.mark.parametrize(argnames="option", argvalues=["rbac_ranger_url", "rbac_ranger_audit_url"])
@pytest.mark.parametrize(argnames="component", argvalues=["userinfo", "query", "fragment"])
def test_ranger_requires_base_urls(launcher, store, ranger, option, component):
    marker = secrets.token_hex(nbytes=12)
    invalid = {
        "userinfo": f"http://user:{marker}@127.0.0.1",
        "query": f"http://127.0.0.1/path?q={marker}",
        "fragment": f"http://127.0.0.1/path#{marker}",
    }
    env = ranger_env(admin=ranger, HARDCHARGER_RBAC_STORE_URI=store.new_database())
    env["HARDCHARGER_" + option.upper()] = invalid[component]
    running = launcher.start(env=env, expect_up=False)
    assert running.process.wait(timeout=20) == 2
    assert f"{option} must be an http:// or https:// URL" in running.log()
    assert marker not in running.log()


def test_ranger_transport_errors_omit_endpoint_paths(launcher, store, ranger):
    marker = secrets.token_hex(nbytes=12)
    endpoint = f"http://127.0.0.1:{free_port()}/{marker}"
    env = ranger_env(admin=ranger, HARDCHARGER_RBAC_RANGER_URL=endpoint)
    unavailable = start_rbac_server(launcher=launcher, store_uri=store.new_database(), env=env)
    assert "Ranger Admin request failed" in unavailable.log()
    assert marker not in unavailable.log()

    env = ranger_env(admin=ranger, HARDCHARGER_RBAC_RANGER_AUDIT_URL=endpoint,
                     HARDCHARGER_RBAC_RANGER_AUDIT_FLUSH_MS="100")
    auditing = start_rbac_server(launcher=launcher, store_uri=store.new_database(), env=env)
    setup_data(admin=auditing.admin())
    assert not as_user(server=auditing, name="dave", sql="SELECT id FROM orders")
    eventually(check=lambda: "Ranger audit request failed" in auditing.log(), what="audit transport error")
    assert marker not in auditing.log()


def test_ranger_authentication_errors_omit_credentials(launcher, store, isolated_ranger):
    marker = secrets.token_hex(nbytes=12)
    env = ranger_env(admin=isolated_ranger, HARDCHARGER_RBAC_RANGER_PASSWORD=marker)
    rejected = start_rbac_server(launcher=launcher, store_uri=store.new_database(), env=env)
    assert "HTTP 401" in rejected.log()
    assert marker not in rejected.log()
    assert basic(user=PLUGIN_USER, password=marker) not in rejected.log()

    env.update(HARDCHARGER_RBAC_STORE_URI=store.new_database(), HARDCHARGER_RBAC_RANGER_USERNAME="")
    invalid = launcher.start(env=env, expect_up=False)
    assert invalid.process.wait(timeout=20) == 2
    assert marker not in invalid.log()


def test_registration_script_rejects_credentials_in_url():
    script = pathlib.Path(__file__).resolve().parent.parent / "scripts" / "ranger-register-servicedef.py"
    marker = secrets.token_hex(nbytes=12)
    result = subprocess.run(args=[sys.executable, script, "--ranger-url", f"http://user:{marker}@127.0.0.1"],
                            env={**os.environ, "RANGER_ADMIN_PASSWORD": secrets.token_hex(nbytes=12)},
                            capture_output=True, text=True, timeout=20)
    assert result.returncode != 0
    assert "base URL" in result.stderr
    assert marker not in result.stderr + result.stdout


# ---- Access policies ----

def test_policies_grant_and_deny(server, ranger):
    # alice is an analyst (Ranger's user store); bob has no policy.
    assert error(client=server.user(name="alice"), sql="SELECT id FROM orders") == ""
    assert "no SELECT" in error(client=server.user(name="bob"), sql="SELECT id FROM orders")
    # A deny item beats an allow: alice is denied payroll, dave (an analyst too) is not.
    assert "no SELECT" in error(client=server.user(name="alice"), sql="SELECT * FROM payroll")
    assert error(client=server.user(name="dave"), sql="SELECT * FROM payroll") == ""
    # A Ranger role: carol is in auditors.
    assert error(client=server.user(name="carol"), sql="SELECT * FROM payroll") == ""
    assert "no SELECT" in error(client=server.user(name="carol"), sql="SELECT id FROM orders")
    # Nothing names secrets: default deny, for analysts too.
    assert "no SELECT" in error(client=server.user(name="dave"), sql="SELECT * FROM secrets")
    # The administrator is not held to Ranger.
    assert error(client=server.admin_client, sql="SELECT * FROM secrets") == ""
    # Every request to Ranger Admin carried the plugin's credentials and its plugin id.
    with ranger.lock:
        requests = list(ranger.requests)
    assert requests and all(r["auth"] == basic(user=PLUGIN_USER, password=PLUGIN_PASSWORD) for r in requests)
    assert all(r["query"].get("pluginId", "").startswith("hardcharger@") for r in requests), requests[-1]


def test_a_policy_change_takes_effect_within_a_poll(server, ranger):
    bob = server.user(name="bob")
    assert "no SELECT" in error(client=bob, sql="SELECT id FROM orders")
    ranger.set_policies(policies=[*baseline_policies(),
                                  access_policy(6, "bob reads orders", table_resources("orders"),
                                                allow=[item(users=["bob"])])])
    eventually(lambda: error(client=bob, sql="SELECT id FROM orders") == "", what="bob's new policy")


def test_a_security_zone_refuses_its_resources(server, ranger):
    # A zone's resources are decided by the zone's own policies, which the server does not
    # evaluate: they are refused, whatever the service's policies allow, and left out of listings.
    dave = server.user(name="dave")
    assert error(client=dave, sql="SELECT * FROM payroll") == ""
    ranger.set_policies(policies=baseline_policies(), extra={"securityZones": {"finance": {
        "zoneName": "finance", "resources": [{"catalog": ["*"], "schema": ["main"], "table": ["payroll"]}],
        "policies": [access_policy(policy_id=90, name="zone readers", resources=table_resources("payroll"),
                                     allow=[item(users=["dave"])])]}}})
    eventually(check=lambda: error(client=dave, sql="SELECT * FROM payroll") != "", what="the zone's refusal")
    assert "security zone 'finance'" in error(client=dave, sql="SELECT * FROM payroll")
    assert error(client=dave, sql="SELECT id FROM orders") == ""
    listed = set(dave.run(sql="SELECT table_name FROM duckdb_tables()").column("table_name").to_pylist())
    assert "orders" in listed and "payroll" not in listed


def test_a_tag_policy_that_denies_refuses_what_carries_its_tag(server, ranger):
    alice = server.user(name="alice")
    # What Ranger Admin links to every new service: a tag service with an EXPIRES_ON deny.
    tag_policies = {"serviceName": "tags", "policyVersion": 1, "policies": [
        {"id": 3, "name": "EXPIRES_ON", "policyType": 0, "isEnabled": True,
         "resources": {"tag": {"values": ["EXPIRES_ON"]}}, "policyItems": [],
         "denyPolicyItems": [item(accesses=("hardcharger:select",), groups=["public"],
                                  conditions=[{"type": "accessed-after-expiry", "values": ["yes"]}])]}]}
    # Nothing tagged (a stock Ranger Admin): nothing refused.
    ranger.set_policies(policies=baseline_policies(), extra={"tagPolicies": tag_policies},
                        tags={"serviceName": SERVICE, "tagVersion": 1, "isDelta": False})
    wait_adopted(server=server, ranger=ranger)
    assert error(client=alice, sql="SELECT id FROM orders") == ""
    # orders tagged EXPIRES_ON: refused, whatever the service's policies allow; payroll's own
    # policies still decide it.
    ranger.set_policies(policies=baseline_policies(), extra={"tagPolicies": tag_policies}, tags={
        "serviceName": SERVICE, "tagVersion": 2, "tags": {"1": {"type": "EXPIRES_ON"}},
        "serviceResources": [{"id": 5, "resourceElements": {
            "catalog": {"values": ["*"]}, "schema": {"values": ["main"]}, "table": {"values": ["orders"]}}}],
        "resourceToTagIds": {"5": [1]}})
    eventually(check=lambda: error(client=alice, sql="SELECT id FROM orders") != "", what="the tag's refusal")
    assert "Ranger tag 'EXPIRES_ON', which tag policy 3 (EXPIRES_ON) restricts" in \
        error(client=alice, sql="SELECT id FROM orders")
    assert error(client=server.user(name="dave"), sql="SELECT * FROM payroll") == ""
    # Without the tag download (an older Ranger Admin), every resource is refused.
    ranger.set_policies(policies=baseline_policies(), extra={"tagPolicies": tag_policies})
    eventually(check=lambda: error(client=server.user(name="dave"), sql="SELECT * FROM payroll") != "",
               what="the refusal without tags")
    assert "which resources carry tags was not downloaded" in error(client=alice, sql="SELECT id FROM orders")
    # A tag policy that only allows takes nothing away, and needs no tags.
    tag_policies["policies"] = [{**tag_policies["policies"][0], "denyPolicyItems": [],
                                 "policyItems": [item(accesses=("hardcharger:select",), groups=["public"])]}]
    ranger.set_policies(policies=baseline_policies(), extra={"tagPolicies": tag_policies})
    eventually(check=lambda: error(client=alice, sql="SELECT id FROM orders") == "", what="the allow-only tag policy")


def test_listings_follow_the_policies(server):
    def tables(name: str) -> set[str]:
        client = server.user(name=name)
        return set(client.run(sql="SELECT table_name FROM duckdb_tables()").column("table_name").to_pylist())

    assert "orders" in tables("dave") and "secrets" not in tables("dave")
    assert not {"orders", "payroll", "secrets"} & tables("bob")


def test_a_prepared_statement_is_checked_again_after_a_policy_change(server, ranger):
    alice = server.user(name="alice")
    prepared = alice.prepare(sql="SELECT id FROM orders")
    alice.execute_prepared(prepared_id=prepared)
    ranger.set_policies(policies=[p for p in baseline_policies() if p["id"] != 1])
    wait_adopted(server=server, ranger=ranger)
    with pytest.raises(ChargewireError) as raised:
        alice.execute_prepared(prepared_id=prepared)
    assert "no SELECT" in raised.value.detail


def test_native_grants_and_policy_ddl_are_refused(server):
    admin = server.admin_client
    where = f"managed in Apache Ranger (service '{SERVICE}')"
    # Roles and users stay native; object privileges don't.
    expect_allowed(client=admin, sql="CREATE ROLE IF NOT EXISTS lockout_probe")
    assert where in error(client=admin, sql="GRANT SELECT ON orders TO lockout_probe")
    assert where in error(client=admin, sql="REVOKE SELECT ON orders FROM lockout_probe")
    expect_allowed(client=admin, sql="CREATE USER erin")
    expect_allowed(client=admin, sql="GRANT lockout_probe TO erin")
    expect_allowed(client=admin, sql="DROP USER erin")


# ---- Row filters and masks ----

def test_row_filters_and_masks_apply(server):
    rows = server.user(name="dave").run(sql="SELECT id, region, email FROM orders ORDER BY id").to_pylist()
    assert rows == [{"id": 1, "region": "EMEA", "email": hashlib.sha256(b"a@example.com").hexdigest()}]
    # The filter decides which rows an aggregate sees too.
    assert server.user(name="dave").run(sql="SELECT sum(amount) AS total FROM orders").to_pylist() == [{"total": 10}]
    # A view no policy names is refused, not read unfiltered.
    expect_allowed(client=server.admin_client, sql="CREATE OR REPLACE VIEW orders_v AS SELECT * FROM orders")
    assert "no SELECT" in error(client=server.user(name="dave"), sql="SELECT * FROM orders_v")


# ---- Audit to Ranger ----

def test_decisions_are_audited_to_ranger(server, solr):
    assert error(client=server.user(name="dave"), sql="SELECT id AS audit_marker_allowed FROM orders") == ""
    assert "no SELECT" in error(client=server.user(name="bob"), sql="SELECT id AS audit_marker_denied FROM orders")

    def documents(user: str, marker: str) -> list[dict]:
        return [d for d in solr.find(reqUser=user) if marker in d.get("reqData", "")]

    allowed = eventually(lambda: documents(user="dave", marker="audit_marker_allowed"), what="dave's audit event")
    assert any(d["result"] == 1 and d["policy"] == 1 and "orders" in d["resource"] for d in allowed), allowed
    denied = eventually(lambda: documents(user="bob", marker="audit_marker_denied"), what="bob's audit event")
    assert any(d["result"] == 0 and d["policy"] == -1 for d in denied), denied
    for document in allowed + denied:
        assert document["repo"] == SERVICE and document["repoType"] == SERVICEDEF_ID
        assert document["agent"] == "hardcharger" and document["logType"] == "RangerAudit"
        assert document["access"] == "select"
    assert solr.auth == {basic(user=AUDIT_USER, password=AUDIT_PASSWORD)}
    assert metric(admin=server.admin_client, name="hardcharger_ranger_audit_events_total", result="sent") > 0


def test_audit_events_wait_in_the_spool_while_solr_is_down(server, solr):
    admin = server.admin_client
    failures = metric(admin=admin, name="hardcharger_ranger_audit_post_failures_total")
    solr.down = True
    assert error(client=server.user(name="dave"), sql="SELECT id AS spool_marker FROM orders") == ""
    eventually(lambda: metric(admin=admin, name="hardcharger_ranger_audit_post_failures_total") > failures,
               what="a failed post")
    eventually(lambda: metric(admin=admin, name="hardcharger_ranger_audit_spool_bytes") > 0, what="spooled events")
    assert not [d for d in solr.find(reqUser="dave") if "spool_marker" in d.get("reqData", "")]
    solr.down = False
    eventually(lambda: [d for d in solr.find(reqUser="dave") if "spool_marker" in d.get("reqData", "")],
               what="the spooled event, sent once Solr answers")
    eventually(lambda: metric(admin=admin, name="hardcharger_ranger_audit_spool_bytes") == 0, what="an empty spool")


def test_metrics_say_how_the_download_is_doing(server, ranger):
    admin = server.admin_client
    assert metric(admin=admin, name="hardcharger_ranger_policies_held") == 1
    assert metric(admin=admin, name="hardcharger_ranger_policy_version") == ranger.version
    assert metric(admin=admin, name="hardcharger_ranger_policy_age_seconds") < 30


# ---- Ranger Admin down ----

def test_wrong_service_download_never_replaces_the_last_good_policy_set(launcher, store, isolated_ranger):
    ranger = isolated_ranger
    wrong = {"serviceName": "different_service"}
    ranger.set_policies(policies=baseline_policies(), extra=wrong)
    env = ranger_env(admin=ranger, HARDCHARGER_RBAC_RANGER_MAX_POLICY_AGE_SECONDS="1")
    server = start_rbac_server(launcher=launcher, store_uri=store.new_database(), env=env)
    admin = server.admin()
    setup_data(admin=admin)
    query = "SELECT id FROM orders"
    assert "no policies" in as_user(server=server, name="dave", sql=query)
    ranger.set_policies(policies=baseline_policies())
    eventually(check=lambda: not as_user(server=server, name="dave", sql=query), what="valid policies")
    version = metric(admin=admin, name="hardcharger_ranger_policy_version")
    ranger.set_policies(policies=baseline_policies(), extra=wrong)
    eventually(check=lambda: "has not answered" in as_user(server=server, name="dave", sql=query),
               what="the last valid policies to expire")
    assert metric(admin=admin, name="hardcharger_ranger_policy_version") == version
    ranger.set_policies(policies=baseline_policies())
    eventually(check=lambda: not as_user(server=server, name="dave", sql=query), what="recovery")


def test_no_policies_and_no_answer_refuse_store_users(launcher, store):
    admin_fake = FakeRangerAdmin()
    try:
        admin_fake.down = True
        server = start_rbac_server(launcher=launcher, store_uri=store.new_database(), env=ranger_env(admin=admin_fake))
        admin = server.admin()
        setup_data(admin=admin)  # the administrator is not held to Ranger
        assert "no policies of service 'hc_test' are held yet" in as_user(server=server, name="dave",
                                                                           sql="SELECT id FROM orders")
        assert "store users are refused until it answers" in server.log()
        admin_fake.down = False
        eventually(lambda: as_user(server=server, name="dave", sql="SELECT id FROM orders") == "",
                   what="the policies, once Ranger Admin answers")
    finally:
        admin_fake.stop()


def test_ranger_files_are_private_to_the_server(launcher, store, tmp_path, ranger, solr):
    cache, spool = tmp_path / "cache", tmp_path / "spool"
    cache.mkdir()
    spool.mkdir()
    paths = [tmp_path / name for name in ("client.key", "client.pem", "audit.key", "audit.pem")]
    for path in [*paths, cache / "private", spool / "private"]:
        path.write_text(data="test fixture", encoding="utf-8")
    env = ranger_env(admin=ranger, HARDCHARGER_RBAC_RANGER_CACHE_DIR=str(cache),
                     HARDCHARGER_RBAC_RANGER_CLIENT_KEY=str(paths[0]),
                     HARDCHARGER_RBAC_RANGER_CLIENT_CERT=str(paths[1]),
                     HARDCHARGER_RBAC_RANGER_AUDIT_URL=solr.url,
                     HARDCHARGER_RBAC_RANGER_AUDIT_CLIENT_KEY=str(paths[2]),
                     HARDCHARGER_RBAC_RANGER_AUDIT_CLIENT_CERT=str(paths[3]),
                     HARDCHARGER_RBAC_RANGER_AUDIT_SPOOL_DIR=str(spool))
    admin = start_rbac_server(launcher=launcher, store_uri=store.new_database(), env=env).running.admin()
    for path, category in [
        *((p, "Hardcharger server credentials") for p in paths),
        (cache / "private", "the Ranger policy cache"),
        (spool / "private", "the Ranger audit spool"),
    ]:
        problem = admin.error(sql=f"SELECT content FROM read_text('{path.as_posix()}')")
        assert problem["code"] == "permission_denied" and category in problem["detail"], problem


def test_a_restart_while_ranger_admin_is_down_uses_the_cache(launcher, store, tmp_path):
    admin_fake = FakeRangerAdmin()
    try:
        store_uri = store.new_database()
        env = ranger_env(admin=admin_fake, HARDCHARGER_RBAC_RANGER_CACHE_DIR=str(tmp_path / "ranger-cache"))
        first = start_rbac_server(launcher=launcher, store_uri=store_uri, env=env)
        setup_data(admin=first.admin())
        assert error(client=first.user(name="dave"), sql="SELECT id FROM orders") == ""
        first.running.stop()
        admin_fake.down = True
        second = start_rbac_server(launcher=launcher, store_uri=store_uri, env=env)
        setup_tables(admin=second.admin())
        assert error(client=second.user(name="dave"), sql="SELECT id FROM orders") == ""
        assert "no SELECT" in error(client=second.user(name="bob"), sql="SELECT id FROM orders")
        assert metric(admin=second.admin(), name="hardcharger_ranger_policies_held") == 1
    finally:
        admin_fake.stop()


def test_policies_older_than_the_limit_refuse_store_users(launcher, store):
    admin_fake = FakeRangerAdmin()
    try:
        server = start_rbac_server(launcher=launcher, store_uri=store.new_database(),
                                   env=ranger_env(admin=admin_fake,
                                                  HARDCHARGER_RBAC_RANGER_MAX_POLICY_AGE_SECONDS="1"))
        setup_data(admin=server.admin())
        assert as_user(server=server, name="dave", sql="SELECT id FROM orders") == ""
        admin_fake.down = True
        eventually(lambda: "Ranger Admin has not answered for" in as_user(server=server, name="dave",
                                                                          sql="SELECT id FROM orders"),
                   what="the refusal past rbac_ranger_max_policy_age_seconds")
        assert error(client=server.admin(), sql="SELECT id FROM orders") == ""
        admin_fake.down = False
        eventually(lambda: as_user(server=server, name="dave", sql="SELECT id FROM orders") == "",
                   what="Ranger Admin answering again")
    finally:
        admin_fake.stop()
