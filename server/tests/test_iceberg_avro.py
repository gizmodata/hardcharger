"""LOAD iceberg with automatic loading explicitly disabled by the administrator
(autoinstall_known_extensions and autoload_known_extensions are off): iceberg needs avro,
and loads it itself once it is installed. Without it, the error says first what to run.
Needs the network once to INSTALL iceberg and avro (DuckDB's extension repository);
without it these fail, they don't skip. Both LOADs run in the init SQL, before the server
runs anything else (the extensions are DuckDB's prebuilt downloads; see test_geoarrow.py)."""


def test_load_iceberg_without_avro_says_what_to_install(launcher, tmp_path):
    extensions = tmp_path / "extensions"  # empty: neither is installed
    running = launcher.start(args=["--init-sql-commands",
                                   f"SET extension_directory = '{extensions}'; "
                                   "SET autoinstall_known_extensions = false; SET autoload_known_extensions = false; "
                                   "INSTALL iceberg; LOAD iceberg;"],
                             expect_up=False, startup_seconds=120)
    assert running.process.wait(timeout=180) == 1
    log = running.log()
    assert ("init SQL failed: Hardcharger: the iceberg extension needs the avro extension installed. "
            "Run INSTALL avro; then LOAD iceberg again") in log, log


def test_load_iceberg_with_avro_installed_loads_both(launcher, tmp_path):
    extensions = tmp_path / "extensions"
    init = f"SET extension_directory = '{extensions}'; INSTALL iceberg; INSTALL avro; LOAD iceberg;"
    running = launcher.start(args=["--init-sql-commands", init],
                             startup_seconds=120)
    session = running.admin()
    loaded = session.query(sql="SELECT extension_name FROM duckdb_extensions() "
                               "WHERE loaded AND extension_name IN ('iceberg', 'avro') ORDER BY 1")
    assert loaded.column(0).to_pylist() == ["avro", "iceberg"]


def avro_file(path, numbers):
    """An Avro object container file of one record type {n: long}, one block, uncompressed
    (the format's own layout: Avro 1.11 specification, "Object Container Files")."""
    def long(value):
        value = (value << 1) ^ (value >> 63)  # zigzag
        out = bytearray()
        while value & ~0x7F:
            out.append((value & 0x7F) | 0x80)
            value >>= 7
        out.append(value)
        return bytes(out)

    def chars(text):
        data = text.encode()
        return long(len(data)) + data

    schema = '{"type":"record","name":"row","fields":[{"name":"n","type":"long"}]}'
    sync = bytes(range(16))
    rows = b"".join(long(number) for number in numbers)
    path.write_bytes(b"Obj\x01" + long(2) + chars("avro.schema") + chars(schema) + chars("avro.codec") + chars("null")
                     + long(0) + sync + long(len(numbers)) + long(len(rows)) + rows + sync)


def test_a_local_avro_file_is_read(launcher, tmp_path):
    """read_avro() of a file on the server's own disk, by its path and as a file: URL (an
    Iceberg table kept on a disk has its manifests there). The reader asks the file system
    it finds for the path how long the open file is; for a local path that is the server's
    guard of its own files, which answers for the file system that opened the file. (It did
    not: "HardchargerPrivateFiles: GetFileSize is not implemented!".)"""
    extensions = tmp_path / "extensions"
    running = launcher.start(args=["--init-sql-commands", f"SET extension_directory = '{extensions}'; INSTALL avro; LOAD avro;"],
                             startup_seconds=120)
    session = running.admin()
    path = tmp_path / "numbers.avro"
    numbers = [0, 1, -1, 63, 64, -65, 1 << 40, -(1 << 40)]
    avro_file(path=path, numbers=numbers)
    for spelled in (str(path), path.as_uri()):  # file:///C:/... on Windows
        assert session.query(sql=f"SELECT n FROM read_avro('{spelled}')").column(0).to_pylist() == numbers, spelled
