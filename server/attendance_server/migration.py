"""Transactional upgrade of the v2 SQLite schema to user_version 3."""
import secrets

DDL = (
    "ALTER TABLE devices ADD COLUMN status TEXT NOT NULL DEFAULT 'active'",
    "ALTER TABLE devices ADD COLUMN managed_by_admin INTEGER NOT NULL DEFAULT 0",
    "ALTER TABLE devices ADD COLUMN code_digest TEXT",
    "ALTER TABLE devices ADD COLUMN expires_at TEXT",
    "ALTER TABLE devices ADD COLUMN code_attempts INTEGER NOT NULL DEFAULT 0",
    "ALTER TABLE devices ADD COLUMN check_in_window TEXT NOT NULL DEFAULT ''",
    "ALTER TABLE devices ADD COLUMN check_out_window TEXT NOT NULL DEFAULT ''",
    "ALTER TABLE events ADD COLUMN classification TEXT NOT NULL DEFAULT 'review'",
    """CREATE TABLE inactive_periods (
           id INTEGER PRIMARY KEY, user_id TEXT NOT NULL REFERENCES members(user_id),
           since TEXT NOT NULL, until_at TEXT)""",
    "CREATE INDEX periods_by_user ON inactive_periods(user_id, since)",
    """CREATE TABLE commands (
           command_id INTEGER PRIMARY KEY, device_id TEXT NOT NULL REFERENCES devices(device_id),
           period_id INTEGER NOT NULL REFERENCES inactive_periods(id), status TEXT NOT NULL DEFAULT 'pending',
           reason TEXT NOT NULL DEFAULT '', UNIQUE(device_id, period_id))""",
    "CREATE INDEX commands_by_device ON commands(device_id,status,command_id)",
    """CREATE TABLE enroll_commands (
           command_id INTEGER PRIMARY KEY, device_id TEXT NOT NULL REFERENCES devices(device_id),
           user_id TEXT NOT NULL REFERENCES members(user_id), status TEXT NOT NULL DEFAULT 'pending',
           reason TEXT NOT NULL DEFAULT '', photo_path TEXT NOT NULL DEFAULT '',
           command_type TEXT NOT NULL DEFAULT 'enroll_photo', created_at TEXT NOT NULL)""",
    "CREATE INDEX enroll_by_device ON enroll_commands(device_id,status,command_id)",
    """CREATE TABLE device_settings (
           key TEXT PRIMARY KEY, value TEXT NOT NULL)""",
    """CREATE TABLE delete_commands (
           command_id INTEGER PRIMARY KEY, device_id TEXT NOT NULL REFERENCES devices(device_id),
           user_id TEXT NOT NULL, member_name TEXT NOT NULL DEFAULT '',
           status TEXT NOT NULL DEFAULT 'pending', reason TEXT NOT NULL DEFAULT '')""",
    "CREATE INDEX delete_by_device ON delete_commands(device_id,status,command_id)",
)
MANUAL_DEVICE = "管理 补录"
ENROLL_DDL = (
    """CREATE TABLE IF NOT EXISTS enroll_commands (
           command_id INTEGER PRIMARY KEY, device_id TEXT NOT NULL REFERENCES devices(device_id),
           user_id TEXT NOT NULL REFERENCES members(user_id), status TEXT NOT NULL DEFAULT 'pending',
           reason TEXT NOT NULL DEFAULT '', photo_path TEXT NOT NULL DEFAULT '',
           command_type TEXT NOT NULL DEFAULT 'enroll_photo', created_at TEXT NOT NULL)""",
    "CREATE INDEX IF NOT EXISTS enroll_by_device ON enroll_commands(device_id,status,command_id)",
    """CREATE TABLE IF NOT EXISTS device_settings (
           key TEXT PRIMARY KEY, value TEXT NOT NULL)""",
    """CREATE TABLE IF NOT EXISTS delete_commands (
           command_id INTEGER PRIMARY KEY, device_id TEXT NOT NULL REFERENCES devices(device_id),
           user_id TEXT NOT NULL, member_name TEXT NOT NULL DEFAULT '',
           status TEXT NOT NULL DEFAULT 'pending', reason TEXT NOT NULL DEFAULT '')""",
    "CREATE INDEX IF NOT EXISTS delete_by_device ON delete_commands(device_id,status,command_id)",
)


def next_command_id(conn):
    row = conn.execute(
        "SELECT MAX(v) AS m FROM ("
        "SELECT COALESCE(MAX(command_id), 0) AS v FROM commands "
        "UNION ALL SELECT COALESCE(MAX(command_id), 0) AS v FROM enroll_commands "
        "UNION ALL SELECT COALESCE(MAX(command_id), 0) AS v FROM delete_commands)"
    ).fetchone()
    return int(row[0]) + 1


def enqueue(conn, period_id):
    devices = [r[0] for r in conn.execute("SELECT device_id FROM devices WHERE status IN ('active','disabled','pending')")]
    if not devices:
        return
    base_id = next_command_id(conn)
    conn.executemany(
        "INSERT INTO commands(command_id,device_id,period_id) VALUES (?,?,?)",
        [(base_id + idx, device_id, period_id) for idx, device_id in enumerate(devices)],
    )


def migrate(conn, schedule):
    version = conn.execute("PRAGMA user_version").fetchone()[0]
    if version == 3:
        for sql in ENROLL_DDL:
            conn.execute(sql)
        cols = {r[1] for r in conn.execute("PRAGMA table_info(enroll_commands)")}
        if "photo_path" not in cols:
            conn.execute("ALTER TABLE enroll_commands ADD COLUMN photo_path TEXT NOT NULL DEFAULT ''")
        if "command_type" not in cols:
            conn.execute("ALTER TABLE enroll_commands ADD COLUMN command_type TEXT NOT NULL DEFAULT 'enroll_photo'")
        dev_cols = {r[1] for r in conn.execute("PRAGMA table_info(devices)")}
        if "code_attempts" not in dev_cols:
            conn.execute("ALTER TABLE devices ADD COLUMN code_attempts INTEGER NOT NULL DEFAULT 0")
        if "check_in_window" not in dev_cols:
            conn.execute("ALTER TABLE devices ADD COLUMN check_in_window TEXT NOT NULL DEFAULT ''")
        if "check_out_window" not in dev_cols:
            conn.execute("ALTER TABLE devices ADD COLUMN check_out_window TEXT NOT NULL DEFAULT ''")
        return
    if version != 0:
        raise ValueError(f"Unsupported database schema version {version}")
    for sql in DDL:
        conn.execute(sql)
    for row in conn.execute("SELECT id, occurred_at, time_state FROM events"):
        conn.execute("UPDATE events SET classification=? WHERE id=?",
                     (schedule.classify(row["occurred_at"], row["time_state"]), row["id"]))
    for row in conn.execute("SELECT user_id FROM members WHERE active=0"):
        period = conn.execute("INSERT INTO inactive_periods(user_id,since) VALUES (?,?)",
                              (row["user_id"], "0001-01-01T00:00:00.000000Z"))
        enqueue(conn, period.lastrowid)
    conn.execute("INSERT INTO devices(device_id,token_digest,status) VALUES (?,?,'internal')",
                 (MANUAL_DEVICE, secrets.token_hex(32)))
    conn.execute("PRAGMA user_version=3")
