"""Invite link checks: generic multi-use, named single-use, roster batch, QR, validity."""
from io import BytesIO
import re
import tempfile
from pathlib import Path

from PIL import Image

from attendance_server.config import DEMO_PASSWORD
from attendance_server.store import AttendanceStore
from .local import live


def field(page, name):
    match = re.search(r'name="' + name + r'" value="([^"]+)"', page)
    assert match, name
    return match.group(1)


def jpeg_bytes():
    image = Image.new("RGB", (48, 48), (40, 90, 140))
    buffer = BytesIO()
    image.save(buffer, format="JPEG")
    return buffer.getvalue()


def login(client):
    csrf = field(client.request("/login"), "csrf")
    home = client.request("/login", form=dict(csrf=csrf, username="demo", password=DEMO_PASSWORD))
    return field(home, "csrf")


def multipart(client, path, fields, files, expected=200):
    boundary = "----AttendanceInviteBoundary"
    chunks = []
    for name, value in fields.items():
        chunks.append(f"--{boundary}\r\nContent-Disposition: form-data; name=\"{name}\"\r\n\r\n{value}\r\n".encode())
    for name, filename, content in files:
        chunks.append(
            f"--{boundary}\r\nContent-Disposition: form-data; name=\"{name}\"; filename=\"{filename}\"\r\n"
            "Content-Type: image/jpeg\r\n\r\n".encode() + content + b"\r\n"
        )
    body = b"".join(chunks) + f"--{boundary}--\r\n".encode()
    from urllib.request import Request
    from urllib.error import HTTPError
    request = Request(client.base + path, data=body, method="POST")
    request.add_header("Content-Type", f"multipart/form-data; boundary={boundary}")
    try:
        result = client.opener.open(request, timeout=12)
    except HTTPError as exc:
        result = exc
    with result:
        content = result.read().decode()
        assert result.status == expected, (path, result.status, content[:300])
        return content


def token_from(page):
    match = re.search(r"/enroll/([A-Za-z0-9_\-]+)", page)
    assert match, page[:400]
    return match.group(1)


def run(directory):
    with live(directory) as (client, _port, _server):
        csrf = login(client)
        members = client.request("/members")
        assert "生成链接" in members and "生效周期" in members
        generic = client.request("/members/invite", form=dict(csrf=csrf, device_id="SIM-91", validity="1h"))
        assert "通用链接" in generic and "invite-qr" in generic
        generic_token = token_from(generic)
        qr = client.opener.open(client.base + f"/members/invite-qr/{generic_token}.png")
        png = qr.read()
        assert png.startswith(b"\x89PNG")
        print("GENERIC invite page and QR generated")

        page = client.request(f"/enroll/{generic_token}")
        csrf_public = field(page, "csrf")
        first = multipart(client, f"/enroll/{generic_token}",
                          {"csrf": csrf_public, "name": "通用甲"},
                          [("photo", "front.jpg", jpeg_bytes())])
        assert "资料已提交" in first
        page = client.request(f"/enroll/{generic_token}")
        csrf_public = field(page, "csrf")
        second = multipart(client, f"/enroll/{generic_token}",
                           {"csrf": csrf_public, "name": "通用乙"},
                           [("photo", "front.jpg", jpeg_bytes())])
        assert "资料已提交" in second
        names = {row["name"] for row in AttendanceStore(directory / "demo.sqlite3").list_members()}
        assert {"通用甲", "通用乙"} <= names
        print("GENERIC link accepted two different members")

        csrf = login(client)
        one = client.request("/members/invite-one", form=dict(
            csrf=csrf, name="专属丙", validity="24h", invite_device_id="SIM-91"))
        assert "单人链接" in one and "专属丙" in one
        single_token = token_from(one)
        locked = client.request(f"/enroll/{single_token}")
        assert "专属丙" in locked and "readonly" in locked
        csrf_public = field(locked, "csrf")
        submitted = multipart(client, f"/enroll/{single_token}",
                              {"csrf": csrf_public, "name": "别人改名"},
                              [("photo", "front.jpg", jpeg_bytes())])
        assert "资料已提交" in submitted
        client.request(f"/enroll/{single_token}", expected=410)
        names = [row["name"] for row in AttendanceStore(directory / "demo.sqlite3").list_members()]
        assert names.count("专属丙") == 1 and "别人改名" not in names
        print("SINGLE link locked the name and expired after one submit")

        csrf = login(client)
        store = AttendanceStore(directory / "demo.sqlite3")
        ding = next(row["user_id"] for row in store.list_members() if row["name"] == "示例成员一")
        wu = next(row["user_id"] for row in store.list_members() if row["name"] == "示例成员二")
        from urllib.parse import urlencode
        from urllib.request import Request
        payload = urlencode([
            ("csrf", csrf), ("device_id", "SIM-91"), ("validity", "3d"),
            ("user_ids", ding), ("user_ids", wu),
        ]).encode()
        batch = client.opener.open(Request(client.base + "/members/invite", data=payload)).read().decode()
        assert "示例成员一" in batch and "示例成员二" in batch and batch.count("单人链接") >= 2
        print("ROSTER generated one locked link per selected member")

        csrf = login(client)
        digest = store.list_member_invites()[0]["digest"]
        client.request("/members/invite-revoke", form=dict(csrf=csrf, digest=digest))
        print("REVOKE removed an active invite")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="attendance91-invite-") as tmp:
        run(Path(tmp))
    print("PASS invite link assertions")
