"""Checks for the opt-in scan profile that require no cluster."""

import io
from types import SimpleNamespace

import profile_scan_memory as profile
import test_cluster_memory as memory


def test_linux_peak_rss_keeps_the_kernel_high_water_mark(monkeypatch):
    def status(*, file, mode, encoding):
        assert file == "/proc/123/status"
        return io.StringIO(initial_value="VmHWM: 111 kB\nRssAnon: 8 kB\nRssFile: 2 kB\nName: private\n")

    monkeypatch.setattr(target=memory, name="sys", value=SimpleNamespace(platform="linux"))
    monkeypatch.setattr(target=memory, name="open", value=status, raising=False)
    assert memory.process_memory_bytes(pid=123) == {
        "peak_rss_bytes": 111 * 1024, "rss_anon_bytes": 8 * 1024, "rss_file_bytes": 2 * 1024,
    }
    assert memory.peak_memory_bytes(pid=123) == 111 * 1024


def test_scan_sample_compares_current_values_and_omits_unrelated_fields(monkeypatch):
    class Monitor:
        def rows(self, *, sql):
            assert "hardcharger_metrics()" in sql and "duckdb_memory()" in sql
            return [{"rss_bytes": 700, "engine_bytes": 380, "engine_limit_bytes": 448, "cache_bytes": 360,
                     "extension_bytes": 2, "path": "private", "sql": "private"}]

    monkeypatch.setattr(target=profile, name="process_memory_bytes", value=lambda *, pid: {"peak_rss_bytes": 910})
    assert profile.sample(monitor=Monitor(), pid=123) == {
        "rss_bytes": 700, "engine_bytes": 380, "engine_limit_bytes": 448, "cache_bytes": 360,
        "extension_bytes": 2, "peak_rss_bytes": 910, "rss_minus_engine_bytes": 320,
    }
