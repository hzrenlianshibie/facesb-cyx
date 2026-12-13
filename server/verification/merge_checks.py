"""Independent v3 merge checks. Uses disposable databases and real loopback HTTP."""
import argparse
import ast
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import json
from pathlib import Path
import sqlite3
import tempfile
from unittest.mock import patch
from urllib.parse import quote
from urllib.request import Request
import zipfile

from attendance_server.config import DEMO_DEVICE_ID, DEMO_DEVICE_TOKEN
from attendance_server.models import DeviceEvent
from attendance_server.rules import Schedule, window
from attendance_server.store import AttendanceStore, OperationError, token_digest
from .local import live


def snapshot(path):
    with closing(sqlite3.connect(path)) as conn:
        schema = conn.execute("SELECT type,name,sql FROM sqlite_master WHERE name NOT LIKE 'sqlite_%' ORDER BY type,name").fetchall()
        tables = [row[1] for row in schema if row[0] == "table"]
        rows = {name: conn.execute('SELECT * FROM "' + name + '" ORDER BY rowid').fetchall() for name in tables}
        return schema, rows, conn.execute("PRAGMA user_version").fetchone()[0]


def v2_fixture(path, schema):
    with closing(sqlite3.connect(path)) as conn, conn:
        conn.executescript(schema)
        conn.execute("INSERT INTO devices VALUES ('LEGACY',?)", (token_digest("synthetic-legacy"),))
        conn.executemany("INSERT INTO members VALUES (?,?,'',?)", [("M1", "One", 1), ("M2", "Two", 0)])
        for index, state in enumerate(("synced", "backfilled", "untrusted")):
            occurred = None if state == "untrusted" else "2026-01-01T01:00:00.000000Z"
            received = "2026-01-02T01:00:00.000000Z"
            conn.execute("INSERT INTO events VALUES (?,?,?,?,?,?,?,?,?,?,?)",
                         (index + 1, "LEGACY", str(index), "M1", occurred, received,
                          occurred or received, index * 1000, state, "attendance", "device"))


def verify_migrated(path, before):
    old_schema, old_rows, _ = before
    store = AttendanceStore(path)
    store.initialize()
    with closing(sqlite3.connect(path)) as conn:
        assert conn.execute("PRAGMA user_version").fetchone()[0] == 3
        for name, old in old_rows.items():
            columns = next(sql for kind, table, sql in old_schema if kind == "table" and table == name)
            tree = sqlite3.connect(":memory:")
            try:
                tree.execute(columns)
                names = [row[1] for row in tree.execute('PRAGMA table_info("' + name + '")')]
            finally:
                tree.close()
            current = conn.execute('SELECT ' + ','.join('"' + name + '"' for name in names)
                                   + ' FROM "' + name + '" ORDER BY rowid').fetchall()
            # Migration adds only one internal device; every original row is preserved.
            assert set(old) <= set(current), name
            assert len(current) == len(old) + (name == "devices"), name
        assert conn.execute("PRAGMA integrity_check").fetchone()[0] == "ok"
        assert not conn.execute("PRAGMA foreign_key_check").fetchall()
    once = snapshot(path)
    store.initialize()
    assert snapshot(path) == once, "repeated migration must be idempotent"
    return store


def migration_checks(root, archive, live_db):
    with zipfile.ZipFile(archive) as bundle:
        tree = ast.parse(bundle.read("server/attendance_server/store.py").decode("utf-8-sig"))
    schema = next(ast.literal_eval(node.value) for node in tree.body if isinstance(node, ast.Assign)
                  and any(isinstance(target, ast.Name) and target.id == "SCHEMA" for target in node.targets))
    source = root / "old.sqlite3"
    v2_fixture(source, schema)
    before = snapshot(source)
    store = verify_migrated(source, before)
    assert store.verify_device("synthetic-legacy") == "LEGACY"
    if live_db and live_db.exists():
        copied = root / "current-copy.sqlite3"
        with closing(sqlite3.connect("file:" + quote(live_db.as_posix(), safe="/:") + "?mode=ro", uri=True)) as src:
            with closing(sqlite3.connect(copied)) as dst:
                src.backup(dst)
        verify_migrated(copied, snapshot(copied))
    for cause in ("ddl-collision", "enqueue-fault", "unknown-version"):
        path = root / (cause + ".sqlite3")
        v2_fixture(path, schema)
        with closing(sqlite3.connect(path)) as conn, conn:
            if cause == "ddl-collision": conn.execute("CREATE TABLE commands(incompatible TEXT)")
            if cause == "unknown-version": conn.execute("PRAGMA user_version=99")
        original = snapshot(path)
        try:
            if cause == "enqueue-fault":
                with patch("attendance_server.migration.enqueue", side_effect=RuntimeError("injected migration fault")):
                    AttendanceStore(path).initialize()
            else:
                AttendanceStore(path).initialize()
        except (ValueError, RuntimeError, sqlite3.OperationalError):
            pass
        else:
            raise AssertionError("migration failure must propagate")
        assert snapshot(path) == original, cause
    print("PASS authentic ZIP v2 migration, original rows and credentials, idempotence, readonly live-db copy, failure rollback and unknown version")


def rules_and_atomicity(root):
    schedule = Schedule()
    for clock, expected in (("08:54:59.999999", "outside"), ("08:55:00", "check_in"),
                            ("09:05:59.999999", "check_in"), ("09:06:00", "outside"),
                            ("17:54:59.999999", "outside"), ("17:55:00", "check_out"),
                            ("18:05:59.999999", "check_out"), ("18:06:00", "outside")):
        assert schedule.classify("2026-01-01T" + clock + "+08:00", "synced") == expected
    assert schedule.classify(None, "untrusted") == "review"
    assert schedule.classify("2025-12-31T17:00:00Z", "synced") == "outside"
    for value in ("24:00-25:00", "09:00-08:00", "invalid"):
        try: window(value)
        except ValueError: pass
        else: raise AssertionError("invalid window accepted")
    try: Schedule((535, 545), (545, 550))
    except ValueError: pass
    else: raise AssertionError("overlap accepted")
    store = AttendanceStore(root / "atomic.sqlite3")
    store.initialize()
    store.seed_members([("M", "Synthetic", "")])
    binding, _ = store.issue_code("D", "register")
    def activate(_):
        try: store.activate("D", binding); return "accepted"
        except OperationError: return "rejected"
    with ThreadPoolExecutor(max_workers=2) as pool:
        assert sorted(pool.map(activate, range(2))) == ["accepted", "rejected"]
    before = snapshot(store.path)
    with patch("attendance_server.store.enqueue", side_effect=RuntimeError("injected command persistence fault")):
        try: store.save_member("M", "Synthetic", "", editing=True, active=False)
        except RuntimeError: pass
        else: raise AssertionError("failed enqueue accepted member change")
    assert snapshot(store.path) == before
    print("PASS microsecond window boundaries, invalid/overlap configuration, one-time concurrent activation, atomic disable/command rollback")


def response_checks(root):
    directory = root / "http"
    directory.mkdir()
    store = AttendanceStore(directory / "demo.sqlite3")
    store.initialize()
    store.register_device(DEMO_DEVICE_ID, DEMO_DEVICE_TOKEN)
    for index in range(150):
        key = f"{index:04}-" + "M" * 59
        store.seed_members([(key, "Synthetic", "")])
        assert store.save_member(key, "Synthetic", "", editing=True, active=False)
    with live(directory) as (client, _, _):
        payload = {"events": [{"event_id": f"{index:03}-" + "E" * 124, "device_id": DEMO_DEVICE_ID,
                               "user_id": "DEMO-01", "type": "attendance", "time_state": "synced",
                               "occurred_at": "2026-01-01T01:00:00Z", "uptime_ms": index} for index in range(16)]}
        def wire(path, payload=None):
            data = None if payload is None else json.dumps(payload).encode()
            request = Request(client.base + path, data, {"Authorization": "Bearer " + DEMO_DEVICE_TOKEN,
                                                       "Content-Type": "application/json"})
            with client.opener.open(request, timeout=5) as response: raw = response.read()
            return raw, json.loads(raw)
        raw, first = wire("/api/v1/device/events", payload)
        print("WIRE response_bytes", len(raw), "commands", len(first["commands"]), flush=True)
        assert len(raw) <= 8192, "event receipts plus commands exceed firmware receive budget"
        assert len(first["receipts"]) == 16 and all(r["status"] == "accepted" for r in first["receipts"])
        _, retry = wire("/api/v1/device/events", payload)
        assert len(retry["receipts"]) == 16 and all(r["status"] == "duplicate" for r in retry["receipts"])
        assert first["commands"] == retry["commands"], "pending IDs must remain stable without ack"
        completed = set()
        while True:
            raw, page = wire("/api/v1/device/commands")
            assert len(raw) <= 8192
            if not page["commands"]: break
            _, again = wire("/api/v1/device/commands")
            assert again["commands"] == page["commands"]
            assert "server_time" in page and "server_time" in again
            for command in page["commands"]:
                assert command["command_id"] not in completed
                result = client.request("/api/v1/device/commands/ack", DEMO_DEVICE_TOKEN,
                                        body={"command_id": command["command_id"], "status": "done"})
                assert result["status"] == "done"
                completed.add(command["command_id"])
        assert len(completed) == 150
        with closing(sqlite3.connect(directory / "demo.sqlite3")) as conn:
            assert conn.execute("SELECT COUNT(*) FROM events").fetchone()[0] == 16
    print("PASS actual 8192-byte upload/poll budget, all 16 full-length receipts, duplicate retry and all 150 durable command IDs paged without loss")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--v2-zip", type=Path, required=True)
    parser.add_argument("--live-db-copy-from", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="attendance-v3-extra-") as directory:
        root = Path(directory)
        migration_checks(root, args.v2_zip, args.live_db_copy_from)
        rules_and_atomicity(root)
        response_checks(root)


if __name__ == "__main__":
    main()
