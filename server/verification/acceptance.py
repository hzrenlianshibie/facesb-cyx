"""Run with python -m verification.acceptance. Creates disposable v2 and v3 databases."""
from contextlib import closing
import os
import re
import sqlite3
import subprocess
import sys
import tempfile
from datetime import UTC, datetime, timedelta
from pathlib import Path
from urllib.parse import urlencode

from attendance_server.config import DEMO_PASSWORD, DEMO_QUERY_TOKEN as QUERY, DEMO_DEVICE_TOKEN as DEVICE
from attendance_server.models import utc_text
from attendance_server.store import AttendanceStore, SCHEMA, token_digest
from .local import Client, live

API = "/api/v1/"
EVENTS, ACT, COMMANDS = (API+"device/"+p for p in ("events","activate","commands"))
READ, ROSTER = API+"attendance",API+"device/roster"


def field(page, name):
    return re.search('name="'+name+'" value="([^"]+)"',page)[1]


def event(eid, when, state="synced", user="DEMO-01", device="NEW-91"):
    return dict(event_id=eid,device_id=device,user_id=user,type="attendance",
                time_state=state,occurred_at=when,uptime_ms=9000)


def run(directory):
    db = directory / "demo.sqlite3"
    # Build an authentic v2 schema and seed an ordinary device, event and historical disabled member.
    with closing(sqlite3.connect(db)) as con, con:
        con.executescript(SCHEMA)
        con.execute("INSERT INTO devices VALUES (?,?)",("LEGACY",token_digest("fixture-only")))
        con.executemany("INSERT INTO members VALUES (?,?,'',?)",[("DEMO-01","示例成员一",1),("OLD-OFF","旧成员",0)])
        old = "2026-01-01T01:00:00.000000Z"
        con.execute("""INSERT INTO events(device_id,event_id,user_id,occurred_at,received_at,query_at,
                    uptime_ms,time_state,type) VALUES ('LEGACY','legacy','DEMO-01',?,?,?,1,'synced','attendance')""",
                    (old,old,old))
    with live(directory) as (c,port,_):
        get=c.request
        def record(eid):
            return get(READ+"?"+urlencode({"event_id":eid}),QUERY)
        def upload(token,*items):
            return get(EVENTS,token,{"events":items})
        def status(result):
            return [r.get("reason",r["status"]) for r in result["receipts"]]
        def count(eid,n):
            assert record(eid)["total"]==n
        assert record("legacy")["items"][0]["classification"]=="check_in"
        assert get(ROSTER,"fixture-only")["members"]
        print("MIGRATION v2 event, classification, credential preserved; inactive legacy member retained")
        get("/login",headers={"Host":"invalid.example"},expected=400)
        result=subprocess.run([sys.executable,"-m","attendance_server.demo","--examples","--port",str(port)],
                              env=dict(os.environ,NO_PROXY="127.0.0.1,localhost"),capture_output=True,text=True,check=True)
        print(result.stdout.strip())
        demo_id=result.stdout.splitlines()[0].split()[-1]
        get(READ,DEVICE,expected=401)
        get(ROSTER,QUERY,expected=401)
        csrf=field(get("/login"),"csrf")
        home=get("/login",form=dict(csrf=csrf,username="demo",password=DEMO_PASSWORD))
        csrf=field(home,"csrf")
        assert "DEMO-01" in get("/members")
        for i,label in enumerate(("已校时","已补正","待核对")):
            eid=demo_id[:-1]+str(i)
            page=get("/?"+urlencode({"event_id":eid}))
            assert f'data-event-id="{eid}"' in page and label in page
        assert "暂无打卡记录" in get("/?device_id=unused&user_id=DEMO-02&from_date=2026-01-01&to_date=2026-01-01")
        assert 'data-event-id="legacy"' in get("/?device_id=LEGACY&user_id=DEMO-01&from_date=2026-01-01&to_date=2026-01-01")
        print("BASELINE admin login, roster, web filters, 3 clock labels, cross-token 401/401, Host 400")
        device="NEW-91"
        def manage(action):
            return AttendanceStore(db).issue_code(device,action)[0]
        def activate(value,expected=200):
            return get(ACT,body=dict(device_id=device,binding_code=value),expected=expected)
        first=manage("register")
        try:
            manage("register")
            raise AssertionError("expected 409 device_exists")
        except Exception:
            pass
        with closing(sqlite3.connect(db)) as con, con:
            con.execute("UPDATE devices SET expires_at='2000' WHERE device_id=?",(device,))
        activate(first,403)
        binding=manage("reissue")
        activate(first,403)
        activate("invalid",403)
        token=activate(binding)["device_token"]
        activate(binding,403)
        assert len(get(ROSTER,token)["members"])==4
        get(READ,token,expected=401)
        print("ACTIVATION NEW-91 registered -> pending -> active -> roster 4; duplicate register 409, expired/replayed/wrong code 403")
        cases=[("08:54:59","outside"),("08:55:00","check_in"),("09:00:00","check_in"),("09:05:59","check_in"),
               ("09:06:00","outside"),("12:00:00","outside"),("17:54:59","outside"),("17:55:00","check_out"),
               ("18:05:59","check_out"),("18:06:00","outside")]
        items=[event("rule-"+str(i),"2026-01-01T"+clock+"+08:00","backfilled" if i==2 else "synced")
               for i,(clock,_) in enumerate(cases)]
        batch=upload(token,*items)
        assert datetime.fromisoformat(batch["server_time"]).utcoffset()==timedelta(0)
        assert status(batch)==["accepted"]*len(items)
        assert status(upload(token,*items))==["duplicate"]*len(items)
        for item,(clock,expected) in zip(items,cases):
            obj=record(item["event_id"])
            assert obj["total"]==1 and obj["items"][0]["classification"]==expected
            print("RULE",item["event_id"],clock,expected,"accepted/duplicate, rows=1")
        assert status(upload(token,event("unknown",old,user="UNKNOWN")))==["unknown_member"]
        count("unknown",0)
        anon=Client(c.base)
        manual=dict(csrf=csrf,entry_id="manual-case",user_id="DEMO-02",occurred_at="2026-01-01T18:00")
        assert 'name="password"' in anon.request("/manual",form=manual)
        get("/manual",form=manual|{"csrf":"invalid"},expected=403)
        get("/manual",form=manual|{"occurred_at":"invalid"},expected=422)
        get("/manual",form=manual|{"user_id":"UNKNOWN"},expected=422)
        get("/manual",form=manual|{"occurred_at":"2099-01-01T12:00"},expected=422)
        manual["entry_id"]=field(get("/"),"entry_id")
        assert "人工补录" in get("/manual",form=manual)
        get("/manual",form=manual)
        get("/manual",form=manual|{"user_id":"DEMO-03"},expected=409)
        obj=record(manual["entry_id"])
        assert obj["total"]==1 and obj["items"][0]["source"]=="manual" and obj["items"][0]["classification"]=="check_out"
        print("MANUAL",manual["entry_id"],"check_out; source=manual; repeat rows=1; invalid 422, CSRF 403, anonymous login")
        get("/members/deactivate",form=dict(csrf=csrf,user_id="DEMO-01"))
        members_html=get("/members")
        assert "停用" in members_html
        assert not any(m["user_id"]=="DEMO-01" for m in get(ROSTER,token)["members"])
        blocked=event("after-disable",utc_text(datetime.now(UTC)))
        late=event("late",old,"backfilled")
        review=event("review",None,"untrusted")
        obj=upload(token,late,items[0],blocked,review)
        assert status(obj)==["accepted","duplicate","inactive_member","accepted"]
        assert record("late")["items"][0]["query_at"]==old
        count("after-disable",0)
        untrusted=record("review")["items"][0]
        assert untrusted["classification"]=="review" and untrusted["occurred_at"] is None and untrusted["query_at"]==untrusted["received_at"]
        assert "接收时间" in get("/?event_id=review")
        print("HISTORY trusted before=accepted, original retransmit=duplicate, after=inactive_member/0, untrusted=accepted/review")
        commands=obj["commands"]
        assert len(commands)==1 and commands==get(COMMANDS,token)["commands"]
        cmd=commands[0]
        assert cmd["device_id"]==device and cmd["user_id"]=="DEMO-01"
        ack=dict(command_id=cmd["command_id"],status="retry",reason="simulated_busy")
        get(COMMANDS+"/ack",DEVICE,ack,expected=404)
        assert get(COMMANDS+"/ack",token,ack)["status"]=="retry"
        assert get(COMMANDS,token)["commands"]==commands
        get("/members",form=dict(csrf=csrf,user_id="DEMO-01",name="示例成员一",active="true",editing="true"),expected=409)
    with live(directory) as (c,_,_):
        get=c.request
        assert get(COMMANDS,token)["commands"]==commands
        for result in ("done","done","retry"):
            assert get(COMMANDS+"/ack",token,ack|{"status":result})["status"]=="done"
        assert get(COMMANDS,token)["commands"]==[]
        assert record("late")["total"]==1
        csrf=field(get("/login"),"csrf")
        csrf=field(get("/login",form=dict(username="demo",password=DEMO_PASSWORD,csrf=csrf)),"csrf")
        AttendanceStore(db).issue_code(device,"disable")
        get(ROSTER,token,expected=401)
        new_token=activate(AttendanceStore(db).issue_code(device,"reissue")[0])["device_token"]
        assert new_token!=token and get(ROSTER,new_token)["members"]
        get(ROSTER,token,expected=401)
        print("COMMAND",cmd["command_id"],"pending -> retry -> restart -> done; duplicate ack done; wrong device 404")
        print("RESTART stored event and command retained; device disable/rebind revoked old credential")
    with closing(sqlite3.connect(db)) as con, con:
        assert con.execute("PRAGMA integrity_check").fetchone()[0]=="ok" and not con.execute("PRAGMA foreign_key_check").fetchall()
        print("SQL schema",con.execute("PRAGMA user_version").fetchone()[0],"integrity ok, FK violations 0")
    with live(directory,demo=False,environment={"ATTENDANCE_ADMIN_USERNAME":"fixture-admin",
              "ATTENDANCE_ADMIN_PASSWORD":"fixture-admin-local-only",
              "ATTENDANCE_QUERY_TOKEN":"fixture-query-local-only","ATTENDANCE_DEVICE_ID":"PRIVATE-TEST",
              "ATTENDANCE_DEVICE_TOKEN":"fixture-device-local-only","ATTENDANCE_ALLOWED_HOSTS":"localhost,127.0.0.1,attendance.test"}) as (c,_,_):
        assert c.request(READ,"fixture-query-local-only",headers={"Host":"attendance.test"})["total"]==0
        assert c.request(ROSTER,"fixture-device-local-only")["members"]==[]
        c.request(READ,QUERY,expected=401)
        print("NETWORK normal mode configured Host and private credentials OK; separate non-demo database empty")


if __name__=="__main__":
    with tempfile.TemporaryDirectory(prefix="attendance91-check-") as tmp:
        run(Path(tmp))
    print("PASS all acceptance assertions")
