"""Bounded 1,000-device test of a freshly spawned loopback service and disposable db."""
import concurrent.futures
import http.client
import json
import math
import os
import platform
import secrets
import sqlite3
import sys
import tempfile
import threading
import time
from collections import Counter
from contextlib import closing
from datetime import UTC, datetime
from importlib.metadata import version
from pathlib import Path

from attendance_server.store import AttendanceStore, token_digest
from .local import live

N = 1000
PHASES = (("steady",6,60),("burst",24,None),("recovery",16,None))


def body(index, phase):
    device=f"LOAD-{index:04}"
    labels={"steady":["A"], "burst":["B"], "recovery":["A","C","D","E"]}[phase]
    return [{"event_id":label,"device_id":device,"user_id":"DEMO-01","type":"attendance",
             "time_state":"backfilled" if label in "CDE" else "synced",
             "occurred_at":"2026-01-01T01:00:00Z","uptime_ms":1000+ord(label)} for label in labels]


def phase(port,tokens,name,concurrency,rate):
    local=threading.local()
    connections=[]
    def send(i):
        if not hasattr(local,"conn"):
            local.conn=http.client.HTTPConnection("127.0.0.1",port,timeout=15)
            connections.append(local.conn)
        events=body(i,name)
        started=time.perf_counter()
        try:
            local.conn.request("POST","/api/v1/device/events",json.dumps({"events":events}),
                               {"Authorization":"Bearer "+tokens[i],"Content-Type":"application/json"})
            resp=local.conn.getresponse()
            data=json.loads(resp.read())
            if resp.status!=200:
                raise ValueError(f"HTTP {resp.status}")
            got=[(r["event_id"],r["status"]) for r in data["receipts"]]
            wanted=[(e["event_id"],"duplicate" if name=="recovery" and j==0 else "accepted") for j,e in enumerate(events)]
            if got!=wanted:
                raise ValueError("unexpected receipt")
            return time.perf_counter()-started,Counter(status for _,status in got),None
        except Exception as exc:
            return time.perf_counter()-started,Counter(),f"{type(exc).__name__}: {exc}"
    start=time.perf_counter()
    with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as pool:
        futures=[]
        for i in range(N):
            if rate:
                time.sleep(max(0,start+i/rate-time.perf_counter()))
            futures.append(pool.submit(send,i))
        results=[future.result() for future in futures]
    elapsed=time.perf_counter()-start
    for conn in connections:
        conn.close()
    ms=sorted(x[0]*1000 for x in results)
    receipts=Counter()
    errors=Counter()
    for _,counts,error in results:
        receipts.update(counts)
        if error:
            errors[error]+=1
    return dict(phase=name,devices=N,requests=N,submitted_events=N*len(body(0,name)),workers=concurrency,
                paced_rps=rate,seconds=round(elapsed,3),rps=round(N/elapsed,2),
                latency_ms={p:round(ms[math.ceil(q*N)-1],2) for p,q in (("p50",.5),("p95",.95),("p99",.99),("max",1))},
                receipts=dict(receipts),errors=dict(errors))


def main():
    with tempfile.TemporaryDirectory(prefix="attendance91-load-") as temp:
        directory=Path(temp)
        db=directory/"demo.sqlite3"
        store=AttendanceStore(db)
        store.initialize()
        tokens=[secrets.token_urlsafe(32) for _ in range(N)]
        with store.connect() as conn,conn:
            conn.execute("BEGIN IMMEDIATE")
            conn.executemany("INSERT INTO devices(device_id,token_digest) VALUES (?,?)",
                             [(f"LOAD-{i:04}",token_digest(t)) for i,t in enumerate(tokens)])
        report=dict(start_utc=datetime.now(UTC).isoformat(),os=platform.platform(),logical_cpus=os.cpu_count(),
                    python=sys.version.split()[0],sqlite=sqlite3.sqlite_version,
                    packages={p:version(p) for p in ("fastapi","uvicorn","starlette","pydantic")},
                    simulated_devices=N,phases=[])
        with live(directory) as (_,port,_server):
            for args in PHASES:
                report["phases"].append(phase(port,tokens,*args))
        report.update(json.loads((directory/"resources.json").read_text()))
        with closing(sqlite3.connect(db)) as conn:
            keys=set(conn.execute("SELECT device_id,event_id FROM events"))
            expected={(f"LOAD-{i:04}",letter) for i in range(N) for letter in "ABCDE"}
            report["sql"]={"rows":conn.execute("SELECT count(*) FROM events").fetchone()[0],
                           "distinct_device_event":len(keys),"devices_with_rows":len({d for d,_ in keys}),
                           "missing_keys":len(expected-keys),"unexpected_keys":len(keys-expected),
                           "integrity":conn.execute("PRAGMA integrity_check").fetchone()[0],
                           "fk_violations":len(conn.execute("PRAGMA foreign_key_check").fetchall()),
                           "db_bytes":db.stat().st_size}
        print(json.dumps(report,indent=2))
        assert all(not p["errors"] for p in report["phases"])
        assert keys==expected and report["sql"]["rows"]==5000 and report["sql"]["integrity"]=="ok"
        assert report["sql"]["fk_violations"]==0


if __name__=="__main__":
    main()
