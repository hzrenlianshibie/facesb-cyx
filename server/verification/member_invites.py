"""Exercise a complete invitation submission through live loopback HTTP."""
from io import BytesIO
from pathlib import Path
import re
from tempfile import TemporaryDirectory
from urllib.error import HTTPError
from urllib.request import Request

from PIL import Image

from attendance_server.config import DEMO_DEVICE_TOKEN, DEMO_PASSWORD
from .local import Client, live


def csrf(html):
    return re.search(r'name="csrf" value="([^"]+)"', html)[1]


def main():
    with TemporaryDirectory() as temp, live(Path(temp)) as (admin, _, _):
        anonymous = Client(admin.base)
        admin.request("/login", form={"password": DEMO_PASSWORD, "csrf": csrf(admin.request("/login"))})
        issued = admin.request("/members/invite", form={
            "device_id": "SIM-91", "csrf": csrf(admin.request("/members")),
        })
        path = re.search(r'id="invite-url" readonly value="([^"]+)"', issued)[1]
        page = anonymous.request(path)
        assert "成员自助录入" in page and "打卡记录" not in page
        photo = BytesIO()
        Image.new("RGB", (32, 32)).save(photo, "JPEG")

        def submit(image, expected):
            data = (f'--test\r\nContent-Disposition: form-data; name="csrf"\r\n\r\n{csrf(page)}\r\n'
                    '--test\r\nContent-Disposition: form-data; name="name"\r\n\r\n模拟成员\r\n'
                    '--test\r\nContent-Disposition: form-data; name="photo"; filename="photo.jpg"\r\n'
                    'Content-Type: image/jpeg\r\n\r\n').encode() + image + b"\r\n--test--\r\n"
            request = Request(anonymous.base + path, data, {"Content-Type": "multipart/form-data; boundary=test"})
            try:
                response = anonymous.opener.open(request, timeout=5)
            except HTTPError as error:
                response = error
            with response:
                assert response.status == expected
                return response.read().decode()

        assert "请上传有效照片" in submit(b"invalid image", 422)
        assert "资料已提交" in submit(photo.getvalue(), 200)
        submit(photo.getvalue(), 410)
        result = admin.request("/api/v1/device/commands", DEMO_DEVICE_TOKEN)
        commands = [c for c in result["commands"] if c["type"] == "enroll_photo"]
        assert len(commands) == 1
        roster = admin.request("/api/v1/device/roster", DEMO_DEVICE_TOKEN)["members"]
        assert any(m["user_id"] == commands[0]["user_id"] and m["name"] == "模拟成员" for m in roster)
    print("PASS invitation, invalid photo retry, one-time use and device enrollment queue")


if __name__ == "__main__":
    main()
