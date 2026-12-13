"""End-to-end test of firmware v3 activation and remote delete commands against the live FastAPI server."""

import http.cookiejar
import json
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

import uvicorn

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "server"))
from attendance_server.app import create_app
from attendance_server.config import DEMO_DEVICE_ID, DEMO_DEVICE_TOKEN, DEMO_PASSWORD, DEMO_QUERY_TOKEN, Settings
from attendance_server.store import AttendanceStore


def extract_csrf(html: str) -> str:
    match = re.search(r'name="csrf" value="([^"]+)"', html)
    assert match, "missing csrf token in admin HTML"
    return match.group(1)


def check_v3_device_flow(executable: str, workdir: Path, port: int, store: AttendanceStore) -> None:
    base = f"http://127.0.0.1:{port}"
    jar = http.cookiejar.CookieJar()
    admin = urllib.request.build_opener(urllib.request.ProxyHandler({}), urllib.request.HTTPCookieProcessor(jar))
    raw = urllib.request.build_opener(urllib.request.ProxyHandler({}))

    def wait_ready() -> None:
        deadline = time.monotonic() + 10
        while True:
            try:
                with raw.open(base + "/login", timeout=4) as response:
                    if response.status == 200:
                        return
            except urllib.error.URLError:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.1)

    def admin_get(path: str) -> str:
        with admin.open(base + path, timeout=4) as response:
            return response.read().decode("utf-8")

    def admin_post(path: str, fields: dict[str, str]) -> tuple[int, str]:
        data = urllib.parse.urlencode(fields).encode("utf-8")
        req = urllib.request.Request(base + path, data=data, method="POST")
        try:
            with admin.open(req, timeout=4) as response:
                return response.status, response.read().decode("utf-8")
        except urllib.error.HTTPError as error:
            return error.code, error.read().decode("utf-8")

    def api_call(method: str, path: str, token: str | None = None, body: bytes | None = None) -> tuple[int, str]:
        headers = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if body is not None:
            headers["Content-Type"] = "application/json"
        req = urllib.request.Request(base + path, data=body, headers=headers, method=method)
        try:
            with raw.open(req, timeout=4) as response:
                return response.status, response.read().decode("utf-8")
        except urllib.error.HTTPError as error:
            return error.code, error.read().decode("utf-8")

    wait_ready()

    # 1. Admin logs in and BOARD-91 receives a binding code.
    login_html = admin_get("/login")
    login_status, _ = admin_post("/login", {"csrf": extract_csrf(login_html), "password": DEMO_PASSWORD})
    assert login_status == 200
    binding_code, _ = store.issue_code("BOARD-91", "register")
    assert binding_code

    with subprocess.Popen(
        [executable, str(workdir), "--http"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        bufsize=1,
    ) as proc:
        try:
            assert proc.stdin is not None and proc.stdout is not None
            proc.stdin.write(f"BOARD-91\nwrong-code-123\n{binding_code}\n")
            proc.stdin.flush()

            # Attempt 1: bad binding code -> 403.
            assert proc.stdout.readline().strip() == "ACTIVATE /api/v1/device/activate"
            bad_payload = proc.stdout.readline().rstrip("\r\n")
            st, resp = api_call("POST", "/api/v1/device/activate", None, bad_payload.encode("utf-8"))
            assert st == 403
            proc.stdin.write(f"{st}\n{resp}\n")
            proc.stdin.flush()

            # Attempt 2: valid binding code -> 200 + device_token.
            assert proc.stdout.readline().strip() == "ACTIVATE /api/v1/device/activate"
            good_payload = proc.stdout.readline().rstrip("\r\n")
            st, resp = api_call("POST", "/api/v1/device/activate", None, good_payload.encode("utf-8"))
            assert st == 200
            proc.stdin.write(f"{st}\n{resp}\n")
            proc.stdin.flush()

            activated_line = proc.stdout.readline().strip()
            assert activated_line.startswith("ACTIVATED ")
            device_token = activated_line.split(" ", 1)[1]

            # Verify activated token works on roster.
            st, roster_body = api_call("GET", "/api/v1/device/roster", device_token)
            assert st == 200 and any(m["user_id"] == "DEMO-01" for m in json.loads(roster_body)["members"])

            # 2. Admin disables DEMO-01 -> creates persistent delete_member command for BOARD-91.
            members_html = admin_get("/members")
            csrf = extract_csrf(members_html)
            dis_status, dis_html = admin_post("/members/deactivate", {"csrf": csrf, "user_id": "DEMO-01"})
            assert dis_status == 200 and "停用" in dis_html
            st_r, roster_after = api_call("GET", "/api/v1/device/roster", device_token)
            assert st_r == 200 and not any(m["user_id"] == "DEMO-01" for m in json.loads(roster_after)["members"])

            # Verify re-enable is blocked (409 delete_pending) while command is unacknowledged.
            members_html = admin_get("/members")
            csrf = extract_csrf(members_html)
            re_status, _ = admin_post(
                "/members",
                {
                    "csrf": csrf,
                    "editing": "true",
                    "user_id": "DEMO-01",
                    "name": "示例成员一",
                    "spoken_name": "示例成员一",
                    "active": "true",
                },
            )
            assert re_status == 409

            # First poll: GET succeeds, then firmware executes local delete+persist and sends ACK;
            # simulate network timeout on ACK so server keeps command pending!
            assert proc.stdout.readline().strip() == "GET /api/v1/device/commands"
            _ = proc.stdout.readline()
            st, cmd_body = api_call("GET", "/api/v1/device/commands", device_token)
            assert st == 200 and len(json.loads(cmd_body)["commands"]) == 1
            proc.stdin.write(f"{st}\n{cmd_body}\n")
            proc.stdin.flush()

            assert proc.stdout.readline().strip() == "ACK /api/v1/device/commands/ack"
            _ = proc.stdout.readline()
            proc.stdin.write("0\n\n")
            proc.stdin.flush()

            # Second poll (after simulated reboot + re-enrollment): server re-delivers same command_id;
            # firmware deduplicates via CompletedCommandLog and sends done ACK!
            assert proc.stdout.readline().strip() == "GET /api/v1/device/commands"
            _ = proc.stdout.readline()
            st, cmd_body2 = api_call("GET", "/api/v1/device/commands", device_token)
            assert st == 200 and json.loads(cmd_body2)["commands"] == json.loads(cmd_body)["commands"]
            assert "server_time" in json.loads(cmd_body2)
            proc.stdin.write(f"{st}\n{cmd_body2}\n")
            proc.stdin.flush()

            assert proc.stdout.readline().strip() == "ACK /api/v1/device/commands/ack"
            ack_payload = proc.stdout.readline().rstrip("\r\n")
            st, ack_resp = api_call("POST", "/api/v1/device/commands/ack", device_token, ack_payload.encode("utf-8"))
            assert st == 200 and json.loads(ack_resp)["status"] == "done"
            proc.stdin.write(f"{st}\n{ack_resp}\n")
            proc.stdin.flush()

            # Server should now have 0 pending commands for BOARD-91.
            st, empty_cmds = api_call("GET", "/api/v1/device/commands", device_token)
            assert st == 200 and json.loads(empty_cmds)["commands"] == []

            # 3. BOARD-91 is disabled -> third poll must receive 401 unauthorized.
            store.issue_code("BOARD-91", "disable")

            assert proc.stdout.readline().strip() == "GET /api/v1/device/commands"
            _ = proc.stdout.readline()
            st, unauth_body = api_call("GET", "/api/v1/device/commands", device_token)
            assert st == 401
            proc.stdin.write(f"{st}\n{unauth_body}\n")
            proc.stdin.flush()

            assert proc.stdout.readline().strip() == "PASS"
            assert proc.wait(timeout=5) == 0
        finally:
            if proc.poll() is None:
                proc.kill()

    print("PASS firmware v3 activation, remote delete, reboot dedup and 401 revocation against live server")


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit("usage: attendance_v3_http.py <device_v3_test>")
    with tempfile.TemporaryDirectory() as root:
        workdir = Path(root)
        settings = Settings(
            workdir / "demo.sqlite3",
            DEMO_PASSWORD,
            DEMO_QUERY_TOKEN,
            demo=True,
            device_credentials=(DEMO_DEVICE_ID, DEMO_DEVICE_TOKEN),
        )
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            port = listener.getsockname()[1]
            server = uvicorn.Server(uvicorn.Config(create_app(settings), log_level="warning", access_log=False))
            thread = threading.Thread(target=server.run, kwargs={"sockets": [listener]}, daemon=True)
            thread.start()
            try:
                store = AttendanceStore(settings.db_path)
                check_v3_device_flow(sys.argv[1], workdir / "firmware", port, store)
            finally:
                server.should_exit = True
                thread.join(timeout=5)


if __name__ == "__main__":
    main()
