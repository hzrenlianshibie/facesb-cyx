import hashlib
import io
import secrets
from datetime import UTC, datetime, timedelta
import sqlite3
from collections.abc import Iterator, Sequence
from contextlib import contextmanager
from pathlib import Path

from PIL import Image, ImageOps, UnidentifiedImageError

from .migration import MANUAL_DEVICE, enqueue, migrate, next_command_id
from .rules import Schedule, format_clock, format_window, window
from .models import DeviceEvent, RecordFilters, SHANGHAI, utc_text

PAGE_SIZE = 25
MAX_ENROLL_PHOTOS = 10
MAX_ENROLL_PHOTO_BYTES = 10 * 1024 * 1024
DEFAULT_COOLDOWN_SECONDS = 30
MIN_COOLDOWN_SECONDS = 1
MAX_COOLDOWN_SECONDS = 3600
MAX_BINDING_CODE_ATTEMPTS = 5
INVITE_VALIDITY = {
    "1h": timedelta(hours=1),
    "24h": timedelta(hours=24),
    "3d": timedelta(days=3),
    "7d": timedelta(days=7),
}
INVITE_KINDS = ("once", "single", "generic")

SCHEMA = """
CREATE TABLE IF NOT EXISTS members (
    user_id TEXT PRIMARY KEY,
    name TEXT NOT NULL,
    spoken_name TEXT NOT NULL DEFAULT '',
    active INTEGER NOT NULL DEFAULT 1 CHECK (active IN (0, 1))
);

CREATE TABLE IF NOT EXISTS devices (
    device_id TEXT PRIMARY KEY,
    token_digest TEXT NOT NULL UNIQUE
);

CREATE TABLE IF NOT EXISTS events (
    id INTEGER PRIMARY KEY,
    device_id TEXT NOT NULL REFERENCES devices(device_id),
    event_id TEXT NOT NULL,
    user_id TEXT NOT NULL REFERENCES members(user_id),
    occurred_at TEXT,
    received_at TEXT NOT NULL,
    query_at TEXT NOT NULL,
    uptime_ms INTEGER NOT NULL,
    time_state TEXT NOT NULL CHECK (time_state IN ('synced', 'backfilled', 'untrusted')),
    type TEXT NOT NULL CHECK (type = 'attendance'),
    source TEXT NOT NULL DEFAULT 'device',
    UNIQUE (device_id, event_id)
);

CREATE INDEX IF NOT EXISTS events_by_time ON events(query_at DESC, id DESC);
CREATE INDEX IF NOT EXISTS events_by_member ON events(user_id, query_at DESC, id DESC);
CREATE INDEX IF NOT EXISTS events_by_device ON events(device_id, query_at DESC, id DESC);
"""


def token_digest(token: str) -> str:
    return hashlib.sha256(token.encode("utf-8")).hexdigest()


class OperationError(ValueError):
    def __init__(self, status, reason):
        self.status = status
        super().__init__(reason)


def now_text():
    return utc_text(datetime.now(UTC))


class AttendanceStore:
    def __init__(self, path: Path, schedule: Schedule = Schedule()):
        self.schedule = schedule
        self.path = path

    @contextmanager
    def connect(self) -> Iterator[sqlite3.Connection]:
        conn = sqlite3.connect(self.path, timeout=8, isolation_level=None)
        conn.row_factory = sqlite3.Row
        try:
            conn.execute("PRAGMA foreign_keys = ON")
            yield conn
        finally:
            conn.close()

    def initialize(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        with self.connect() as conn:
            conn.execute("PRAGMA journal_mode = WAL")
            with conn:
                conn.executescript(f"BEGIN IMMEDIATE;\n{SCHEMA}")
                migrate(conn, self.schedule)
                conn.execute("""CREATE TABLE IF NOT EXISTS member_invites (
                    digest TEXT PRIMARY KEY, device_id TEXT NOT NULL REFERENCES devices(device_id),
                    expires_at TEXT NOT NULL)""")
                self._ensure_invite_columns(conn)

    def register_device(self, device_id: str, token: str) -> None:
        with self.connect() as conn:
            conn.execute(
                """INSERT INTO devices(device_id, token_digest) VALUES (?, ?)
                   ON CONFLICT(device_id) DO UPDATE SET token_digest=excluded.token_digest
                   WHERE devices.managed_by_admin=0 AND devices.status='active'""",
                (device_id, token_digest(token)),
            )

    def verify_device(self, token: str) -> str | None:
        with self.connect() as conn:
            row = conn.execute(
                "SELECT device_id FROM devices WHERE token_digest = ? AND status='active'", (token_digest(token),)
            ).fetchone()
        return row["device_id"] if row else None

    def seed_members(self, members: Sequence[tuple[str, str, str]]) -> None:
        with self.connect() as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            conn.executemany(
                """INSERT INTO members(user_id, name, spoken_name) VALUES (?, ?, ?)
                   ON CONFLICT(user_id) DO NOTHING""",
                members,
            )

    def list_members(self, *, active_only: bool = False) -> list[dict]:
        query = "SELECT user_id, name, spoken_name, active FROM members"
        if active_only:
            query += " WHERE active = 1"
        with self.connect() as conn:
            return [dict(row) for row in conn.execute(query + " ORDER BY user_id")]

    def get_member(self, user_id: str) -> dict | None:
        with self.connect() as conn:
            row = conn.execute("SELECT * FROM members WHERE user_id = ?", (user_id,)).fetchone()
        return dict(row) if row else None

    def save_member(self, user_id: str, name: str, spoken_name: str, *, editing: bool,
                    active: bool) -> bool:
        with self.connect() as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            old = conn.execute("SELECT active FROM members WHERE user_id=?", (user_id,)).fetchone()
            if editing and old and active and not old["active"]:
                outstanding = conn.execute("""SELECT 1 FROM commands c JOIN inactive_periods p
                    ON p.id=c.period_id WHERE p.user_id=? AND c.status!='done' LIMIT 1""", (user_id,)).fetchone()
                if outstanding:
                    raise OperationError(409, "delete_pending")
            if editing:
                result = conn.execute(
                    "UPDATE members SET name = ?, spoken_name = ?, active = ? WHERE user_id = ?",
                    (name, spoken_name, active, user_id),
                )
            else:
                result = conn.execute(
                    """INSERT INTO members(user_id, name, spoken_name, active) VALUES (?, ?, ?, ?)
                       ON CONFLICT(user_id) DO NOTHING""",
                    (user_id, name, spoken_name, active),
                )
            if result.rowcount != 1:
                return False
            if not active and (not old or old["active"]):
                period = conn.execute("INSERT INTO inactive_periods(user_id,since) VALUES (?,?)",
                                      (user_id, now_text()))
                enqueue(conn, period.lastrowid)
            elif active and old and not old["active"]:
                conn.execute("UPDATE inactive_periods SET until_at=? WHERE user_id=? AND until_at IS NULL",
                             (now_text(), user_id))
            return True

    def delete_member(self, user_id: str) -> bool:
        photos_to_delete: list[str] = []
        with self.connect() as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            member = conn.execute("SELECT name FROM members WHERE user_id = ?", (user_id,)).fetchone()
            if not member:
                return False
            member_name = member["name"]
            photos_to_delete = [
                row["photo_path"]
                for row in conn.execute("SELECT photo_path FROM enroll_commands WHERE user_id = ?", (user_id,))
                if row["photo_path"]
            ]
            conn.execute("DELETE FROM enroll_commands WHERE user_id = ?", (user_id,))
            conn.execute("DELETE FROM events WHERE user_id = ?", (user_id,))
            conn.execute(
                "DELETE FROM commands WHERE period_id IN (SELECT id FROM inactive_periods WHERE user_id = ?)",
                (user_id,),
            )
            conn.execute("DELETE FROM inactive_periods WHERE user_id = ?", (user_id,))
            devices = [
                r[0]
                for r in conn.execute("SELECT device_id FROM devices WHERE status IN ('active','disabled','pending')")
            ]
            for device_id in devices:
                pending = conn.execute(
                    "SELECT 1 FROM delete_commands WHERE device_id=? AND user_id=? AND status!='done' LIMIT 1",
                    (device_id, user_id),
                ).fetchone()
                if not pending:
                    cmd_id = next_command_id(conn)
                    conn.execute(
                        "INSERT INTO delete_commands(command_id,device_id,user_id,member_name,status,reason) "
                        "VALUES (?,?,?,?,'pending','')",
                        (cmd_id, device_id, user_id, member_name),
                    )
            conn.execute("DELETE FROM members WHERE user_id = ?", (user_id,))
        for rel_name in photos_to_delete:
            self._delete_photo_file(rel_name)
        return True

    def ingest(self, device_id: str, events: list[DeviceEvent], received: str) -> list[dict]:
        receipts = []
        with self.connect() as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            for event in events:
                receipt = {"event_id": event.event_id}
                if event.device_id != device_id:
                    receipts.append(receipt | {"status": "rejected", "reason": "device_mismatch"})
                    continue
                seen = conn.execute(
                    "SELECT 1 FROM events WHERE device_id = ? AND event_id = ?",
                    (device_id, event.event_id),
                ).fetchone()
                if seen:
                    receipts.append(receipt | {"status": "duplicate"})
                    continue
                member = conn.execute(
                    "SELECT active FROM members WHERE user_id = ?", (event.user_id,)
                ).fetchone()
                occurred = utc_text(event.occurred_at) if event.occurred_at else None
                inactive = None
                if occurred and event.time_state != "untrusted":
                    inactive = conn.execute("""SELECT 1 FROM inactive_periods WHERE user_id=?
                        AND since<=? AND (until_at IS NULL OR until_at>?) LIMIT 1""",
                        (event.user_id, occurred, occurred)).fetchone()
                if member is None or inactive:
                    reason = "unknown_member" if member is None else "inactive_member"
                    receipts.append(receipt | {"status": "rejected", "reason": reason})
                    continue
                query_at = received if event.time_state == "untrusted" else occurred
                device_schedule = self._device_schedule(conn, device_id)
                conn.execute(
                    """INSERT INTO events
                       (device_id, event_id, user_id, occurred_at, received_at, query_at,
                        uptime_ms, time_state, type, classification) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
                    (device_id, event.event_id, event.user_id, occurred, received, query_at,
                     event.uptime_ms, event.time_state, event.type, device_schedule.classify(occurred, event.time_state)),
                )
                receipts.append(receipt | {"status": "accepted"})
        return receipts

    def query(self, filters: RecordFilters) -> dict:
        start, end = filters.utc_bounds()
        conditions = []
        parameters = []
        for clause, value in (
            ("e.query_at >= ?", start),
            ("e.query_at < ?", end),
            ("e.user_id = ?", filters.user_id),
            ("e.device_id = ?", filters.device_id),
            ("e.event_id = ?", filters.event_id),
        ):
            if value is not None:
                conditions.append(clause)
                parameters.append(value)
        where = " WHERE " + " AND ".join(conditions) if conditions else ""

        with self.connect() as conn, conn:
            conn.execute("BEGIN")
            counts = conn.execute(
                f"""SELECT COUNT(*) AS total,
                       COALESCE(SUM(e.time_state = 'untrusted'), 0) AS needs_review
                    FROM events e{where}""",
                parameters,
            ).fetchone()
            rows = conn.execute(
                f"""SELECT e.event_id, e.device_id, e.user_id, m.name AS user_name,
                           e.occurred_at, e.received_at, e.query_at, e.time_state, e.type, e.source, e.classification
                    FROM events e JOIN members m ON m.user_id = e.user_id{where}
                    ORDER BY e.query_at DESC, e.id DESC LIMIT ? OFFSET ?""",
                (*parameters, PAGE_SIZE, PAGE_SIZE * (filters.page - 1)),
            )
            return {
                "items": [dict(row) for row in rows],
                "total": counts["total"],
                "needs_review": counts["needs_review"],
                "page": filters.page,
                "page_size": PAGE_SIZE,
            }

    def _device_schedule(self, conn: sqlite3.Connection, device_id: str) -> Schedule:
        row = conn.execute(
            "SELECT check_in_window, check_out_window FROM devices WHERE device_id = ?",
            (device_id,),
        ).fetchone()
        arrival = window(row["check_in_window"]) if row and row["check_in_window"] else self.schedule.arrival
        departure = window(row["check_out_window"]) if row and row["check_out_window"] else self.schedule.departure
        return Schedule(arrival=arrival, departure=departure)

    def devices(self):
        with self.connect() as conn:
            rows = conn.execute("""SELECT device_id,status,expires_at,check_in_window,check_out_window FROM devices
                    WHERE status NOT IN ('internal','deleted') ORDER BY device_id""")
            items = []
            for r in rows:
                arrival = window(r["check_in_window"]) if r["check_in_window"] else self.schedule.arrival
                departure = window(r["check_out_window"]) if r["check_out_window"] else self.schedule.departure
                items.append({
                    "device_id": r["device_id"],
                    "status": r["status"],
                    "expires_at": r["expires_at"],
                    "check_in_start": format_clock(arrival[0]),
                    "check_in_end": format_clock(arrival[1]),
                    "check_out_start": format_clock(departure[0]),
                    "check_out_end": format_clock(departure[1]),
                })
            return items

    def update_device_schedule(self, device_id: str, kind: str, start: str, end: str) -> None:
        if device_id == MANUAL_DEVICE or kind not in ("check_in", "check_out"):
            raise OperationError(422, "参数无效。")
        try:
            bounds = window(f"{start.strip()}-{end.strip()}")
        except ValueError as exc:
            raise OperationError(422, "时间段格式无效，且开始时间不能晚于结束时间。") from exc
        with self.connect() as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            row = conn.execute(
                "SELECT status, check_in_window, check_out_window FROM devices WHERE device_id = ? AND status NOT IN ('internal','deleted')",
                (device_id,),
            ).fetchone()
            if not row:
                raise OperationError(404, "找不到该设备。")
            arrival = bounds if kind == "check_in" else (window(row["check_in_window"]) if row["check_in_window"] else self.schedule.arrival)
            departure = bounds if kind == "check_out" else (window(row["check_out_window"]) if row["check_out_window"] else self.schedule.departure)
            try:
                schedule = Schedule(arrival=arrival, departure=departure)
            except ValueError as exc:
                raise OperationError(422, "签到时间段与签退时间段不能重叠。") from exc
            col = "check_in_window" if kind == "check_in" else "check_out_window"
            conn.execute(f"UPDATE devices SET {col} = ? WHERE device_id = ?", (format_window(bounds), device_id))
            for ev in conn.execute("SELECT id, occurred_at, time_state FROM events WHERE device_id = ?", (device_id,)):
                conn.execute(
                    "UPDATE events SET classification = ? WHERE id = ?",
                    (schedule.classify(ev["occurred_at"], ev["time_state"]), ev["id"]),
                )

    def filter_devices(self) -> list[str]:
        with self.connect() as conn:
            return [r[0] for r in conn.execute("""
                SELECT device_id FROM (
                    SELECT device_id FROM devices WHERE status NOT IN ('internal','deleted')
                    UNION
                    SELECT DISTINCT device_id FROM events
                ) ORDER BY device_id""")]

    def recent_commands(self):
        with self.connect() as conn:
            return [dict(r) for r in conn.execute("""
                SELECT command_id, device_id, user_name, type, status, reason FROM (
                    SELECT c.command_id, c.device_id, COALESCE(m.name, p.user_id) AS user_name,
                           'delete_member' AS type, c.status, c.reason
                    FROM commands c
                    JOIN inactive_periods p ON p.id = c.period_id
                    LEFT JOIN members m ON m.user_id = p.user_id
                    UNION ALL
                    SELECT d.command_id, d.device_id,
                           CASE WHEN d.member_name != '' THEN d.member_name ELSE d.user_id END AS user_name,
                           'delete_member' AS type, d.status, d.reason
                    FROM delete_commands d
                    WHERE d.status != 'done'
                    UNION ALL
                    SELECT e.command_id, e.device_id, COALESCE(m.name, e.user_id) AS user_name,
                           e.command_type AS type, e.status, e.reason
                    FROM enroll_commands e
                    LEFT JOIN members m ON m.user_id = e.user_id
                    WHERE e.photo_path != '' OR e.status='done'
                ) ORDER BY command_id DESC LIMIT 100""")]

    @property
    def photo_dir(self) -> Path:
        return self.path.parent / "pending_enroll_photos"

    @property
    def failure_log_path(self) -> Path:
        return self.path.parent / "logs" / "device-command-failures.log"

    def read_failure_log(self) -> str:
        if not self.failure_log_path.is_file():
            return "暂无设备指令失败日志。\n"
        return self.failure_log_path.read_text(encoding="utf-8", errors="replace")

    def _append_failure_log(self, device_id: str, command_id: int, cmd_type: str, target_user: str, reason: str) -> None:
        self.failure_log_path.parent.mkdir(parents=True, exist_ok=True)
        stamp = datetime.now(SHANGHAI).strftime("%Y-%m-%d %H:%M:%S")
        clean_reason = " ".join(reason.splitlines()).strip() or "(未提供原因)"
        line = f"[{stamp} UTC+8] command_id={command_id} device={device_id} type={cmd_type} user={target_user} status=retry reason={clean_reason}\n"
        with self.failure_log_path.open("a", encoding="utf-8") as fh:
            fh.write(line)

    @staticmethod
    def normalize_enroll_photo(raw_bytes: bytes) -> bytes:
        if not raw_bytes or len(raw_bytes) > MAX_ENROLL_PHOTO_BYTES:
            raise OperationError(422, "invalid_photo_size")
        try:
            with Image.open(io.BytesIO(raw_bytes)) as img:
                img = ImageOps.exif_transpose(img).convert("RGB")
                img.thumbnail((640, 640), Image.Resampling.LANCZOS)
                out = io.BytesIO()
                img.save(out, format="JPEG", quality=88, progressive=False, optimize=False, subsampling=0)
                return out.getvalue()
        except (Image.DecompressionBombError, UnidentifiedImageError, OSError, ValueError) as exc:
            raise OperationError(422, "invalid_photo") from exc

    def _delete_photo_file(self, rel_name: str) -> None:
        if not rel_name:
            return
        target = (self.photo_dir / Path(rel_name).name).resolve()
        if target.is_relative_to(self.photo_dir.resolve()) and target.is_file():
            target.unlink(missing_ok=True)

    def _ensure_invite_columns(self, conn: sqlite3.Connection) -> None:
        cols = {row[1] for row in conn.execute("PRAGMA table_info(member_invites)")}
        additions = {
            "token": "ALTER TABLE member_invites ADD COLUMN token TEXT NOT NULL DEFAULT ''",
            "kind": "ALTER TABLE member_invites ADD COLUMN kind TEXT NOT NULL DEFAULT 'once'",
            "user_id": "ALTER TABLE member_invites ADD COLUMN user_id TEXT NOT NULL DEFAULT ''",
            "locked_name": "ALTER TABLE member_invites ADD COLUMN locked_name TEXT NOT NULL DEFAULT ''",
            "created_at": "ALTER TABLE member_invites ADD COLUMN created_at TEXT NOT NULL DEFAULT ''",
            "revoked": "ALTER TABLE member_invites ADD COLUMN revoked INTEGER NOT NULL DEFAULT 0",
            "used_at": "ALTER TABLE member_invites ADD COLUMN used_at TEXT NOT NULL DEFAULT ''",
        }
        for column, sql in additions.items():
            if column not in cols:
                conn.execute(sql)

    def find_active_members_by_name(self, name: str) -> list[dict]:
        with self.connect() as conn:
            return [dict(row) for row in conn.execute(
                "SELECT user_id, name, spoken_name, active FROM members WHERE active=1 AND name=? ORDER BY user_id",
                (name,),
            )]

    def issue_member_invite(self, device_id: str, *, kind: str = "generic", user_id: str = "",
                            validity: str = "24h") -> dict:
        if kind not in ("single", "generic"):
            raise OperationError(422, "invalid_invite_kind")
        ttl = INVITE_VALIDITY.get(validity)
        if ttl is None:
            raise OperationError(422, "invalid_invite_validity")
        token = secrets.token_urlsafe(24)
        digest = token_digest(token)
        expires_at = utc_text(datetime.now(UTC) + ttl)
        created_at = now_text()
        locked_name = ""
        with self.connect() as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            self._ensure_invite_columns(conn)
            if not conn.execute("SELECT 1 FROM devices WHERE device_id=? AND status='active'", (device_id,)).fetchone():
                raise OperationError(404, "unknown_device")
            if kind == "single":
                member = conn.execute(
                    "SELECT user_id, name, active FROM members WHERE user_id=?", (user_id,)
                ).fetchone()
                if not member or not member["active"]:
                    raise OperationError(404, "unknown_member")
                locked_name = member["name"]
                conn.execute(
                    "UPDATE member_invites SET revoked=1 WHERE kind='single' AND user_id=? AND revoked=0 AND used_at=''",
                    (user_id,),
                )
            conn.execute(
                """INSERT INTO member_invites(
                       digest, device_id, expires_at, token, kind, user_id, locked_name, created_at, revoked, used_at)
                   VALUES (?,?,?,?,?,?,?,?,0,'')""",
                (digest, device_id, expires_at, token, kind, user_id if kind == "single" else "",
                 locked_name, created_at),
            )
        return {
            "token": token, "digest": digest, "kind": kind, "device_id": device_id,
            "user_id": user_id if kind == "single" else "", "locked_name": locked_name,
            "expires_at": expires_at, "validity": validity,
        }

    def get_member_invite(self, token: str) -> dict | None:
        with self.connect() as conn:
            self._ensure_invite_columns(conn)
            row = conn.execute(
                """SELECT i.*, d.status AS device_status
                   FROM member_invites i JOIN devices d USING(device_id)
                   WHERE i.digest=?""",
                (token_digest(token),),
            ).fetchone()
        return dict(row) if row else None

    def member_invite_available(self, token: str) -> bool:
        invite = self.get_member_invite(token)
        if not invite:
            return False
        if invite["revoked"] or invite["device_status"] != "active" or invite["expires_at"] <= now_text():
            return False
        if invite["kind"] in ("once", "single") and invite["used_at"]:
            return False
        if invite["kind"] == "single":
            member = self.get_member(invite["user_id"])
            if not member or not member["active"]:
                return False
        return True

    def list_member_invites(self) -> list[dict]:
        with self.connect() as conn:
            self._ensure_invite_columns(conn)
            rows = conn.execute(
                """SELECT digest, token, kind, user_id, locked_name, device_id, expires_at, created_at, revoked, used_at
                   FROM member_invites
                   WHERE revoked=0 AND expires_at>? AND (kind='generic' OR used_at='')
                   ORDER BY created_at DESC, digest""",
                (now_text(),),
            ).fetchall()
        return [dict(row) for row in rows if row["token"]]

    def revoke_member_invite(self, digest: str) -> bool:
        with self.connect() as conn, conn:
            self._ensure_invite_columns(conn)
            updated = conn.execute(
                "UPDATE member_invites SET revoked=1 WHERE digest=? AND revoked=0", (digest,)
            )
            return updated.rowcount == 1

    def enroll_invited_member(self, token: str, name: str, photos: Sequence[bytes]) -> str:
        invite = self.get_member_invite(token)
        if not invite or not self.member_invite_available(token):
            raise OperationError(410, "invite_expired")
        if invite["kind"] == "single":
            user_id = invite["user_id"]
        else:
            user_id = f"m-{secrets.token_hex(12)}"
        self.enqueue_enroll_batch("", user_id, photos, invitation=(token, name))
        return user_id

    def enqueue_enroll_batch(self, device_id: str, user_id: str, photos: Sequence[bytes],
                             *, invitation: tuple[str, str] | None = None) -> list[int]:
        if not 1 <= len(photos) <= MAX_ENROLL_PHOTOS:
            raise OperationError(422, f"请上传 1 至 {MAX_ENROLL_PHOTOS} 张人脸照片。")
        jpegs = [self.normalize_enroll_photo(raw) for raw in photos]
        created_files: list[Path] = []
        superseded_photos: list[str] = []
        try:
            with self.connect() as conn, conn:
                conn.execute("BEGIN IMMEDIATE")
                if invitation is not None:
                    token, name = invitation
                    self._ensure_invite_columns(conn)
                    invite = conn.execute(
                        """SELECT digest, device_id, expires_at, kind, user_id, locked_name, revoked, used_at
                           FROM member_invites WHERE digest=?""",
                        (token_digest(token),),
                    ).fetchone()
                    if (invite is None or invite["revoked"] or invite["expires_at"] <= now_text()
                            or (invite["kind"] in ("once", "single") and invite["used_at"])):
                        raise OperationError(410, "invite_expired")
                    device_id = invite["device_id"]
                    if not conn.execute("SELECT 1 FROM devices WHERE device_id=? AND status='active'", (device_id,)).fetchone():
                        raise OperationError(410, "invite_device_unavailable")
                    if invite["kind"] == "single":
                        user_id = invite["user_id"]
                        member = conn.execute(
                            "SELECT active, name FROM members WHERE user_id=?", (user_id,)
                        ).fetchone()
                        if not member or not member["active"]:
                            raise OperationError(410, "invite_expired")
                        conn.execute(
                            "UPDATE member_invites SET used_at=? WHERE digest=? AND used_at=''",
                            (now_text(), invite["digest"]),
                        )
                    else:
                        if conn.execute(
                            "SELECT 1 FROM members WHERE active=1 AND name=? LIMIT 1", (name,)
                        ).fetchone():
                            raise OperationError(409, "duplicate_member_name")
                        conn.execute("INSERT INTO members(user_id,name,spoken_name) VALUES (?,?,?)", (user_id, name, name))
                        if invite["kind"] == "once":
                            conn.execute(
                                "UPDATE member_invites SET used_at=? WHERE digest=? AND used_at=''",
                                (now_text(), invite["digest"]),
                            )
                member = conn.execute("SELECT active FROM members WHERE user_id=?", (user_id,)).fetchone()
                if not member or not member["active"]:
                    raise OperationError(422, "active_member_required")
                device = conn.execute("SELECT status FROM devices WHERE device_id=?", (device_id,)).fetchone()
                if not device or device["status"] not in ("active", "pending"):
                    raise OperationError(404, "unknown_device")
                old_rows = conn.execute(
                    "SELECT command_id, photo_path FROM enroll_commands WHERE device_id=? AND user_id=? AND status!='done'",
                    (device_id, user_id),
                ).fetchall()
                superseded_photos = [row["photo_path"] for row in old_rows if row["photo_path"]]
                conn.execute(
                    "DELETE FROM enroll_commands WHERE device_id=? AND user_id=? AND status!='done'",
                    (device_id, user_id),
                )
                base_id = next_command_id(conn)
                self.photo_dir.mkdir(parents=True, exist_ok=True)
                stamp = now_text()
                command_ids: list[int] = []
                for idx, jpeg_bytes in enumerate(jpegs):
                    cmd_id = base_id + idx
                    rel_name = f"{cmd_id}.jpg"
                    target_path = self.photo_dir / rel_name
                    target_path.write_bytes(jpeg_bytes)
                    created_files.append(target_path)
                    cmd_type = "enroll_photo" if idx == 0 else "enroll_photo_angle"
                    conn.execute(
                        "INSERT INTO enroll_commands(command_id,device_id,user_id,status,reason,photo_path,command_type,created_at) "
                        "VALUES (?,?,?,'pending','',?,?,?)",
                        (cmd_id, device_id, user_id, rel_name, cmd_type, stamp),
                    )
                    command_ids.append(cmd_id)
        except Exception:
            for file_path in created_files:
                file_path.unlink(missing_ok=True)
            raise
        for rel_name in superseded_photos:
            self._delete_photo_file(rel_name)
        return command_ids

    def enqueue_enroll(self, device_id: str, user_id: str, photo_bytes: bytes) -> int:
        return self.enqueue_enroll_batch(device_id, user_id, [photo_bytes])[0]

    def get_enroll_photo(self, device_id: str, command_id: int) -> Path:
        with self.connect() as conn:
            row = conn.execute(
                "SELECT photo_path FROM enroll_commands WHERE device_id=? AND command_id=? AND status!='done'",
                (device_id, command_id),
            ).fetchone()
        if not row or not row["photo_path"]:
            raise OperationError(404, "photo_not_found")
        target = (self.photo_dir / Path(row["photo_path"]).name).resolve()
        if not target.is_relative_to(self.photo_dir.resolve()) or not target.is_file():
            raise OperationError(404, "photo_not_found")
        return target

    def get_voice_volume(self) -> int:
        with self.connect() as conn:
            row = conn.execute("SELECT value FROM device_settings WHERE key='voice_volume'").fetchone()
        if not row:
            return 60
        try:
            return max(0, min(100, int(row["value"])))
        except ValueError:
            return 60

    def set_voice_volume(self, volume: int) -> int:
        if not 0 <= volume <= 100:
            raise OperationError(422, "invalid_voice_volume")
        with self.connect() as conn, conn:
            conn.execute(
                "INSERT INTO device_settings(key,value) VALUES ('voice_volume',?) "
                "ON CONFLICT(key) DO UPDATE SET value=excluded.value",
                (str(volume),),
            )
        return volume

    def get_cooldown_seconds(self) -> int:
        with self.connect() as conn:
            row = conn.execute("SELECT value FROM device_settings WHERE key='cooldown_seconds'").fetchone()
        if not row:
            return DEFAULT_COOLDOWN_SECONDS
        try:
            return max(MIN_COOLDOWN_SECONDS, min(MAX_COOLDOWN_SECONDS, int(row["value"])))
        except ValueError:
            return DEFAULT_COOLDOWN_SECONDS

    def set_cooldown_seconds(self, seconds: int) -> int:
        if not MIN_COOLDOWN_SECONDS <= seconds <= MAX_COOLDOWN_SECONDS:
            raise OperationError(422, f"冷却时间需在 {MIN_COOLDOWN_SECONDS} 至 {MAX_COOLDOWN_SECONDS} 秒之间。")
        with self.connect() as conn, conn:
            conn.execute(
                "INSERT INTO device_settings(key,value) VALUES ('cooldown_seconds',?) "
                "ON CONFLICT(key) DO UPDATE SET value=excluded.value",
                (str(seconds),),
            )
        return seconds

    def delete_device(self, device_id: str) -> None:
        if device_id == MANUAL_DEVICE:
            raise OperationError(422, "reserved_device")
        with self.connect() as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            # Keep the device key referenced by attendance history.
            updated = conn.execute("""UPDATE devices SET status='deleted', token_digest=?, code_digest=NULL,
                expires_at=NULL, code_attempts=0, managed_by_admin=1
                WHERE device_id=? AND status NOT IN ('internal','deleted')""", (secrets.token_hex(32), device_id))
            if not updated.rowcount:
                raise OperationError(404, "unknown_device")
            conn.execute("DELETE FROM member_invites WHERE device_id=?", (device_id,))
            photo_paths = [row[0] for row in conn.execute(
                "SELECT photo_path FROM enroll_commands WHERE device_id=? AND status!='done' AND photo_path!=''",
                (device_id,),
            )]
            for table in ("commands", "delete_commands"):
                conn.execute(f"""UPDATE {table} SET status='done', reason='device_deleted'
                    WHERE device_id=? AND status!='done'""", (device_id,))
            conn.execute("""UPDATE enroll_commands SET status='done', reason='device_deleted', photo_path=''
                WHERE device_id=? AND status!='done'""", (device_id,))
        for path in photo_paths:
            self._delete_photo_file(path)

    def issue_code(self, device_id, action):
        if device_id == MANUAL_DEVICE:
            raise OperationError(422, "reserved_device")
        # Binding codes do not expire by time; they remain one-time until activate/reissue/disable.
        expires = None
        with self.connect() as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            row = conn.execute("SELECT status,code_digest FROM devices WHERE device_id=?", (device_id,)).fetchone()
            code = f"{secrets.randbelow(1_000_000):06d}"
            while row and token_digest(code) == row["code_digest"]:
                code = f"{secrets.randbelow(1_000_000):06d}"
            if action == "register":
                if row and row["status"] != "deleted":
                    raise OperationError(409, "device_exists")
                conn.execute("""INSERT INTO devices(device_id,token_digest,status,code_digest,expires_at,managed_by_admin)
                    VALUES (?,?,'pending',?,?,1)
                    ON CONFLICT(device_id) DO UPDATE SET status='pending', token_digest=excluded.token_digest,
                        code_digest=excluded.code_digest, expires_at=excluded.expires_at, code_attempts=0,
                        check_in_window='', check_out_window=''""",
                    (device_id, secrets.token_hex(32), token_digest(code), expires))
            else:
                if not row or row["status"] == "deleted":
                    raise OperationError(404, "unknown_device")
                status = "disabled" if action == "disable" else "pending"
                conn.execute("""UPDATE devices SET status=?,token_digest=?,code_digest=?,expires_at=?,code_attempts=0,managed_by_admin=1
                    WHERE device_id=?""", (status, secrets.token_hex(32), None if action=="disable" else token_digest(code),
                                           None if action=="disable" else expires, device_id))
        return (code, expires) if action != "disable" else (None, None)

    def activate(self, device_id, code):
        token = secrets.token_urlsafe(32)
        with self.connect() as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            now = now_text()
            updated = conn.execute("""UPDATE devices SET status='active',token_digest=?,code_digest=NULL,expires_at=NULL,code_attempts=0
                WHERE device_id=? AND status='pending' AND code_digest=? AND code_attempts<?
                  AND (expires_at IS NULL OR expires_at>?)""",
                (token_digest(token), device_id, token_digest(code), MAX_BINDING_CODE_ATTEMPTS, now))
            if not updated.rowcount:
                conn.execute("""UPDATE devices SET code_attempts=code_attempts+1
                    WHERE device_id=? AND status='pending' AND code_digest IS NOT NULL AND code_attempts<?
                      AND (expires_at IS NULL OR expires_at>?)""", (device_id, MAX_BINDING_CODE_ATTEMPTS, now))
        if not updated.rowcount:
            raise OperationError(403, "invalid_or_expired_code")
        return token

    def commands(self, device_id):
        with self.connect() as conn:
            return [dict(r) for r in conn.execute("""
                SELECT command_id, device_id, user_id, type FROM (
                    SELECT c.command_id, c.device_id, p.user_id, 'delete_member' AS type
                    FROM commands c JOIN inactive_periods p ON p.id=c.period_id
                    WHERE c.device_id=? AND c.status!='done'
                    UNION ALL
                    SELECT d.command_id, d.device_id, d.user_id, 'delete_member' AS type
                    FROM delete_commands d
                    WHERE d.device_id=? AND d.status!='done'
                    UNION ALL
                    SELECT e.command_id, e.device_id, e.user_id, e.command_type AS type
                    FROM enroll_commands e
                    WHERE e.device_id=? AND e.status!='done' AND e.photo_path != ''
                ) ORDER BY command_id LIMIT 100""", (device_id, device_id, device_id))]

    def ack(self, device_id, command_id, status, reason):
        photo_to_delete = ""
        log_entry: tuple[str, str, str] | None = None
        with self.connect() as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            table = "commands"
            cmd_type = "delete_member"
            target_user = ""
            row = conn.execute(
                "SELECT c.status, p.user_id FROM commands c JOIN inactive_periods p ON p.id=c.period_id "
                "WHERE c.device_id=? AND c.command_id=?",
                (device_id, command_id),
            ).fetchone()
            if not row:
                table = "delete_commands"
                row = conn.execute("SELECT status, user_id FROM delete_commands WHERE device_id=? AND command_id=?",
                                   (device_id, command_id)).fetchone()
            if not row:
                table = "enroll_commands"
                row = conn.execute("SELECT status, photo_path, user_id, command_type FROM enroll_commands WHERE device_id=? AND command_id=?",
                                   (device_id, command_id)).fetchone()
                if row:
                    cmd_type = row["command_type"] or "enroll_photo"
            if not row:
                raise OperationError(404, "unknown_command")
            target_user = row["user_id"] or ""
            if row["status"] == "done":
                return "done"
            if table == "enroll_commands" and status == "done":
                photo_to_delete = row["photo_path"]
                conn.execute("UPDATE enroll_commands SET status=?,reason='',photo_path='' WHERE command_id=?",
                             (status, command_id))
            elif table == "delete_commands" and status == "done":
                conn.execute("UPDATE delete_commands SET status='done',reason='',user_id='',member_name='' WHERE command_id=?",
                             (command_id,))
            else:
                conn.execute(f"UPDATE {table} SET status=?,reason=? WHERE command_id=?",
                             (status, reason if status == "retry" else "", command_id))
                if status == "retry":
                    log_entry = (cmd_type, target_user, reason)
        if photo_to_delete:
            self._delete_photo_file(photo_to_delete)
        if log_entry:
            self._append_failure_log(device_id, command_id, *log_entry)
        return status

    def manual(self, user_id, occurred, entry_id):
        received = now_text()
        with self.connect() as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            seen = conn.execute("SELECT user_id,occurred_at FROM events WHERE device_id=? AND event_id=?",
                                (MANUAL_DEVICE,entry_id)).fetchone()
            if seen:
                if (seen["user_id"], seen["occurred_at"]) != (user_id, occurred):
                    raise OperationError(409, "entry_conflict")
                return
            if not conn.execute("SELECT 1 FROM members WHERE user_id=? AND active=1", (user_id,)).fetchone():
                raise OperationError(422, "active_member_required")
            if occurred > received:
                raise OperationError(422, "future_time")
            conn.execute("""INSERT INTO events(device_id,event_id,user_id,occurred_at,received_at,query_at,
                uptime_ms,time_state,type,source,classification) VALUES (?,?,?,?,?,?,0,'synced','attendance','manual',?)""",
                (MANUAL_DEVICE,entry_id,user_id,occurred,received,occurred,self.schedule.classify(occurred,"synced")))
