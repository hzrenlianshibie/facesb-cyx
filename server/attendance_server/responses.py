"""Keep optional device commands inside the existing firmware HTTP receive budget."""
from starlette.responses import JSONResponse

DEVICE_RESPONSE_BUDGET = 8192


def device_response(payload, commands):
    # Receipts are mandatory. Never truncate them or consume a task just to fit a reply.
    result = dict(payload, commands=[])
    response = JSONResponse(result, headers={"Cache-Control": "no-store"})
    for command in commands:
        result["commands"].append(command)
        candidate = JSONResponse(result, headers={"Cache-Control": "no-store"})
        if len(candidate.body) > DEVICE_RESPONSE_BUDGET:
            result["commands"].pop()
            break
        response = candidate
    return response
