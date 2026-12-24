import os
from dataclasses import dataclass
from pathlib import Path

from pydantic import TypeAdapter

from .models import Identifier
from .rules import Schedule, window

SERVER_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_PORT = 8768
DEMO_USERNAME = "demo"
DEMO_PASSWORD = "demo-admin"
DEMO_QUERY_TOKEN = "demo-read-only"
DEMO_DEVICE_TOKEN = "demo-terminal-key"
DEMO_DEVICE_ID = "SIM-91"
DEMO_MEMBERS = (
    ("DEMO-01", "示例成员一", ""),
    ("DEMO-02", "示例成员二", ""),
    ("DEMO-03", "示例成员三", ""),
    ("DEMO-04", "示例成员四", ""),
)


@dataclass(frozen=True)
class Settings:
    db_path: Path
    admin_username: str
    admin_password: str
    query_token: str
    demo: bool = False
    device_credentials: tuple[str, str] | None = None

    allowed_hosts: tuple[str, ...] = ("127.0.0.1", "localhost")
    schedule: Schedule = Schedule()
    root_path: str = ""


def normalize_root_path(raw: str) -> str:
    value = raw.strip()
    if not value or value == "/":
        return ""
    if not value.startswith("/"):
        value = "/" + value
    value = value.rstrip("/")
    if any(ch.isspace() or ch in "?#" for ch in value):
        raise ValueError("Use a clean URL path prefix such as /attendance for ATTENDANCE_ROOT_PATH.")
    return value


def load_settings(*, demo: bool) -> Settings:
    root = Path(os.environ.get("ATTENDANCE_DATA_DIR", SERVER_ROOT / "data"))
    root_path = normalize_root_path(os.getenv("ATTENDANCE_ROOT_PATH", ""))
    hosts = tuple(h.strip() for h in os.getenv("ATTENDANCE_ALLOWED_HOSTS", "localhost,127.0.0.1").split(","))
    if any(not h or "*" in h or "/" in h for h in hosts):
        raise ValueError("Use explicit host names or IPv4 addresses in ATTENDANCE_ALLOWED_HOSTS.")
    schedule = Schedule(window(os.getenv("ATTENDANCE_CHECK_IN", "08:55-09:05")),
                        window(os.getenv("ATTENDANCE_CHECK_OUT", "17:55-18:05")))
    if demo:
        return Settings(root / "demo.sqlite3", DEMO_USERNAME, DEMO_PASSWORD, DEMO_QUERY_TOKEN,
                        demo=True, device_credentials=(DEMO_DEVICE_ID, DEMO_DEVICE_TOKEN),
                        allowed_hosts=hosts, schedule=schedule, root_path=root_path)

    username = os.getenv("ATTENDANCE_ADMIN_USERNAME", "").strip()
    password = os.getenv("ATTENDANCE_ADMIN_PASSWORD", "")
    password_file = root / "admin-password.txt"
    if not password and password_file.is_file():
        password = password_file.read_text(encoding="utf-8-sig").rstrip("\r\n")
    query_token = os.getenv("ATTENDANCE_QUERY_TOKEN", "")
    device_id = os.getenv("ATTENDANCE_DEVICE_ID", "")
    device_token = os.getenv("ATTENDANCE_DEVICE_TOKEN", "")
    if not username or any(ch.isspace() for ch in username) or len(username) > 64:
        raise ValueError("Set ATTENDANCE_ADMIN_USERNAME to a non-empty account without spaces (max 64 characters).")
    if len(password) < 6 or len(query_token) < 16 or password == query_token:
        raise ValueError("Set ATTENDANCE_ADMIN_PASSWORD (>=6 chars) and a different ATTENDANCE_QUERY_TOKEN (>=16 chars).")
    if bool(device_id) != bool(device_token):
        raise ValueError("Set both ATTENDANCE_DEVICE_ID and ATTENDANCE_DEVICE_TOKEN to provision a device.")
    if device_token and (len(device_token) < 16 or device_token in (password, query_token)):
        raise ValueError("Use a separate device token of at least 16 characters.")
    if device_id:
        TypeAdapter(Identifier).validate_python(device_id)
    return Settings(root / "attendance.sqlite3", username, password, query_token,
                    device_credentials=(device_id, device_token) if device_id else None,
                    allowed_hosts=hosts, schedule=schedule, root_path=root_path)
