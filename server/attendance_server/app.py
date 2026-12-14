import secrets
from contextlib import asynccontextmanager
from datetime import UTC, datetime
from pathlib import Path
from typing import Annotated, Literal
from urllib.parse import quote, urlencode

from fastapi import Depends, FastAPI, File, Form, HTTPException, Query, Request, UploadFile
from fastapi.exceptions import RequestValidationError
from fastapi.responses import HTMLResponse, JSONResponse, RedirectResponse, Response
from fastapi.security import HTTPAuthorizationCredentials, HTTPBearer
from fastapi.staticfiles import StaticFiles
from fastapi.templating import Jinja2Templates
from pydantic import TypeAdapter, ValidationError
from starlette.middleware.sessions import SessionMiddleware
from starlette.middleware.trustedhost import TrustedHostMiddleware

from .config import DEMO_MEMBERS, DEMO_PASSWORD, Settings
from .rules import LABELS
from .responses import device_response
from .models import Activation, CommandAck, SHANGHAI, EventBatch, Identifier, RecordFilters, local_stamp, utc_text
from .store import AttendanceStore, OperationError

HERE = Path(__file__).resolve().parent
BearerCredentials = Annotated[HTTPAuthorizationCredentials | None, Depends(HTTPBearer(auto_error=False))]
TIME_LABELS = {"synced": "已校时", "backfilled": "已补正", "untrusted": "待核对"}


class LoginRequired(Exception):
    pass


def require_admin(request: Request) -> None:
    if request.session.get("admin") is not True:
        raise LoginRequired


def match_secret(value: str, expected: str) -> bool:
    return secrets.compare_digest(value.encode("utf-8"), expected.encode("utf-8"))


def csrf_token(request: Request) -> str:
    token = request.session.get("csrf")
    if token is None:
        token = secrets.token_urlsafe(24)
        request.session["csrf"] = token
    return token


def check_csrf(request: Request, submitted: str) -> None:
    expected = request.session.get("csrf")
    if not expected or not match_secret(submitted, expected):
        raise HTTPException(403, "表单已过期，请刷新页面再试。")


def create_app(settings: Settings) -> FastAPI:
    store = AttendanceStore(settings.db_path, settings.schedule)

    @asynccontextmanager
    async def lifespan(_app: FastAPI):
        store.initialize()
        if settings.device_credentials:
            store.register_device(*settings.device_credentials)
        if settings.demo:
            store.seed_members(DEMO_MEMBERS)
        yield

    app = FastAPI(title="91 号考勤", docs_url=None, redoc_url=None, lifespan=lifespan)
    app.add_middleware(SessionMiddleware, secret_key=secrets.token_urlsafe(32),
                       session_cookie="attendance_91_session", max_age=8 * 60 * 60)
    app.add_middleware(TrustedHostMiddleware, allowed_hosts=list(settings.allowed_hosts))
    app.mount("/static", StaticFiles(directory=HERE / "static"), name="static")
    templates = Jinja2Templates(directory=HERE / "templates")
    templates.env.filters["local_stamp"] = local_stamp
    templates.env.globals["classification_labels"] = LABELS
    templates.env.globals["time_labels"] = TIME_LABELS
    templates.env.globals["root_path"] = settings.root_path

    def app_url(path: str) -> str:
        return f"{settings.root_path}{path}" if settings.root_path else path

    @app.middleware("http")
    async def limit_member_upload(request: Request, call_next):
        path = request.scope["path"].removeprefix(settings.root_path)
        if request.method == "POST" and path.startswith("/enroll/"):
            length = request.headers.get("content-length", "")
            if not length.isascii() or not length.isdecimal() or len(length) > 8:
                return JSONResponse({"detail": "需要固定的上传长度。"}, status_code=411)
            if int(length) > 10 * 1024 * 1024 + 4096:
                return JSONResponse({"detail": "照片不能超过 10 MB。"}, status_code=413)
        return await call_next(request)

    @app.get("/healthz")
    def healthz():
        return {"status": "ok"}

    def render(request: Request, name: str, *, status: int = 200, **context):
        return templates.TemplateResponse(
            request=request, name=name, status_code=status,
            context={"demo": settings.demo, "csrf": csrf_token(request), **context},
            headers={"Cache-Control": "no-store"},
        )

    @app.post("/members/invite", dependencies=[Depends(require_admin)])
    def create_member_invite(request: Request, csrf: Annotated[str, Form()],
                             device_id: Annotated[Identifier, Form()]):
        check_csrf(request, csrf)
        try:
            token = store.issue_member_invite(device_id)
        except OperationError as exc:
            return render(request, "member_invite.html", status=exc.status, error="请先绑定并启用一台终端。")
        return render(request, "member_invite.html", invite_path=app_url("/enroll/" + token))

    @app.get("/enroll/{token}", response_class=HTMLResponse)
    def member_enroll_page(request: Request, token: str):
        available = store.member_invite_available(token)
        return render(request, "member_enroll.html", status=200 if available else 410, available=available)

    @app.post("/enroll/{token}", response_class=HTMLResponse)
    async def member_enroll(request: Request, token: str, csrf: Annotated[str, Form()],
                            name: Annotated[str, Form(max_length=80)], photo: Annotated[UploadFile, File()]):
        check_csrf(request, csrf)
        if not store.member_invite_available(token):
            return render(request, "member_enroll.html", status=410, available=False)
        name = name.strip()
        if not name:
            return render(request, "member_enroll.html", status=422, available=True, error="请输入姓名。")
        if len(name.encode("utf-8")) > 64 or any(ord(char) < 32 or ord(char) == 127 for char in name):
            return render(request, "member_enroll.html", status=422, available=True,
                          error="姓名过长或含控制字符，请使用 21 个汉字以内的姓名。")
        try:
            raw = await photo.read(10 * 1024 * 1024 + 1)
            user_id = store.enroll_invited_member(token, name, raw)
        except OperationError as exc:
            available = exc.status != 410
            return render(request, "member_enroll.html", status=exc.status, available=available,
                          error="请上传有效照片，且文件不超过 10 MB。" if available else "")
        return render(request, "member_enroll.html", submitted_id=user_id)

    def authenticated_device(auth: BearerCredentials) -> str:
        device_id = store.verify_device(auth.credentials) if auth else None
        if not device_id:
            raise HTTPException(401, "Invalid device credential", headers={"WWW-Authenticate": "Bearer"})
        return device_id

    def require_query_token(auth: BearerCredentials) -> None:
        if not auth or not match_secret(auth.credentials, settings.query_token):
            raise HTTPException(401, "Invalid query credential", headers={"WWW-Authenticate": "Bearer"})

    @app.exception_handler(LoginRequired)
    async def login_required(_request: Request, _exc: LoginRequired):
        return RedirectResponse(app_url("/login"), status_code=303)

    @app.exception_handler(RequestValidationError)
    async def validation_error(_request: Request, exc: RequestValidationError):
        errors = [{key: error[key] for key in ("loc", "msg", "type")} for error in exc.errors()]
        return JSONResponse({"detail": errors}, status_code=422)

    @app.get("/login", response_class=HTMLResponse)
    def login(request: Request):
        if request.session.get("admin"):
            return RedirectResponse(app_url("/"), status_code=303)
        return render(request, "login.html", demo_password=DEMO_PASSWORD if settings.demo else None)

    @app.post("/login", response_class=HTMLResponse)
    def submit_login(request: Request, password: Annotated[str, Form(max_length=512)],
                     csrf: Annotated[str, Form()]):
        check_csrf(request, csrf)
        if not match_secret(password, settings.admin_password):
            return render(request, "login.html", status=401, error="口令有误，请重试。",
                          demo_password=DEMO_PASSWORD if settings.demo else None)
        request.session.clear()
        request.session["admin"] = True
        return RedirectResponse(app_url("/"), status_code=303)

    @app.post("/logout", dependencies=[Depends(require_admin)])
    def logout(request: Request, csrf: Annotated[str, Form()]):
        check_csrf(request, csrf)
        request.session.clear()
        return RedirectResponse(app_url("/login"), status_code=303)

    @app.get("/", response_class=HTMLResponse, dependencies=[Depends(require_admin)])
    def records(request: Request):
        values = {field: request.query_params.get(field, "") for field in RecordFilters.model_fields}
        error = None
        try:
            filters = RecordFilters.model_validate({key: value for key, value in values.items() if value})
        except ValidationError:
            filters = RecordFilters()
            error = "请检查筛选值。起始日期应早于或等于结束日期。"
        results = store.query(filters)
        base_query = {k: v for k, v in values.items() if v and k != "page"}
        prev_url = app_url("/?" + urlencode({**base_query, "page": filters.page - 1})) if filters.page > 1 else None
        next_url = (app_url("/?" + urlencode({**base_query, "page": filters.page + 1}))
                    if filters.page * results["page_size"] < results["total"] else None)
        return render(request, "records.html", active_page="records", values=values, error=error,
                      members=store.list_members(), active_members=store.list_members(active_only=True),
                      filter_devices=store.filter_devices(),
                      entry_id="manual-" + secrets.token_hex(16), records=results,
                      previous=prev_url, following=next_url)

    def member_page(request: Request, *, selected=None, editing=False, error=None, saved=False,
                    enrolled: str = "", enrolled_count: int = 0, status=200):
        devices = store.devices()
        enroll_devices = [d["device_id"] for d in devices if d["status"] in ("active", "pending")]
        return render(request, "members.html", active_page="members", members=store.list_members(),
                      selected=selected, editing=editing, error=error, saved=saved,
                      enrolled=enrolled, enrolled_count=enrolled_count, enroll_devices=enroll_devices,
                      invite_devices=[d["device_id"] for d in devices if d["status"] == "active"], status=status)

    @app.get("/members", response_class=HTMLResponse, dependencies=[Depends(require_admin)])
    def members(request: Request, edit: Identifier | None = None, saved: bool = False,
                enrolled: str = "", enrolled_count: int = 0):
        selected = store.get_member(edit) if edit else None
        if edit and not selected:
            return member_page(request, error="找不到这个成员。", status=404)
        return member_page(request, selected=selected, editing=bool(selected), saved=saved,
                           enrolled=enrolled, enrolled_count=enrolled_count)

    @app.post("/members/deactivate", response_class=HTMLResponse, dependencies=[Depends(require_admin)])
    def deactivate_member_quick(request: Request, csrf: Annotated[str, Form()],
                                user_id: Annotated[Identifier, Form()]):
        check_csrf(request, csrf)
        member = store.get_member(user_id)
        if not member:
            return member_page(request, error="找不到这个成员。", status=404)
        store.save_member(user_id, member["name"], member["name"], editing=True, active=False)
        return RedirectResponse(app_url("/members?saved=true"), status_code=303)

    @app.post("/members/delete", response_class=HTMLResponse, dependencies=[Depends(require_admin)])
    def delete_member_route(request: Request, csrf: Annotated[str, Form()],
                            user_id: Annotated[Identifier, Form()]):
        check_csrf(request, csrf)
        if not store.delete_member(user_id):
            return member_page(request, error="找不到这个成员。", status=404)
        return RedirectResponse(app_url("/members?saved=true"), status_code=303)

    @app.post("/members", response_class=HTMLResponse, dependencies=[Depends(require_admin)])
    async def save_member(request: Request, csrf: Annotated[str, Form()],
                          name: Annotated[str, Form()],
                          user_id: Annotated[str, Form()] = "",
                          active: Annotated[bool, Form()] = True,
                          editing: Annotated[bool, Form()] = False,
                          device_id: Annotated[str, Form()] = "",
                          photos: Annotated[list[UploadFile], File()] = [],
                          photo: UploadFile | None = File(None)):
        check_csrf(request, csrf)
        user_id, name = user_id.strip(), name.strip()
        if not editing and not user_id:
            user_id = f"m-{secrets.token_hex(4)}"
        spoken_name = name
        selected = dict(user_id=user_id, name=name, spoken_name=spoken_name, active=active)
        try:
            TypeAdapter(Identifier).validate_python(user_id)
            if not 1 <= len(name) <= 80:
                raise ValueError
        except ValueError:
            return member_page(request, selected=selected, editing=editing, status=422,
                               error="姓名需为 1 至 80 个字符。")
        uploads = [item for item in (*photos, photo) if item and item.filename]
        if len(uploads) > 10:
            return member_page(request, selected=selected, editing=editing, status=422,
                               error="每次最多上传 10 张人脸照片（允许 1 至 10 张）。")
        raw_photos: list[bytes] = []
        try:
            for item in uploads:
                raw = await item.read(10 * 1024 * 1024 + 1)
                store.normalize_enroll_photo(raw)
                raw_photos.append(raw)
        except OperationError:
            return member_page(request, selected=selected, editing=editing, status=422,
                               error="请上传 1 至 10 张有效的 JPG/PNG 人脸照片（单张不超过 10MB）。")
        if not store.save_member(user_id, name, spoken_name, editing=editing, active=active):
            error = "找不到要修改的成员。" if editing else "该成员标识已存在，请重试。"
            return member_page(request, selected=selected, editing=editing, error=error, status=409)
        if raw_photos and active and device_id.strip():
            cmd_ids = store.enqueue_enroll_batch(device_id.strip(), user_id, raw_photos)
            return RedirectResponse(
                app_url(f"/members?enrolled={quote(name, safe='')}&enrolled_count={len(cmd_ids)}"),
                status_code=303,
            )
        return RedirectResponse(app_url("/members?saved=true"), status_code=303)

    @app.post("/api/v1/device/events")
    def upload_events(batch: EventBatch, device_id: Annotated[str, Depends(authenticated_device)]):
        received = utc_text(datetime.now(UTC))
        return device_response({"receipts": store.ingest(device_id, batch.events, received),
                                "server_time": received, "heartbeat_interval_s": 60}, store.commands(device_id))

    @app.get("/api/v1/device/roster", dependencies=[Depends(authenticated_device)])
    def roster():
        return {
            "members": [
                {"user_id": member["user_id"], "name": member["name"],
                 "spoken_name": member["name"]}
                for member in store.list_members(active_only=True)
            ],
            "voice_volume": store.get_voice_volume(),
            "cooldown_seconds": store.get_cooldown_seconds(),
        }

    @app.get("/api/v1/attendance", dependencies=[Depends(require_query_token)])
    def query_attendance(filters: Annotated[RecordFilters, Query()]):
        return JSONResponse(store.query(filters), headers={"Cache-Control": "no-store"})

    @app.exception_handler(OperationError)
    async def operation_error(_request: Request, exc: OperationError):
        return JSONResponse({"detail": str(exc)}, status_code=exc.status)

    DEVICE_ACTION_ERRORS = {
        "device_exists": "该设备编号已存在，请对该设备使用「重发绑定码」。",
        "unknown_device": "设备不存在。",
        "reserved_device": "该编号为系统保留，请换一个。",
    }

    def render_devices(request: Request, *, status: int = 200, error: str = "",
                       binding_code: str = "", binding_device_id: str = "", binding_expires_at: str = "",
                       volume_saved: bool = False, cooldown_saved: bool = False, schedule_saved: str = ""):
        return render(
            request, "devices.html", status=status, active_page="devices",
            commands=store.recent_commands(), devices=store.devices(),
            voice_volume=store.get_voice_volume(), cooldown_seconds=store.get_cooldown_seconds(),
            volume_saved=volume_saved, cooldown_saved=cooldown_saved, schedule_saved=schedule_saved,
            error=error, binding_code=binding_code, binding_device_id=binding_device_id,
            binding_expires_at=binding_expires_at,
        )

    @app.get("/devices", dependencies=[Depends(require_admin)])
    def device_page(request: Request, volume_saved: bool = False, cooldown_saved: bool = False,
                    schedule_saved: str = "", error: str = ""):
        return render_devices(request, volume_saved=volume_saved, cooldown_saved=cooldown_saved,
                              schedule_saved=schedule_saved, error=error)

    @app.get("/devices/failure-log", dependencies=[Depends(require_admin)])
    def device_failure_log():
        return Response(content=store.read_failure_log(), media_type="text/plain; charset=utf-8",
                        headers={"Cache-Control": "no-store"})

    @app.post("/devices", dependencies=[Depends(require_admin)])
    def manage_device(request: Request, csrf: Annotated[str, Form()],
                      device_id: Annotated[Identifier, Form()],
                      action: Annotated[Literal["register", "reissue", "disable", "delete"], Form()]):
        check_csrf(request, csrf)
        try:
            if action == "delete":
                store.delete_device(device_id)
                return RedirectResponse(app_url("/devices"), status_code=303)
            code, expires = store.issue_code(device_id, action)
        except OperationError as exc:
            message = DEVICE_ACTION_ERRORS.get(str(exc), str(exc))
            return render_devices(request, status=exc.status, error=message)
        if action == "disable":
            return RedirectResponse(app_url("/devices"), status_code=303)
        return render_devices(
            request,
            binding_code=code or "",
            binding_device_id=device_id,
            binding_expires_at=expires or "",
        )

    @app.post("/devices/volume", dependencies=[Depends(require_admin)])
    def update_volume(request: Request, csrf: Annotated[str, Form()], volume: Annotated[int, Form()]):
        check_csrf(request, csrf)
        store.set_voice_volume(volume)
        return RedirectResponse(app_url("/devices?volume_saved=true"), status_code=303)

    @app.post("/devices/cooldown", dependencies=[Depends(require_admin)])
    def update_cooldown(request: Request, csrf: Annotated[str, Form()], cooldown_seconds: Annotated[int, Form()]):
        check_csrf(request, csrf)
        try:
            store.set_cooldown_seconds(cooldown_seconds)
        except OperationError as exc:
            return render_devices(request, status=exc.status, error=str(exc))
        return RedirectResponse(app_url("/devices?cooldown_saved=true"), status_code=303)

    @app.post("/devices/schedule", dependencies=[Depends(require_admin)])
    def update_device_schedule(request: Request, csrf: Annotated[str, Form()],
                               device_id: Annotated[Identifier, Form()],
                               kind: Annotated[Literal["check_in", "check_out"], Form()],
                               start: Annotated[str, Form(max_length=10)],
                               end: Annotated[str, Form(max_length=10)]):
        check_csrf(request, csrf)
        try:
            store.update_device_schedule(device_id, kind, start, end)
        except OperationError as exc:
            return render_devices(request, status=exc.status, error=str(exc))
        return RedirectResponse(app_url(f"/devices?schedule_saved={kind}"), status_code=303)

    @app.post("/api/v1/device/activate")
    def activate(body: Activation):
        token = store.activate(body.device_id, body.binding_code)
        return JSONResponse({"device_id": body.device_id, "token_type": "Bearer", "device_token": token},
                            headers={"Cache-Control":"no-store"})

    @app.get("/api/v1/device/commands")
    def poll(device_id: Annotated[str, Depends(authenticated_device)]):
        return device_response({"server_time": utc_text(datetime.now(UTC)),
                                "voice_volume": store.get_voice_volume(),
                                "cooldown_seconds": store.get_cooldown_seconds()},
                               store.commands(device_id))

    @app.get("/api/v1/device/enroll-photo/{command_id}")
    def download_enroll_photo(command_id: int, device_id: Annotated[str, Depends(authenticated_device)]):
        path = store.get_enroll_photo(device_id, command_id)
        return Response(content=path.read_bytes(), media_type="image/jpeg", headers={"Cache-Control": "no-store"})

    @app.post("/api/v1/device/commands/ack")
    def ack(body: CommandAck, device_id: Annotated[str, Depends(authenticated_device)]):
        return {"command_id":body.command_id, "status":store.ack(device_id,body.command_id,body.status,body.reason)}

    @app.post("/manual", dependencies=[Depends(require_admin)])
    def manual_save(request: Request, csrf: Annotated[str, Form()], entry_id: Annotated[Identifier, Form()],
                    user_id: Annotated[Identifier, Form()], occurred_at: Annotated[str, Form(max_length=40)]):
        check_csrf(request, csrf)
        try:
            if "T" not in occurred_at:
                raise ValueError
            local = datetime.fromisoformat(occurred_at)
            if local.tzinfo is not None or not 1970 <= local.year <= 9998:
                raise ValueError
        except ValueError:
            raise HTTPException(422, "invalid_local_time")
        store.manual(user_id, utc_text(local.replace(tzinfo=SHANGHAI)), entry_id)
        return RedirectResponse(app_url("/?" + urlencode({"event_id":entry_id})), status_code=303)

    return app
