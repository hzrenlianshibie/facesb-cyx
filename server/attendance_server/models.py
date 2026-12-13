from datetime import UTC, date, datetime, time, timedelta
from typing import Annotated, Literal
from zoneinfo import ZoneInfo

from pydantic import AwareDatetime, BaseModel, ConfigDict, Field, model_validator

SHANGHAI = ZoneInfo("Asia/Shanghai")
Identifier = Annotated[str, Field(min_length=1, max_length=64, pattern=r"^\S+$")]
EventIdentifier = Annotated[str, Field(min_length=1, max_length=128, pattern=r"^\S+$")]


def utc_text(value: datetime) -> str:
    return value.astimezone(UTC).isoformat(timespec="microseconds").replace("+00:00", "Z")


def local_stamp(value: str) -> str:
    return datetime.fromisoformat(value).astimezone(SHANGHAI).strftime("%Y-%m-%d %H:%M:%S")


class DeviceEvent(BaseModel):
    model_config = ConfigDict(extra="forbid")

    event_id: EventIdentifier
    device_id: Identifier
    user_id: Identifier
    occurred_at: AwareDatetime | None = None
    uptime_ms: Annotated[int, Field(strict=True, ge=0, le=2**63 - 1)]
    time_state: Literal["synced", "backfilled", "untrusted"]
    type: Literal["attendance"]

    @model_validator(mode="after")
    def check_time(self) -> "DeviceEvent":
        if self.time_state != "untrusted" and self.occurred_at is None:
            raise ValueError("occurred_at is required for a synced or backfilled event")
        if self.occurred_at is not None and not 1970 <= self.occurred_at.year <= 9998:
            raise ValueError("occurred_at must be between years 1970 and 9998")
        return self


class EventBatch(BaseModel):
    model_config = ConfigDict(extra="forbid")
    events: Annotated[list[DeviceEvent], Field(min_length=1, max_length=100)]


class RecordFilters(BaseModel):
    from_date: date | None = None
    to_date: date | None = None
    user_id: Identifier | None = None
    device_id: Identifier | None = None
    event_id: EventIdentifier | None = None
    page: Annotated[int, Field(ge=1, le=100_000)] = 1

    @model_validator(mode="after")
    def check_range(self) -> "RecordFilters":
        for day in (self.from_date, self.to_date):
            if day is not None and not 1970 <= day.year <= 9998:
                raise ValueError("date must be between years 1970 and 9998")
        if self.from_date and self.to_date and self.from_date > self.to_date:
            raise ValueError("from_date must not be after to_date")
        return self

    def utc_bounds(self) -> tuple[str | None, str | None]:
        first = self.from_date
        last = self.to_date + timedelta(days=1) if self.to_date else None
        return tuple(
            utc_text(datetime.combine(day, time.min, SHANGHAI)) if day else None
            for day in (first, last)
        )

class Activation(BaseModel):
    model_config = ConfigDict(extra="forbid")
    device_id: Identifier
    binding_code: Annotated[str, Field(min_length=1, max_length=128)]


class CommandAck(BaseModel):
    model_config = ConfigDict(extra="forbid")
    command_id: Annotated[int, Field(gt=0, le=2**63-1)]
    status: Literal["done", "retry"]
    reason: Annotated[str, Field(max_length=200)] = ""
