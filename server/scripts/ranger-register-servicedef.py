#!/usr/bin/env python3
"""Register Hardcharger's service definition with Apache Ranger Admin, and create a service.

Ranger Admin has to know the "hardcharger" service type (its resources, access types, row
filter and mask types) before policies can be written for it, and a service of that type
must exist for a Hardcharger server to download policies from (rbac_ranger_service_name).

    RANGER_ADMIN_PASSWORD=... ./ranger-register-servicedef.py \\
        --ranger-url https://ranger.example.com:6182 --username admin \\
        --service-name hardcharger_prod --download-user hardcharger

Run it again after upgrading Hardcharger: an existing service definition is updated in place
(--no-update leaves it), and an existing service is left as it is. Uses only the standard
library. The password comes from RANGER_ADMIN_PASSWORD, never a flag.
"""

from __future__ import annotations

import argparse
import base64
import http.client
import json
import os
import ssl
import sys
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

DEFAULT_SERVICEDEF = Path(__file__).resolve().parent.parent / "src" / "authz" / "ranger" / "servicedef-hardcharger.json"
API = "/service/public/v2/api"


class RangerAdmin:
    def __init__(self, *, url: str, username: str, password: str, ca_file: str | None, dry_run: bool):
        try:
            endpoint = urllib.parse.urlsplit(url=url)
            valid = (endpoint.scheme in ("http", "https") and endpoint.hostname and endpoint.port != 0
                     and not endpoint.netloc.endswith(":") and endpoint.username is None
                     and "?" not in url and "#" not in url and url.isascii() and url.isprintable() and " " not in url)
        except ValueError:
            valid = False
        if not valid:
            raise SystemExit("Use an HTTP or HTTPS base URL with a host and no credentials, query or fragment.")
        self.url = url.rstrip("/")
        self.authorization = "Basic " + base64.b64encode(s=f"{username}:{password}".encode()).decode()
        self.context = ssl.create_default_context(cafile=ca_file) if ca_file else ssl.create_default_context()
        self.dry_run = dry_run

    def call(self, *, method: str, path: str, body: dict | None = None) -> tuple[int, dict | None]:
        if self.dry_run and method != "GET":
            print(f"[dry run] {method} {path}")
            return 200, body
        request = urllib.request.Request(
            url=self.url + API + path,
            method=method,
            data=json.dumps(obj=body).encode() if body is not None else None,
            headers={"Accept": "application/json", "Content-Type": "application/json"},
        )
        request.add_unredirected_header(key="Authorization", val=self.authorization)
        try:
            with urllib.request.urlopen(url=request, context=self.context, timeout=30) as response:
                text = response.read().decode()
                return response.status, json.loads(s=text) if text else None
        except urllib.error.HTTPError as error:
            if error.code == 404:
                return 404, None
            raise SystemExit(f"Ranger Admin refused {method} {path} (HTTP {error.code})") from None
        except (OSError, ValueError, http.client.HTTPException):
            # The response body and transport exceptions can contain request credentials.
            raise SystemExit(f"Ranger Admin request failed for {method} {path}. Check the endpoint and TLS.") from None


def register_servicedef(*, admin: RangerAdmin, servicedef: dict, update: bool) -> None:
    name = servicedef["name"]
    status, existing = admin.call(method="GET", path=f"/servicedef/name/{urllib.parse.quote(name)}")
    if status == 404:
        admin.call(method="POST", path="/servicedef", body=servicedef)
        print(f"created service definition {name!r}")
    elif update:
        # Ranger matches the update to the stored definition by id; item ids in the file are stable.
        admin.call(method="PUT", path=f"/servicedef/name/{urllib.parse.quote(name)}",
                   body={**servicedef, "id": existing["id"]})
        print(f"updated service definition {name!r}")
    else:
        print(f"service definition {name!r} exists; left as it is")


def create_service(*, admin: RangerAdmin, service_type: str, service_name: str, download_users: list[str],
                   common_name: str | None) -> None:
    status, _ = admin.call(method="GET", path=f"/service/name/{urllib.parse.quote(service_name)}")
    if status != 404:
        print(f"service {service_name!r} exists; left as it is")
        return
    configs = {}
    if download_users:
        # Who may download this service's policies, roles and users (Hardcharger's account).
        users = ",".join(download_users)
        configs.update({"policy.download.auth.users": users, "tag.download.auth.users": users,
                        "default.policy.users": users})
    if common_name:
        configs["commonNameForCertificate"] = common_name
    admin.call(method="POST", path="/service", body={
        "name": service_name, "type": service_type, "isEnabled": True,
        "description": "Hardcharger access, row filter and masking policies", "configs": configs,
    })
    print(f"created service {service_name!r} of type {service_type!r}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--ranger-url", required=True, help="Ranger Admin's base URL, e.g. https://ranger.example.com:6182")
    parser.add_argument("--username", default=os.environ.get("RANGER_ADMIN_USER", "admin"),
                        help="a Ranger Admin account allowed to manage service definitions (default: "
                             "$RANGER_ADMIN_USER or admin)")
    parser.add_argument("--servicedef", type=Path, default=DEFAULT_SERVICEDEF, help="the service definition JSON")
    parser.add_argument("--service-name", help="also create a service of this name (rbac_ranger_service_name)")
    parser.add_argument("--download-user", action="append", default=[],
                        help="a Ranger user allowed to download the service's policies (repeatable)")
    parser.add_argument("--common-name", help="the CN of Hardcharger's client certificate, for mutual TLS")
    parser.add_argument("--ca-file", help="PEM CA bundle to verify Ranger Admin's certificate")
    parser.add_argument("--no-update", dest="update", action="store_false",
                        help="leave an existing service definition as it is")
    parser.add_argument("--dry-run", action="store_true", help="read, but print the changes instead of making them")
    args = parser.parse_args()

    password = os.environ.get("RANGER_ADMIN_PASSWORD")
    if not password:
        print("set RANGER_ADMIN_PASSWORD to the Ranger Admin account's password", file=sys.stderr)
        return 2
    servicedef = json.loads(args.servicedef.read_text())
    admin = RangerAdmin(url=args.ranger_url, username=args.username, password=password, ca_file=args.ca_file,
                        dry_run=args.dry_run)
    register_servicedef(admin=admin, servicedef=servicedef, update=args.update)
    if args.service_name:
        create_service(admin=admin, service_type=servicedef["name"], service_name=args.service_name,
                       download_users=args.download_user, common_name=args.common_name)
    return 0


if __name__ == "__main__":
    sys.exit(main())
