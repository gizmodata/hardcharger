"""Apache Ranger end to end: a real Ranger Admin and its Solr audit store, in Docker.

test_rbac_ranger.py covers the server's Ranger behavior against fakes. This file checks the
parts a fake can only assume: that Ranger Admin accepts the service definition the
registration script sends, that the server reads what Ranger Admin really downloads
(policies, roles and the user store, written through Ranger's own REST API, as an
administrator would), and that the audit events land in Ranger's Solr collection in a form
Ranger Admin's audit view reads back.

Opt-in: it needs the "ranger" compose profile (about 1.5 GB of images; Ranger Admin takes
a minute or two to set up), so it is deselected unless the -m expression names it:

    docker compose -f server/tests/docker-compose.yml --profile ranger up -d --wait
    pytest -m ranger_admin test_rbac_ranger_admin.py

HARDCHARGER_TEST_RANGER_URL, HARDCHARGER_TEST_RANGER_PASSWORD and
HARDCHARGER_TEST_RANGER_SOLR_URL point it elsewhere (defaults: the compose services). Once
selected it fails, never skips, when Ranger Admin is not there. Each run makes its own
service and removes it; the users, groups and role it needs are made once and reused.
"""

import base64
import hashlib
import json
import os
import pathlib
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

import pytest

from rbac import start_rbac_server
from test_rbac_ranger import as_user, error, eventually, metric, setup_data

pytestmark = pytest.mark.ranger_admin

RANGER_URL = os.environ.get("HARDCHARGER_TEST_RANGER_URL", "http://127.0.0.1:56080").rstrip("/")
RANGER_USER = "admin"
# The compose file's test-only password (Ranger wants upper and lower case and a digit).
RANGER_PASSWORD = os.environ.get("HARDCHARGER_TEST_RANGER_PASSWORD", "Rangertest1")
SOLR_URL = os.environ.get("HARDCHARGER_TEST_RANGER_SOLR_URL", "http://127.0.0.1:58983/solr/ranger_audits").rstrip("/")
REGISTER_SCRIPT = pathlib.Path(__file__).resolve().parent.parent / "scripts" / "ranger-register-servicedef.py"
SERVICE = f"hc_e2e_{os.getpid()}_{int(time.time())}"
POLL_MS = 500
# Who Ranger knows: alice and dave are analysts (Ranger's user store, not the server's
# IdP), carol is in the auditors role, bob is in neither.
GROUP_MEMBERS = {"alice": ["analysts"], "bob": [], "carol": [], "dave": ["analysts"]}
ROLE_MEMBERS = {"auditors": ["carol"]}


class RangerAdmin:
    """Ranger Admin's REST API, as an administrator uses it."""

    def __init__(self, url: str, user: str, password: str):
        self.url = url
        self.authorization = "Basic " + base64.b64encode(f"{user}:{password}".encode()).decode()

    def call(self, method: str, path: str, body=None, missing_ok: bool = False):
        request = urllib.request.Request(
            url=self.url + path, method=method, data=json.dumps(body).encode() if body is not None else None,
            headers={"Authorization": self.authorization, "Accept": "application/json",
                     "Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(request, timeout=30) as response:
                text = response.read().decode()
                return json.loads(text) if text else None
        except urllib.error.HTTPError as raised:
            if missing_ok and raised.code in (400, 404):
                return None
            detail = raised.read().decode(errors="replace")
            raise AssertionError(f"Ranger Admin refused {method} {path}: HTTP {raised.code}: {detail}") from None

    def ensure_group(self, name: str) -> int:
        found = self.call("GET", f"/service/xusers/groups/groupName/{urllib.parse.quote(name)}", missing_ok=True)
        if found is None:
            found = self.call("POST", "/service/xusers/secure/groups", body={"name": name})
        return found["id"]

    def ensure_user(self, name: str, groups: list[str]) -> None:
        if self.call("GET", f"/service/xusers/users/userName/{urllib.parse.quote(name)}", missing_ok=True):
            return
        # A Ranger account only: the server authenticates its users itself. The password
        # is never used to sign in; Ranger requires one.
        self.call("POST", "/service/xusers/secure/users", body={
            "name": name, "firstName": name, "password": "Unused-e2e-1", "status": 1, "userRoleList": ["ROLE_USER"],
            "groupIdList": [self.ensure_group(name=group) for group in groups]})

    def ensure_role(self, name: str, users: list[str]) -> None:
        if self.call("GET", f"/service/public/v2/api/roles/name/{urllib.parse.quote(name)}", missing_ok=True):
            return
        self.call("POST", "/service/public/v2/api/roles",
                  body={"name": name, "users": [{"name": user, "isAdmin": False} for user in users]})

    def create_policy(self, policy: dict) -> dict:
        return self.call("POST", "/service/public/v2/api/policy", body={"service": SERVICE, "isEnabled": True, **policy})

    def delete_policy(self, policy_id: int) -> None:
        self.call("DELETE", f"/service/public/v2/api/policy/{policy_id}")

    def policy_version(self) -> int:
        return self.call("GET", f"/service/public/v2/api/service/name/{SERVICE}")["policyVersion"]


def resources(table: str, column: str | None = "*") -> dict:
    found = {"catalog": {"values": ["*"]}, "schema": {"values": ["main"]}, "table": {"values": [table]}}
    if column is not None:
        found["column"] = {"values": [column]}
    return found


def item(users=(), groups=(), roles=(), accesses=("select",), **extra) -> dict:
    return {"users": list(users), "groups": list(groups), "roles": list(roles),
            "accesses": [{"type": access, "isAllowed": True} for access in accesses], **extra}


@pytest.fixture(scope="module")
def ranger():
    admin = RangerAdmin(url=RANGER_URL, user=RANGER_USER, password=RANGER_PASSWORD)
    try:
        admin.call("GET", "/service/public/v2/api/servicedef/name/hive")
    except (urllib.error.URLError, OSError) as raised:
        pytest.fail(f"no Ranger Admin at {RANGER_URL} ({raised}): start it with "
                    "docker compose -f server/tests/docker-compose.yml --profile ranger up -d --wait")
    for user, groups in GROUP_MEMBERS.items():
        admin.ensure_user(name=user, groups=groups)
    for role, users in ROLE_MEMBERS.items():
        admin.ensure_role(name=role, users=users)
    # The registration script, as the guide tells administrators to run it.
    registered = subprocess.run(
        [sys.executable, str(REGISTER_SCRIPT), "--ranger-url", RANGER_URL, "--username", RANGER_USER,
         "--service-name", SERVICE, "--download-user", RANGER_USER],
        env={**os.environ, "RANGER_ADMIN_PASSWORD": RANGER_PASSWORD}, capture_output=True, text=True, timeout=120)
    assert registered.returncode == 0, registered.stdout + registered.stderr
    assert f"created service {SERVICE!r}" in registered.stdout, registered.stdout
    try:
        # Ranger Admin takes one access policy per resource set, so payroll's deny and
        # allow share a policy.
        for policy in [
            {"name": "analysts read", "resources": resources(table="*"), "policyItems": [item(groups=["analysts"])]},
            {"name": "payroll", "resources": resources(table="payroll"), "policyItems": [item(roles=["auditors"])],
             "denyPolicyItems": [item(users=["alice"])]},
            {"name": "emea only", "policyType": 2, "resources": resources(table="orders", column=None),
             "rowFilterPolicyItems": [item(groups=["analysts"], rowFilterInfo={"filterExpr": "region = 'EMEA'"})]},
            {"name": "hash email", "policyType": 1, "resources": resources(table="orders", column="email"),
             "dataMaskPolicyItems": [item(groups=["analysts"], dataMaskInfo={"dataMaskType": "MASK_HASH"})]},
        ]:
            admin.create_policy(policy=policy)
        yield admin
    finally:
        # Ranger Admin made a tag service for the service and linked it; it goes too. Deleting
        # the service deletes its tagged resources (the tag definition, shared, stays).
        service = admin.call("GET", f"/service/public/v2/api/service/name/{SERVICE}", missing_ok=True) or {}
        for name in (SERVICE, service.get("tagService")):
            if name:
                admin.call("DELETE", f"/service/public/v2/api/service/name/{name}", missing_ok=True)


@pytest.fixture(scope="module")
def server(module_launcher, store, ranger, tmp_path_factory):
    server = start_rbac_server(launcher=module_launcher, store_uri=store.new_database(), env={
        "HARDCHARGER_RBAC_RANGER_URL": RANGER_URL, "HARDCHARGER_RBAC_RANGER_SERVICE_NAME": SERVICE,
        "HARDCHARGER_RBAC_RANGER_USERNAME": RANGER_USER, "HARDCHARGER_RBAC_RANGER_PASSWORD": RANGER_PASSWORD,
        "HARDCHARGER_RBAC_RANGER_POLL_INTERVAL_MS": str(POLL_MS),
        "HARDCHARGER_RBAC_RANGER_AUDIT_URL": SOLR_URL, "HARDCHARGER_RBAC_RANGER_AUDIT_FLUSH_MS": "200",
        "HARDCHARGER_RBAC_RANGER_AUDIT_SPOOL_DIR": str(tmp_path_factory.mktemp("ranger-spool")),
        "HARDCHARGER_ENABLE_METRICS": "true", "HARDCHARGER_METRICS_PORT": "0"})
    server.admin_client = server.admin()
    setup_data(admin=server.admin_client)
    return server


def wait_adopted(server, ranger) -> None:
    """Until the server holds the policy version Ranger Admin is at now."""
    version = ranger.policy_version()
    eventually(lambda: (metric(admin=server.admin_client, name="hardcharger_ranger_policy_version") or 0) >= version,
               what=f"policy version {version}", timeout=30)


def test_policies_written_in_ranger_admin_decide(server, ranger):
    wait_adopted(server=server, ranger=ranger)
    # Groups come from Ranger's user store: alice and dave are analysts there, not in the server.
    assert as_user(server=server, name="alice", sql="SELECT id FROM orders") == ""
    assert as_user(server=server, name="dave", sql="SELECT * FROM payroll") == ""
    assert "no SELECT" in as_user(server=server, name="bob", sql="SELECT id FROM orders")
    # A deny item beats the analysts' allow.
    assert "no SELECT" in as_user(server=server, name="alice", sql="SELECT * FROM payroll")
    # A Ranger role: carol reads payroll and nothing else.
    assert as_user(server=server, name="carol", sql="SELECT * FROM payroll") == ""
    assert "no SELECT" in as_user(server=server, name="carol", sql="SELECT id FROM orders")


def test_row_filters_and_masks_from_ranger_admin_apply(server, ranger):
    wait_adopted(server=server, ranger=ranger)
    rows = server.user(name="dave").run(sql="SELECT id, region, email FROM orders ORDER BY id").to_pylist()
    assert rows == [{"id": 1, "region": "EMEA", "email": hashlib.sha256(b"a@example.com").hexdigest()}]


def test_a_policy_written_in_ranger_admin_takes_effect_within_a_poll(server, ranger):
    bob = server.user(name="bob")
    assert "no SELECT" in error(client=bob, sql="SELECT id FROM orders")
    created = ranger.create_policy(policy={"name": "bob reads orders", "resources": resources(table="orders"),
                                           "policyItems": [item(users=["bob"])]})
    eventually(lambda: error(client=bob, sql="SELECT id FROM orders") == "", what="bob's new policy", timeout=30)
    ranger.delete_policy(policy_id=created["id"])
    eventually(lambda: "no SELECT" in error(client=bob, sql="SELECT id FROM orders"), what="the policy's removal",
               timeout=30)


def solr_documents(query: str) -> list[dict]:
    url = f"{SOLR_URL}/select?" + urllib.parse.urlencode({"q": query, "rows": 100})
    with urllib.request.urlopen(url, timeout=30) as response:
        return json.load(response)["response"]["docs"]


def test_decisions_land_in_rangers_audit_store(server, ranger):
    wait_adopted(server=server, ranger=ranger)
    assert as_user(server=server, name="dave", sql="SELECT id AS e2e_marker_allowed FROM orders") == ""
    assert "no SELECT" in as_user(server=server, name="bob", sql="SELECT id AS e2e_marker_denied FROM orders")

    def documents(user: str, marker: str) -> list[dict]:
        found = solr_documents(query=f'repo:"{SERVICE}" AND reqUser:"{user}"')
        return [d for d in found if marker in d.get("reqData", "")]

    allowed = eventually(lambda: documents(user="dave", marker="e2e_marker_allowed"), what="dave's event", timeout=60)
    denied = eventually(lambda: documents(user="bob", marker="e2e_marker_denied"), what="bob's event", timeout=60)
    assert any(d["result"] == 1 and d["policy"] > 0 for d in allowed), allowed
    assert any(d["result"] == 0 for d in denied), denied
    # Ranger Admin's audit view reads them back from Solr, so they show under Audit > Access.
    page = ranger.call("GET", "/service/assets/accessAudit?" + urllib.parse.urlencode(
        {"repoName": SERVICE, "requestUser": "dave", "pageSize": 100, "startIndex": 0}))
    events = page.get("vXAccessAudits", [])
    assert any("e2e_marker_allowed" in (e.get("requestData") or "") and e.get("accessResult") == 1 for e in events), \
        page


def test_ranger_admin_lists_the_server_as_a_plugin(server, ranger):
    wait_adopted(server=server, ranger=ranger)
    # Plugin Status in Ranger Admin: the server, and the versions it downloaded and uses.
    version = str(ranger.policy_version())

    def ours() -> list[dict]:
        found = ranger.call("GET", "/service/plugins/plugins/info?" + urllib.parse.urlencode({"serviceName": SERVICE}))
        return [p for p in found.get("pluginInfoList", []) if p.get("appType") == "hardcharger"
                and p.get("info", {}).get("policyActiveVersion") == version]

    plugins = eventually(ours, what="the server under Plugin Status", timeout=30)
    assert plugins[0]["info"].get("policyDownloadedVersion") == version, plugins


def test_a_tag_policy_refuses_only_what_carries_its_tag(server, ranger):
    """Ranger Admin linked a tag service to the service, with its EXPIRES_ON deny, and nothing
    was refused above. Now one table is tagged PII and a tag policy denies PII: that table is
    refused, and the rest is the service's policies' to decide."""
    wait_adopted(server=server, ranger=ranger)
    dave = server.user(name="dave")
    assert error(client=dave, sql="SELECT * FROM secrets") == ""
    tag_service = ranger.call("GET", f"/service/public/v2/api/service/name/{SERVICE}")["tagService"]
    ranger.call("POST", "/service/tags/tagdefs", body={"name": "PII", "source": "hardcharger-e2e"},
                missing_ok=True)  # made once; Ranger answers 400 when it exists
    tag = ranger.call("POST", "/service/tags/tags", body={"type": "PII", "source": "hardcharger-e2e"})
    resource = ranger.call("POST", "/service/tags/resources", body={"serviceName": SERVICE, "resourceElements": {
        "catalog": {"values": ["memory"]}, "schema": {"values": ["main"]}, "table": {"values": ["secrets"]}}})
    ranger.call("POST", "/service/tags/tagresourcemaps?" + urllib.parse.urlencode(
        {"tag-guid": tag["guid"], "resource-guid": resource["guid"]}))
    ranger.call("POST", "/service/public/v2/api/policy", body={
        "service": tag_service, "name": f"no pii {SERVICE}", "isEnabled": True,
        "resources": {"tag": {"values": ["PII"]}},
        "denyPolicyItems": [item(groups=["public"], accesses=("hardcharger:select",))]})
    eventually(lambda: error(client=dave, sql="SELECT * FROM secrets") != "", what="the tag's refusal", timeout=30)
    assert "Ranger tag 'PII', which tag policy" in error(client=dave, sql="SELECT * FROM secrets")
    assert error(client=dave, sql="SELECT id FROM orders") == ""
