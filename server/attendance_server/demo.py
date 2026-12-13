import argparse
import json
import secrets
from datetime import UTC, datetime, timedelta
from urllib.parse import urlencode
from urllib.request import Request, urlopen

from .config import DEFAULT_PORT, DEMO_DEVICE_ID, DEMO_DEVICE_TOKEN, DEMO_QUERY_TOKEN


def call(port: int, path: str, token: str, data: dict | None = None) -> dict:
    request = Request(
        f"http://127.0.0.1:{port}{path}",
        headers={"Authorization": f"Bearer {token}", "Content-Type": "application/json"},
        data=json.dumps(data).encode("utf-8") if data is not None else None,
    )
    with urlopen(request, timeout=8) as response:
        return json.load(response)


def main() -> None:
    parser = argparse.ArgumentParser(description="Simulate a local terminal and verify duplicate upload handling.")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    parser.add_argument("--examples", action="store_true", help="Also add records with different clock states.")
    args = parser.parse_args()
    now = datetime.now(UTC)
    boot = secrets.token_hex(4)
    event = {
        "event_id": f"{DEMO_DEVICE_ID}-{boot}-0", "device_id": DEMO_DEVICE_ID,
        "user_id": "DEMO-01", "occurred_at": now.isoformat(), "uptime_ms": 30000,
        "time_state": "synced", "type": "attendance",
    }
    payload = {"events": [event]}
    path = "/api/v1/device/events"
    first = call(args.port, path, DEMO_DEVICE_TOKEN, payload)["receipts"][0]
    second = call(args.port, path, DEMO_DEVICE_TOKEN, payload)["receipts"][0]
    query = "/api/v1/attendance?" + urlencode({"event_id": event["event_id"]})
    result = call(args.port, query, DEMO_QUERY_TOKEN)
    print(f"Event: {event['event_id']}")
    print(f"First upload: {first['status']}")
    print(f"Second upload: {second['status']}")
    print(f"Matching records: {result['total']}")
    if (first["status"], second["status"], result["total"]) != ("accepted", "duplicate", 1):
        raise SystemExit("Duplicate upload verification failed.")
    if args.examples:
        more = [
            event | {"event_id": f"{DEMO_DEVICE_ID}-{boot}-1", "user_id": "DEMO-02",
                     "occurred_at": (now - timedelta(minutes=25)).isoformat(), "time_state": "backfilled"},
            event | {"event_id": f"{DEMO_DEVICE_ID}-{boot}-2", "user_id": "DEMO-03",
                     "occurred_at": None, "time_state": "untrusted"},
        ]
        receipts = call(args.port, path, DEMO_DEVICE_TOKEN, {"events": more})["receipts"]
        if any(receipt["status"] != "accepted" for receipt in receipts):
            raise SystemExit("Example upload failed.")


if __name__ == "__main__":
    main()
