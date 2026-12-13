"""Recheck the step-6 return against real loopback HTTP and rendered HTML using a fresh temporary database."""

import argparse
from datetime import datetime
from html.parser import HTMLParser
from http.cookiejar import CookieJar
import importlib.metadata
import json
import os
from pathlib import Path
import re
import secrets
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from zoneinfo import ZoneInfo

import uvicorn

PROJECT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(PROJECT / "server"))
from attendance_server.app import create_app
from attendance_server.config import DEMO_DEVICE_ID, DEMO_DEVICE_TOKEN, DEMO_MEMBERS, DEMO_PASSWORD, DEMO_QUERY_TOKEN, Settings


class Page(HTMLParser):
    def __init__(self, html):
        super().__init__()
        self.rows = []
        self.csrf = None
        self.row = None
        self.cell = None
        self.feed(html)

    def handle_starttag(self, tag, attributes):
        attrs = dict(attributes)
        if tag == "input" and attrs.get("name") == "csrf":
            self.csrf = attrs.get("value")
        if tag == "tr":
            self.row = {"event_id": attrs.get("data-event-id"), "cells": []}
        if self.row is not None:
            if tag == "td":
                self.cell = []
            elif tag == "time":
                self.row["datetime"] = attrs.get("datetime")

    def handle_data(self, data):
        if self.cell is not None:
            self.cell.append(data)

    def handle_endtag(self, tag):
        if tag == "td" and self.row is not None and self.cell is not None:
            self.row["cells"].append(" ".join("".join(self.cell).split()))
            self.cell = None
        if tag == "tr" and self.row is not None:
            if self.row["cells"]:
                self.rows.append(self.row)
            self.row = None


def verify(port, evidence):
    base = f"http://127.0.0.1:{port}"
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}), urllib.request.HTTPCookieProcessor(CookieJar()))
    checks = []
    verified_rows = []

    def check(condition, description):
        if not condition:
            raise AssertionError(description)

    def passed(description):
        checks.append(description)
        print("PASS " + description)

    def request(path, *, token=None, payload=None, form=None):
        headers = {} if token is None else {"Authorization": "Bearer " + token}
        data = None
        if payload is not None:
            headers["Content-Type"] = "application/json"
            data = json.dumps(payload).encode("utf-8")
        if form is not None:
            headers["Content-Type"] = "application/x-www-form-urlencoded"
            data = urllib.parse.urlencode(form).encode("utf-8")
        try:
            with opener.open(urllib.request.Request(base + path, data, headers), timeout=5) as response:
                return response.status, response.geturl(), response.read().decode("utf-8")
        except urllib.error.HTTPError as error:
            return error.code, error.geturl(), error.read().decode("utf-8")

    def api(path, *, token=DEMO_QUERY_TOKEN, payload=None, expected=200):
        status, _, body = request(path, token=token, payload=payload)
        check(status == expected, f"HTTP {expected} on {path}")
        return json.loads(body)

    def save_html(name, html):
        if evidence:
            # Persist synthetic page contents without ephemeral session-CSRF values.
            clean = re.sub(r'(<input[^>]*name="csrf"[^>]*value=")[^"]*(")', r'\1[redacted]\2', html)
            (evidence / name).write_text(clean, encoding="utf-8")

    def queried(event_id):
        return api("/api/v1/attendance?" + urllib.parse.urlencode({"event_id": event_id}))

    def verify_event(event_id, state, user_id):
        result = queried(event_id)
        check(result["total"] == 1 and result["needs_review"] == int(state == "untrusted"), "single API record and time-review count")
        record = result["items"][0]
        check(record["time_state"] == state and record["user_id"] == user_id, "API event identity and clock state")
        expected_time = record["received_at"] if state == "untrusted" else record["occurred_at"]
        check(record["query_at"] == expected_time, "API selects the correct occurred/received timestamp")
        _, _, html = request("/?" + urllib.parse.urlencode({"event_id": event_id}))
        rows = [row for row in Page(html).rows if row["event_id"] == event_id]
        check(len(rows) == 1, "exactly one matching rendered HTML row")
        row = rows[0]
        stamp = datetime.fromisoformat(expected_time).astimezone(ZoneInfo("Asia/Shanghai")).strftime("%Y-%m-%d %H:%M:%S")
        label = {"synced": "已校时", "backfilled": "已补正", "untrusted": "待核对"}[state]
        check(row.get("datetime") == expected_time and stamp in row["cells"][1] and label in row["cells"][2]
              and ("接收时间" in row["cells"][1]) == (state == "untrusted"), "HTML time, UTC+8 conversion and status label match the API")
        save_html(event_id + ".html", html)
        verified_rows.append({"event_id": event_id, "user_id": user_id, "time_state": state,
                              "api_rows": 1, "html_rows": 1, "beijing_time": stamp, "needs_review": result["needs_review"]})

    deadline = time.monotonic() + 10
    while True:
        try:
            status, url, html = request("/")
            break
        except urllib.error.URLError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.05)
    check(status == 200 and url.endswith("/login") and Page(html).csrf, "unauthenticated home redirects to the login form")
    csrf = Page(html).csrf
    check(request("/login", form={"password": DEMO_PASSWORD, "csrf": "invalid"})[0] == 403, "reject invalid login CSRF")
    check(request("/login", form={"password": "invalid-password", "csrf": csrf})[0] == 401, "reject incorrect admin password")
    status, url, html = request("/login", form={"password": DEMO_PASSWORD, "csrf": csrf})
    check(status == 200 and url == base + "/" and "打卡记录" in html, "admin session login succeeds")
    save_html("records-login.html", html)
    passed("admin login, anonymous redirect, invalid password and CSRF rejection")

    roster = api("/api/v1/device/roster", token=DEMO_DEVICE_TOKEN)["members"]
    check({(member["user_id"], member["name"]) for member in roster} == {(key, name) for key, name, _ in DEMO_MEMBERS}, "all four fixture identities in device roster")
    _, _, html = request("/members")
    member_rows = Page(html).rows
    for member in roster:
        check(sum(member["name"] == row["cells"][0] for row in member_rows) == 1,
              "HTML member identities match the device roster")
    save_html("members.html", html)
    for path, token in (("/api/v1/device/roster", DEMO_QUERY_TOKEN), ("/api/v1/attendance", DEMO_DEVICE_TOKEN)):
        api(path, token=token, expected=401)
    api("/api/v1/device/roster", token=None, expected=401)
    api("/api/v1/attendance", token=None, expected=401)
    passed("four HTML/API roster identities and separate device/query credentials")

    env = os.environ.copy()
    env.update(NO_PROXY="localhost,127.0.0.1", no_proxy="localhost,127.0.0.1", PYTHONUTF8="1", PYTHONDONTWRITEBYTECODE="1")
    demo = subprocess.run([sys.executable, "-B", "-m", "attendance_server.demo", "--port", str(port), "--examples"],
                          cwd=PROJECT / "server", env=env, text=True, encoding="utf-8", capture_output=True, timeout=15, check=True)
    check("First upload: accepted" in demo.stdout and "Second upload: duplicate" in demo.stdout
          and "Matching records: 1" in demo.stdout, "actual packaged demo script passes")
    event = re.search(r"^Event: (\S+)$", demo.stdout, re.MULTILINE).group(1)
    prefix = event.rsplit("-", 1)[0]
    for index, state in enumerate(("synced", "backfilled", "untrusted")):
        verify_event(f"{prefix}-{index}", state, f"DEMO-0{index + 1}")
    if evidence:
        (evidence / "demo-output.txt").write_text(demo.stdout, encoding="utf-8")
    passed("real demo --examples: accepted then duplicate, three API/HTML clock states and Beijing times")

    sample = json.loads((PROJECT / "模拟事件样例.json").read_text(encoding="utf-8-sig"))
    suffix = secrets.token_hex(4)
    for event in sample["events"]:
        event["event_id"] += "-" + suffix
    for expected in (("accepted", "accepted", "accepted", "rejected"), ("duplicate", "duplicate", "duplicate", "rejected")):
        reply = api("/api/v1/device/events", token=DEMO_DEVICE_TOKEN, payload=sample)
        check(tuple(row["status"] for row in reply["receipts"]) == expected
              and reply["receipts"][-1]["reason"] == "unknown_member", "sample accepts, deduplicates and rejects the unknown member")
        check(datetime.fromisoformat(reply["server_time"]).utcoffset().total_seconds() == 0, "server_time is parseable UTC")
    for event in sample["events"][:3]:
        verify_event(event["event_id"], event["time_state"], event["user_id"])
    unknown = sample["events"][-1]["event_id"]
    check(queried(unknown)["total"] == 0, "unknown member has no stored record")
    _, _, html = request("/?" + urllib.parse.urlencode({"event_id": unknown}))
    check(not any(row["event_id"] for row in Page(html).rows), "unknown member has no HTML event row")
    passed("v2 batch twice: three accepted/duplicate, unknown_member rejected with zero records, UTC server time")

    target = sample["events"][0]["event_id"]
    excluded = sample["events"][1]["event_id"]
    filters = {"from_date": "2026-12-06", "to_date": "2026-12-06", "user_id": "DEMO-01", "device_id": DEMO_DEVICE_ID}
    for change in ({}, {"from_date": "2026-12-07", "to_date": "2026-12-07"}, {"user_id": "DEMO-02"}, {"device_id": "SIM-OTHER"}):
        query = urllib.parse.urlencode(filters | change)
        result = api("/api/v1/attendance?" + query)
        _, _, html = request("/?" + query)
        ids = {row["event_id"] for row in Page(html).rows if row["event_id"]}
        check({row["event_id"] for row in result["items"]} == ids, "filtered API and HTML event sets match")
        check((target in ids) == (not change) and (change or excluded not in ids), "date/member/device filter includes only intended events")
    passed("combined date/member/device filters and all three exclusion variants match API and HTML")

    # Exercise basic member maintenance beyond the returned read-only roster check.
    _, _, html = request("/members")
    form = {"csrf": Page(html).csrf, "user_id": "REVIEW-ONLY", "name": "模拟复核成员",
            "active": "true", "editing": "false"}
    check(request("/members", form=form)[0] == 200, "create a temporary member through the admin form")
    current = api("/api/v1/device/roster", token=DEMO_DEVICE_TOKEN)["members"]
    check(any(row["user_id"] == "REVIEW-ONLY" and row["spoken_name"] == "模拟复核成员" for row in current),
          "new member appears in device roster")
    status_code, _, updated_html = request("/members/delete", form={"csrf": Page(html).csrf, "user_id": "REVIEW-ONLY"})
    check(status_code == 200 and "REVIEW-ONLY" not in updated_html, "deleted member disappears from members list")
    check(all(row["user_id"] != "REVIEW-ONLY" for row in api("/api/v1/device/roster", token=DEMO_DEVICE_TOKEN)["members"]),
          "deleted member disappears from active device roster")
    passed("admin member creation, editing and permanent deletion using an isolated temporary member")

    result = {"result": "passed", "python": sys.version.split()[0],
              "dependencies": {line.split("==")[0]: importlib.metadata.version(line.split("==")[0])
                               for line in (PROJECT / "server/requirements.txt").read_text().splitlines() if "==" in line},
              "checks": checks, "events": verified_rows,
              "database": "fresh temporary SQLite, removed after the run", "transport": "loopback HTTP and actual rendered HTML"}
    if evidence:
        (evidence / "summary.json").write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--evidence-dir", type=Path, help="New directory for redacted HTML and a JSON summary")
    evidence = parser.parse_args().evidence_dir
    if evidence:
        evidence = evidence.resolve()
        evidence.mkdir(parents=True, exist_ok=False)
    with tempfile.TemporaryDirectory(prefix="attendance-step6-") as temp, socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        settings = Settings(Path(temp) / "demo.sqlite3", DEMO_PASSWORD, DEMO_QUERY_TOKEN, demo=True,
                            device_credentials=(DEMO_DEVICE_ID, DEMO_DEVICE_TOKEN))
        server = uvicorn.Server(uvicorn.Config(create_app(settings), log_level="warning", access_log=False))
        worker = threading.Thread(target=server.run, kwargs={"sockets": [listener]}, daemon=True)
        worker.start()
        try:
            verify(listener.getsockname()[1], evidence)
        finally:
            server.should_exit = True
            worker.join(timeout=8)
            if worker.is_alive():
                raise RuntimeError("temporary service did not shut down")


if __name__ == "__main__":
    main()
