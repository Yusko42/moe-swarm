import json
from collections.abc import Iterable, Iterator
from dataclasses import dataclass


@dataclass(frozen=True)
class ChatEvent:
    event_type: str
    data: dict
    event_id: str | None


def parse_events(lines: Iterable[str]) -> Iterator[ChatEvent]:
    """Parse complete SSE frames from decoded UTF-8 lines."""
    event_type = ""
    event_id = None
    data_lines: list[str] = []

    for index, line in enumerate(lines):
        line = line.rstrip("\r\n")
        if index == 0:
            line = line.removeprefix("\ufeff")

        if not line:
            if data_lines:
                data = json.loads("\n".join(data_lines))
                if not isinstance(data, dict):
                    raise ValueError("Expected a JSON object in SSE data")
                yield ChatEvent(event_type or "message", data, event_id)
            event_type = ""
            data_lines.clear()
            continue

        field, _, value = line.partition(":")
        value = value.removeprefix(" ")
        if field == "event":
            event_type = value
        elif field == "data":
            data_lines.append(value)
        elif field == "id" and "\0" not in value:
            event_id = value