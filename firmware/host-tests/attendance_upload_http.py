"""Run the firmware upload code against the existing loopback attendance service."""

import datetime
import json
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


def check_upload(executable, workdir, port):
    base = f"http://127.0.0.1:{port}"
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

    def request(path, token=None, body=None):
        headers = {} if token is None else {"Authorization": f"Bearer {token}"}
        if body is not None:
            headers["Content-Type"] = "application/json"
        with opener.open(urllib.request.Request(base + path, body, headers), timeout=4) as response:
            return response.status, response.read()

    expires = time.monotonic() + 10
    while True:
        try:
            request("/login")
            break
        except urllib.error.URLError:
            if time.monotonic() >= expires:
                raise
            time.sleep(0.1)

    _, roster_body = request("/api/v1/device/roster", DEMO_DEVICE_TOKEN)
    roster = {member["user_id"] for member in json.loads(roster_body)["members"]}
    assert {"DEMO-01", "DEMO-02"} <= roster
    for path, token in (("/api/v1/device/roster", DEMO_QUERY_TOKEN), ("/api/v1/attendance", DEMO_DEVICE_TOKEN)):
        try:
            request(path, token)
        except urllib.error.HTTPError as error:
            assert error.code == 401
        else:
            raise AssertionError(f"Credential for the other interface was accepted on {path}")
    print("PASS device roster and separate query credentials")

    response_loads = []
    event_ids = []
    with subprocess.Popen(
        [executable, str(workdir), "--http"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        text=True, encoding="utf-8", bufsize=1,
    ) as process:
        try:
            assert process.stdin is not None and process.stdout is not None
            for attempt in range(4):
                assert process.stdout.readline().strip() == "POST /api/v1/device/events"
                payload = process.stdout.readline().rstrip("\r\n")
                events = json.loads(payload)["events"]
                assert all(event["device_id"] == DEMO_DEVICE_ID and event["type"] == "attendance" for event in events)
                if attempt < 2:
                    assert all(event["time_state"] == "untrusted" and "occurred_at" not in event for event in events)
                elif attempt == 2:
                    assert len(events) == 1 and events[0]["time_state"] == "synced"
                    anchor = datetime.datetime.fromisoformat(response_loads[1]["server_time"])
                    anchor = anchor.replace(microsecond=(anchor.microsecond // 1000) * 1000)
                    assert datetime.datetime.fromisoformat(events[0]["occurred_at"]) == anchor + datetime.timedelta(milliseconds=1860)
                else:
                    assert [event["time_state"] for event in events] == ["untrusted", "backfilled", "synced"]
                    assert "occurred_at" not in events[0]
                status, response = request("/api/v1/device/events", DEMO_DEVICE_TOKEN, payload.encode("utf-8"))
                decoded = json.loads(response)
                response_loads.append(decoded)
                if attempt == 0:
                    assert events[0]["user_id"] == "DEMO-01", "local removal must preserve the queued member identity"
                    initial_payload = payload
                    event_ids.extend(event["event_id"] for event in events)
                    # SQLite has committed; simulate a timeout by withholding its response from the firmware.
                    process.stdin.write("0\n\n")
                else:
                    if attempt == 1:
                        assert payload == initial_payload, "retry must reuse the original request and identifiers"
                    else:
                        event_ids.extend(event["event_id"] for event in events)
                    process.stdin.write(f"{status}\n{response.decode('utf-8')}\n")
                process.stdin.flush()
            assert process.stdout.readline().strip() == "PASS"
            assert process.wait(timeout=5) == 0
        finally:
            if process.poll() is None:
                process.kill()

    assert [[receipt["status"] for receipt in entry["receipts"]] for entry in response_loads] == [
        ["accepted", "rejected"], ["duplicate", "rejected"], ["accepted"], ["accepted"] * 3,
    ]
    assert event_ids == ["SIM-91-42-0", "SIM-91-42-1", "SIM-91-43-0",
                         "SIM-91-44-0", "SIM-91-45-0", "SIM-91-45-1"]

    def read_event(event_id):
        query_string = urllib.parse.urlencode({"event_id": event_id})
        _, body = request(f"/api/v1/attendance?{query_string}", DEMO_QUERY_TOKEN)
        return json.loads(body)

    for event_id, expected_count in zip(event_ids[:3], (1, 0, 1), strict=True):
        assert read_event(event_id)["total"] == expected_count
    assert read_event(event_ids[0])["items"][0]["user_id"] == "DEMO-01"

    rejection = (workdir / "delivery-2.txt").read_text(encoding="utf-8").splitlines()
    anchor = datetime.datetime.fromisoformat(response_loads[1]["server_time"])
    epoch = datetime.datetime(1970, 1, 1, tzinfo=datetime.UTC)
    assert rejection[:2] == ["2", str((anchor - epoch) // datetime.timedelta(milliseconds=1))]
    assert f"{event_ids[1]}\t2\tunknown_member" in rejection
    assert (workdir / "delivery-3.txt").is_file()
    print("PASS simulated recognition, durable feedback and offline reboot feed the real HTTP upload")
    print("PASS member removed on device before upload; pre-removal event stored once with original member ID")
    print("PASS actual HTTP: accepted -> lost response -> duplicate; same event stored once")
    print("PASS unified terminal: confirmed receipt persists the clock midpoint and the next event is synced")
    print("PASS rejection retained locally, newer event uploaded, server_time matches Unix milliseconds")

    clock_anchor = datetime.datetime.fromisoformat(response_loads[2]["server_time"])
    clock_anchor = clock_anchor.replace(microsecond=(clock_anchor.microsecond // 1000) * 1000)
    expected_times = (None, clock_anchor - datetime.timedelta(seconds=2),
                      clock_anchor + datetime.timedelta(milliseconds=1200))
    for event_id, state, expected_time in zip(
        event_ids[3:], ("untrusted", "backfilled", "synced"), expected_times, strict=True,
    ):
        queried = read_event(event_id)
        assert queried["total"] == 1 and queried["needs_review"] == int(expected_time is None)
        recorded = queried["items"][0]
        assert recorded["time_state"] == state
        if expected_time is None:
            assert recorded["occurred_at"] is None and recorded["query_at"] == recorded["received_at"]
        else:
            assert datetime.datetime.fromisoformat(recorded["occurred_at"]) == expected_time
            assert recorded["query_at"] == recorded["occurred_at"]
    print("PASS actual HTTP: synced, same-boot backfilled, and previous-boot untrusted timestamps")


def main():
    with tempfile.TemporaryDirectory(prefix="attendance-http-") as temp, socket.socket() as listener:
        workdir = Path(temp)
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        settings = Settings(workdir / "demo.sqlite3", DEMO_PASSWORD, DEMO_QUERY_TOKEN, demo=True,
                            device_credentials=(DEMO_DEVICE_ID, DEMO_DEVICE_TOKEN))
        server = uvicorn.Server(uvicorn.Config(create_app(settings), log_level="warning", access_log=False))
        worker = threading.Thread(target=server.run, kwargs={"sockets": [listener]}, daemon=True)
        worker.start()
        try:
            check_upload(sys.argv[1], workdir, listener.getsockname()[1])
        finally:
            server.should_exit = True
            worker.join(timeout=8)
            assert not worker.is_alive(), "temporary loopback server did not shut down"


if __name__ == "__main__":
    main()
