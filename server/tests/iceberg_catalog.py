"""Iceberg tables for tests, and the REST catalog servers read them through.

A `Warehouse` keeps tables under the test's directory with PyIceberg (a SQL catalog in a SQLite
file beside them), so a test commits to a table as another engine would: appends, an overwrite, a
delete, a rollback, a change of its columns, an equality delete file. A `Catalog` is an Iceberg REST
catalog over a warehouse for a server to attach: it answers what a reader asks, takes a writer's
commits, and records the tables it was asked for, so a test with a catalog for each node sees which
node read which table, and can commit while a statement runs (`CommitAt`)."""

import http.server
import json
import pathlib
import threading
import time
import uuid

import pyarrow as pa
import pyarrow.parquet
from pyiceberg.catalog.sql import SqlCatalog
from pyiceberg.exceptions import CommitFailedException, NoSuchTableError
from pyiceberg.io.pyarrow import schema_to_pyarrow
from pyiceberg.manifest import (DataFile, DataFileContent, FileFormat, ManifestContent, ManifestEntry, ManifestEntryStatus,
                                ManifestWriterV2)
from pyiceberg.table import CommitTableRequest
from pyiceberg.table.snapshots import Operation
from pyiceberg.table.update.snapshot import _FastAppendFiles
from pyiceberg.typedef import Record

from conftest import free_port

NAMESPACE = "ns"


class Warehouse:
    """Tables of the namespace `ns` under `directory`, or with their files under `location` (an
    s3:// prefix, read and written with `properties`: PyIceberg's s3.* file IO settings)."""

    def __init__(self, directory: pathlib.Path, location: str | None = None, properties: dict | None = None):
        directory.mkdir(parents=True, exist_ok=True)
        self.directory = directory
        self.lock = threading.RLock()  # one commit or load at a time: SQLite, and a test's own ordering
        self.catalog = SqlCatalog("tests", uri=f"sqlite:///{directory / 'catalog.db'}",
                                  warehouse=location or f"file://{directory / 'warehouse'}", **(properties or {}))
        self.catalog.create_namespace(NAMESPACE)

    def create(self, name: str, rows: pa.Table, files: int = 1, properties: dict | None = None):
        """A new table with `rows` in `files` data files of equal length (one append each)."""
        with self.lock:
            table = self.catalog.create_table(f"{NAMESPACE}.{name}", schema=rows.schema, properties=properties or {})
            step = -(-rows.num_rows // files)
            for start in range(0, rows.num_rows, step):
                table.append(rows.slice(offset=start, length=step))
            return table

    def table(self, name: str):
        with self.lock:
            return self.catalog.load_table(f"{NAMESPACE}.{name}")

    def names(self) -> list[str]:
        with self.lock:
            return sorted(identifier[-1] for identifier in self.catalog.list_tables(NAMESPACE))

    def snapshot_id(self, name: str) -> int:
        """The table's current snapshot."""
        return self.table(name=name).metadata.current_snapshot_id

    def rollback(self, name: str, snapshot_id: int):
        with self.lock:
            self.table(name=name).manage_snapshots().rollback_to_snapshot(snapshot_id=snapshot_id).commit()

    def equality_delete(self, name: str, column: str, values: list) -> int:
        """A new snapshot of the table with an equality delete file: the rows written before it
        whose `column` is one of `values` are deleted. Gives the snapshot's id. (PyIceberg writes
        no delete files itself: the file and its manifest are put together here.)"""
        with self.lock:
            table = self.table(name=name)
            field = table.schema().find_field(column)
            deleted = pa.table({column: values}, schema=schema_to_pyarrow(table.schema().select(column)))
            path = f"{table.location()}/data/equality-delete-{uuid.uuid4()}.parquet"
            with table.io.new_output(path).create() as out:
                pa.parquet.write_table(deleted, out)
            delete_file = DataFile.from_args(
                content=DataFileContent.EQUALITY_DELETES, file_path=path, file_format=FileFormat.PARQUET, partition=Record(),
                record_count=deleted.num_rows, file_size_in_bytes=len(table.io.new_input(path)), equality_ids=[field.field_id],
                spec_id=table.metadata.default_spec_id, sort_order_id=None, key_metadata=None)
            with table.transaction() as transaction:
                with _AddDeleteFiles(operation=Operation.OVERWRITE, transaction=transaction, io=table.io) as snapshot:
                    snapshot.delete_files = [delete_file]
            return self.snapshot_id(name=name)


class _DeleteManifest(ManifestWriterV2):
    def content(self) -> ManifestContent:
        return ManifestContent.DELETES

    @property
    def _meta(self) -> dict:
        return {**super()._meta, "content": "deletes"}


class _AddDeleteFiles(_FastAppendFiles):
    """A snapshot that keeps the table's manifests and adds one of `delete_files`."""

    delete_files = ()

    def _manifests(self):
        metadata = self._transaction.table_metadata
        with _DeleteManifest(metadata.spec(), self.schema(), self.new_manifest_output(), self._snapshot_id, self._compression) as writer:
            for delete_file in self.delete_files:
                writer.add(ManifestEntry.from_args(status=ManifestEntryStatus.ADDED, snapshot_id=self._snapshot_id, sequence_number=None,
                                                   file_sequence_number=None, data_file=delete_file))
        return super()._manifests() + [writer.to_manifest_file()]


class CommitAt:
    """Commits to `table` when the catalog servers it is given to (`on_load`) are asked for it the
    `load`th time between them, before that request is answered. It waits a few milliseconds first,
    so the commit is written after every transaction that started before the request (a reader
    reads the table as it was when its transaction started). Records which servers were asked for
    the table after the commit (`after`)."""

    def __init__(self, table: str, commit, load: int = 1):
        self.table, self.commit, self.load = table, commit, load
        self.lock = threading.Lock()
        self.loads = 0
        self.done = False
        self.after = []

    def before(self, catalog, name: str):
        if name != self.table:
            return
        with self.lock:
            if self.done:
                self.after.append(catalog)
                return
            self.loads += 1
            if self.loads == self.load:
                time.sleep(0.01)
                self.commit()
                self.done = True

    def read(self, catalog, name: str):
        pass


class Catalog(http.server.ThreadingHTTPServer):
    """An Iceberg REST catalog over `warehouse`, on a port of its own."""

    def __init__(self, warehouse: Warehouse):
        self.warehouse = warehouse
        self.loads = []    # the tables asked for, in order
        self.commits = []  # the tables committed to through this server, in order
        self.unknown = []  # requests it has no answer for
        self.requests = []  # (method, path) of every request, in order
        self.answered = []  # (table, the snapshot it was at in the answer) for every table asked for, in order
        self.on_load = None  # a CommitAt (or anything with its before and read), or nothing
        super().__init__(("127.0.0.1", free_port()), _Request)
        threading.Thread(target=self.serve_forever, daemon=True).start()

    @property
    def endpoint(self) -> str:
        return f"http://127.0.0.1:{self.server_port}"

    def attach_sql(self, alias: str = "ice") -> str:
        return f"ATTACH 'warehouse' AS {alias} (TYPE iceberg, ENDPOINT '{self.endpoint}', AUTHORIZATION_TYPE 'none')"

    def close(self):
        self.shutdown()
        self.server_close()


def _loaded(table) -> dict:
    return {"metadata-location": table.metadata_location, "metadata": json.loads(table.metadata.model_dump_json()), "config": {}}


class _Request(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.requests.append((self.command, self.path))
        parts = [part for part in self.path.split("?")[0].split("/") if part]
        warehouse = self.server.warehouse
        if parts[:2] == ["v1", "config"]:
            return self.answer(status=200, body={"defaults": {}, "overrides": {}})
        if parts == ["v1", "namespaces"]:
            return self.answer(status=200, body={"namespaces": [[NAMESPACE]]})
        if parts == ["v1", "namespaces", NAMESPACE]:
            return self.answer(status=200, body={"namespace": [NAMESPACE], "properties": {}})
        if parts == ["v1", "namespaces", NAMESPACE, "tables"]:
            return self.answer(status=200, body={"identifiers": [{"namespace": [NAMESPACE], "name": name} for name in warehouse.names()]})
        if len(parts) == 5 and parts[:4] == ["v1", "namespaces", NAMESPACE, "tables"]:
            if self.server.on_load:
                self.server.on_load.before(catalog=self.server, name=parts[4])
            try:
                body = _loaded(warehouse.table(name=parts[4]))
            except NoSuchTableError:
                return self.missing()
            self.server.loads.append(parts[4])
            self.server.answered.append((parts[4], body["metadata"].get("current-snapshot-id")))
            if self.server.on_load:
                self.server.on_load.read(catalog=self.server, name=parts[4])
            return self.answer(status=200, body=body)
        return self.missing()

    do_HEAD = do_GET

    def do_POST(self):
        self.server.requests.append((self.command, self.path))
        parts = [part for part in self.path.split("?")[0].split("/") if part]
        body = json.loads(self.rfile.read(int(self.headers.get("Content-Length", "0"))) or b"{}")
        warehouse = self.server.warehouse
        if len(parts) == 5 and parts[:4] == ["v1", "namespaces", NAMESPACE, "tables"]:
            changes = [(parts[4], body)]
        elif parts == ["v1", "transactions", "commit"]:
            changes = [(change["identifier"]["name"], change) for change in body.get("table-changes", [])]
        else:
            return self.missing(body=body)
        answer = {}
        with warehouse.lock:
            for name, change in changes:
                request = CommitTableRequest.model_validate({**change, "identifier": {"namespace": [NAMESPACE], "name": name}})
                try:
                    done = warehouse.catalog.commit_table(warehouse.table(name=name), request.requirements, request.updates)
                except NoSuchTableError:
                    return self.missing(body=body)
                except CommitFailedException as error:
                    return self.answer(status=409, body={"error": {"message": str(error), "type": "CommitFailedException", "code": 409}})
                self.server.commits.append(name)
                answer = {"metadata-location": done.metadata_location, "metadata": json.loads(done.metadata.model_dump_json())}
        if parts[:2] == ["v1", "transactions"]:
            return self.answer(status=204, body=None)
        return self.answer(status=200, body=answer)

    def missing(self, body=None):
        self.server.unknown.append((self.command, self.path, body))
        self.answer(status=404, body={"error": {"message": "not in this catalog: " + self.path, "type": "NoSuchTableException", "code": 404}})

    def answer(self, status: int, body: dict | None):
        data = b"" if body is None else json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)

    def log_message(self, *arguments):
        pass
