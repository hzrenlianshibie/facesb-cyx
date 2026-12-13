"""Shared isolated live-server fixture. Run verification modules from server/."""
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager
from http.cookiejar import CookieJar
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.parse import urlencode
from urllib.request import HTTPCookieProcessor, ProxyHandler, Request, build_opener

ROOT = Path(__file__).resolve().parents[1]


class Client:
    def __init__(self, base):
        self.base = base
        self.opener = build_opener(ProxyHandler({}), HTTPCookieProcessor(CookieJar()))

    def request(self, path, token=None, body=None, form=None, expected=200, headers=None):
        headers = dict(headers or {})
        if token:
            headers["Authorization"] = "Bearer " + token
        data = None
        if body is not None:
            data = json.dumps(body).encode()
            headers["Content-Type"] = "application/json"
        if form is not None:
            data = urlencode(form).encode()
        try:
            result = self.opener.open(Request(self.base+path, data=data, headers=headers), timeout=12)
        except HTTPError as exc:
            result = exc
        with result:
            content = result.read().decode()
            assert result.status == expected, (path, result.status, content[:200])
            if result.headers.get_content_type() == "application/json":
                return json.loads(content)
            return content


@contextmanager
def live(directory, *, demo=True, environment=None):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0))
        port = sock.getsockname()[1]
    env = dict(os.environ, ATTENDANCE_DATA_DIR=str(directory), NO_PROXY="localhost,127.0.0.1",
               ATTENDANCE_ALLOWED_HOSTS="localhost,127.0.0.1", ATTENDANCE_CHECK_IN="08:55-09:05",
               ATTENDANCE_CHECK_OUT="17:55-18:05")
    env.update(environment or {})
    args = [sys.executable,"-m","verification.worker","--host","127.0.0.1","--port",str(port)]
    if demo:
        args.append("--demo")
    with tempfile.TemporaryFile() as log:
        server = subprocess.Popen(args, cwd=ROOT, env=env, stdin=subprocess.PIPE, stdout=log, stderr=log)
        client = Client(f"http://127.0.0.1:{port}")
        try:
            for _ in range(150):
                if server.poll() is not None:
                    log.seek(0)
                    raise RuntimeError(log.read().decode(errors="replace")[-2000:])
                try:
                    client.request("/login")
                    break
                except (URLError,OSError):
                    time.sleep(.1)
            else:
                raise RuntimeError("Local server startup timed out")
            yield client,port,server
        finally:
            if server.poll() is None:
                server.stdin.write(b"stop\n")
                server.stdin.flush()
            server.stdin.close()
            server.wait(timeout=20)
            if not (Path(directory)/"resources.json").exists():
                log.seek(0,2)
                end=log.tell()
                log.seek(max(0,end-2200))
                raise RuntimeError(f"Worker exit {server.returncode}: "+log.read().decode(errors="replace"))
