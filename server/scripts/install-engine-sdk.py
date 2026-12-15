#!/usr/bin/env python3
"""Install a verified Hardcharger Engine release SDK into the dependency prefix."""

import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import tempfile
import time

REPO = "https://github.com/gizmodata/hardcharger-engine"


def retrying(what, command):
    """Run a network command, retrying with exponential backoff (server/scripts/download.sh's
    attempts, waits and limit: 5 attempts, 2, 4, 8, 16 s, 300 s in all). Returns its stdout."""
    attempts = int(os.environ.get("HARDCHARGER_DOWNLOAD_ATTEMPTS", "5"))
    wait = int(os.environ.get("HARDCHARGER_DOWNLOAD_FIRST_WAIT", "2"))
    limit = int(os.environ.get("HARDCHARGER_DOWNLOAD_MAX_SECONDS", "300"))
    start = time.monotonic()
    for attempt in range(1, attempts + 1):
        result = subprocess.run(args=command, stdout=subprocess.PIPE, text=True)
        if result.returncode == 0:
            return result.stdout
        print(f"{what} failed (attempt {attempt} of {attempts}): exit status {result.returncode}",
              file=sys.stderr)
        if attempt == attempts or time.monotonic() - start + wait >= limit:
            break
        print(f"Retrying {what} in {wait} s", file=sys.stderr)
        time.sleep(wait)
        wait *= 2
    raise subprocess.CalledProcessError(returncode=result.returncode, cmd=command)


def download(url, dest):
    retrying(what=f"Download of {url}",
             command=["curl", "--fail", "--silent", "--show-error", "--location",
                      "--proto", "=https", "--proto-redir", "=https", "--connect-timeout", "30",
                      "--output", str(dest), url])


def install(archive, checksums, commit, platform, destination, stage):
    name = archive.name
    entries = re.findall(r"^([a-f0-9]{64})  (?:\./)?" + re.escape(name) + "$", checksums, re.MULTILINE)
    digest = hashlib.sha256()
    with archive.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    if entries != [digest.hexdigest()]:
        raise ValueError(f"Checksum mismatch or missing checksum for {name}")
    with tarfile.open(archive, "r:gz") as package:
        package.extractall(stage, filter="data")
    metadata = stage / "share/hardcharger-engine"
    if (metadata / "commit").read_text().strip() != commit or (metadata / "platform").read_text().strip() != platform:
        raise ValueError(f"SDK provenance differs from requested {platform} at {commit}")
    if not (stage / "include/duckdb_v2.h").is_file():
        raise ValueError("SDK is missing its embedded API header")
    previous = stage.parent / "previous"
    if destination.exists():
        destination.rename(previous)
    try:
        stage.rename(destination)
    except OSError:
        if previous.exists():
            previous.rename(destination)
        raise


def verified_checksums(manifest, pin):
    expected = re.search(pattern=r"^HARDCHARGER_ENGINE_MANIFEST_SHA256=([a-f0-9]{64})$", string=pin,
                         flags=re.MULTILINE)
    data = manifest.read_bytes()
    digest = hashlib.sha256()
    digest.update(data)
    if expected is None or digest.hexdigest() != expected.group(1):
        raise ValueError("Engine SHA256SUMS differs from the pinned release manifest")
    return data.decode(encoding="utf-8")


def main(platform, deps):
    pin = Path(__file__).with_name("duckdb-source.sh").read_text()
    commit = re.search(r"^DUCKDB_COMMIT=([a-f0-9]{40})$", pin, re.MULTILINE).group(1)
    tag = re.search(r"^HARDCHARGER_ENGINE_TAG=(v[0-9.]+)$", pin, re.MULTILINE).group(1)
    ref = "refs/tags/" + tag
    output = retrying(what=f"git ls-remote {REPO}.git", command=["git", "ls-remote", REPO + ".git", ref, ref + "^{}"])
    refs = {item: sha for sha, item in (line.split() for line in output.splitlines())}
    if refs.get(ref + "^{}", refs.get(ref)) != commit:
        raise ValueError(f"Published engine tag {tag} differs from the pinned commit {commit}")
    deps.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="engine-sdk-", dir=deps) as temp:
        work = Path(temp)
        filename = f"hardcharger-engine-sdk-{platform}.tar.gz"
        base = f"{REPO}/releases/download/{tag}/"
        manifest = work / "SHA256SUMS"
        download(url=base + "SHA256SUMS", dest=manifest)
        checksums = verified_checksums(manifest=manifest, pin=pin)
        download(url=base + filename, dest=work / filename)
        install(archive=work / filename, checksums=checksums, commit=commit, platform=platform,
                destination=deps / "duckdb-install", stage=work / "new")
    print(f"Installed {platform} engine SDK at {commit}")


if __name__ == "__main__":
    main(sys.argv[1], Path(sys.argv[2]).resolve())
