"""Regression for optional commands within the current firmware's 8192-byte receive limit."""
import json

from starlette.responses import JSONResponse

from attendance_server.responses import DEVICE_RESPONSE_BUDGET, device_response


def main():
    # The current firmware generates ASCII IDs and uploads 16 events per batch.
    payload = {"receipts": [{"event_id": f"{i:03}-" + "E" * 124, "status": "accepted"} for i in range(16)],
               "server_time": "2026-12-08T00:00:00Z"}
    commands = [{"command_id": i, "device_id": "SIM-91", "user_id": "测" * 64,
                 "type": "delete_member"} for i in range(100)]
    response = device_response(payload, commands)
    decoded = json.loads(response.body)
    assert len(response.body) <= DEVICE_RESPONSE_BUDGET
    assert decoded["receipts"] == payload["receipts"]
    assert 0 < len(decoded["commands"]) < 100
    assert decoded["commands"] == commands[:len(decoded["commands"])]
    assert "commands" not in payload and len(commands) == 100
    assert response.headers["cache-control"] == "no-store"

    padded = {"command_id": 1, "value": ""}
    minimum = len(JSONResponse(dict(payload, commands=[padded])).body)
    padded["value"] = "x" * (DEVICE_RESPONSE_BUDGET - minimum)
    assert len(device_response(payload, [padded]).body) == DEVICE_RESPONSE_BUDGET
    padded["value"] += "x"
    declined = json.loads(device_response(payload, [padded]).body)
    assert declined["commands"] == [] and declined["receipts"] == payload["receipts"]
    print("PASS 16 full-length receipts, UTF-8 commands, exact 8192-byte boundary, deferred oversize command and unchanged inputs")


if __name__ == "__main__":
    main()
