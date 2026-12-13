import re
from dataclasses import dataclass
from datetime import datetime

from .models import SHANGHAI

LABELS = {"check_in": "签到", "check_out": "签退", "outside": "时段外", "review": "待核对"}


def window(text: str) -> tuple[int, int]:
    if not re.fullmatch(r"(?:[01]\d|2[0-3]):[0-5]\d-(?:[01]\d|2[0-3]):[0-5]\d", text):
        raise ValueError("Use HH:MM-HH:MM for each attendance window.")
    start, end = (int(s[:2]) * 60 + int(s[3:]) for s in text.split("-"))
    if start > end:
        raise ValueError("Attendance windows must fit within one local day.")
    return start, end


def format_clock(minutes: int) -> str:
    return f"{minutes // 60:02d}:{minutes % 60:02d}"


def format_window(bounds: tuple[int, int]) -> str:
    return f"{format_clock(bounds[0])}-{format_clock(bounds[1])}"


@dataclass(frozen=True)
class Schedule:
    arrival: tuple[int, int] = (535, 545)
    departure: tuple[int, int] = (1075, 1085)

    def __post_init__(self):
        if self.arrival[0] <= self.departure[1] and self.departure[0] <= self.arrival[1]:
            raise ValueError("Attendance windows overlap.")

    def classify(self, occurred: str | None, state: str) -> str:
        if state == "untrusted" or occurred is None:
            return "review"
        local = datetime.fromisoformat(occurred).astimezone(SHANGHAI)
        minute = local.hour * 60 + local.minute
        if self.arrival[0] <= minute <= self.arrival[1]:
            return "check_in"
        if self.departure[0] <= minute <= self.departure[1]:
            return "check_out"
        return "outside"
